/*
 * Copyright 2026 Advanced Micro Devices Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * YOLOX detection tail, on its own or followed by its NMS: the subgraph left on
 * the CPU after the backbone and head run on the NPU. The contracts are the ones
 * pyVaisw's YoloxTailMatcher (front_modules/neon_kernels/yolox_tail.py) writes:
 *
 *   "yolox_tail"      the decode alone: output [n, anchors, 5 + nc]
 *   "yolox_tail_nms"  decode + NMS + TopK(max_det): output [n, min(max_det, anchors), 5 + nc]
 *
 * For the COCO model at 640x640:
 *
 *   inputs : 3x INT8, logical NHWC  [1, 20, 20, 88]   (node input 0, stride 32)
 *                                   [1, 40, 40, 88]   (node input 1, stride 16)
 *                                   [1, 80, 80, 88]   (node input 2, stride 8)
 *            the graph slices channels 0..84 = 5 + nc out of the NPU's 88:
 *              0..1  box centre offset (logit domain, added to the grid cell)
 *              2..3  box log size
 *              4     objectness
 *              5..   class scores
 *            dequantised as (float)q * dequant -- the graph applies no sigmoid,
 *            the values are used as the NPU hands them over.
 *
 *   decode : anchors in sidecar "scales" order (80s, 40s, 20s), cell-major,
 *              cx = (gx + dq(c0)) * stride      w = exp(dq(c2)) * stride
 *              cy = (gy + dq(c1)) * stride      h = exp(dq(c3)) * stride
 *            score of class k = dq(obj) * dq(cls_k), the product in FP32.
 *
 *   nms    : ONNX NonMaxSuppression over the corners (c -/+ size/2), one class
 *            at a time, each anchor competing only for the classes whose score
 *            equals its best one (the graph's ReduceMax / Equal mask), a score
 *            > score_threshold making a candidate and an IoU > iou_threshold
 *            suppressing; then TopK(max_det) of the kept anchors by best score,
 *            the lower anchor first among equal scores.
 *
 *   output : FLOAT32, row-major, one decoded anchor per row,
 *            [cx, cy, w, h, dq(obj), dq(cls_0..nc-1)].
 *            yolox_tail:     every anchor, in anchor order.
 *            yolox_tail_nms: min(max_det, anchors) rows, the kept anchors best
 *            first, then zeros (the graph multiplies the rest by a zero mask).
 *
 * None of those numbers are compiled in: nc, the grids, strides, dequant scales
 * and the NMS parameters come from neon_kernel.json beside the node's .onnx.
 */

#ifndef YOLOX_TAIL_H
#define YOLOX_TAIL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define YOLOX_MAX_SCALES 4
/* Upper bound on 5 + nc: the per-anchor gather buffer and the candidate's code
 * cache are this wide, so a config above it is declined at init. */
#define YOLOX_MAX_CH 128
/* Most images one call takes. */
#define YOLOX_MAX_BATCH 32

	typedef enum
	{
		YOLOX_INPUT_NHWC = 0,
		YOLOX_INPUT_NHW16C4WC, /* [N,H,W/16,C/4,16,4] */
		YOLOX_INPUT_NHW16WC4C, /* [N,H,W/16,16,C/4,4] */
		YOLOX_INPUT_NH2HWC4C,  /* [N,H/2,2,W,C/4,4]   */
		YOLOX_INPUT_NH2C4HWC,  /* [N,H/2,C/4,2,W,4]   */
		YOLOX_INPUT_NCHWC      /* [N,C/c,H,W,c], c = cblock (4 or 8) */
	} yolox_input_fmt_t;

	/* One detection scale's input tensor, in logical or blocked DDR layout. */
	typedef struct
	{
		const int8_t*     data;
		yolox_input_fmt_t input_fmt;
		int64_t           storage_shape[6];
		int               channels;  /* NHWC: channels per anchor, padding included */
		int               cblock;    /* NCHWc channel block, unused otherwise */
		int               is_xrt_bo; /* data is uncached XRT_BO memory */
	} yolox_plane_t;

	typedef struct
	{
		yolox_plane_t in;
		int           grid_h;
		int           grid_w;
		float         stride;
		float         dequant;
	} yolox_scale_t;

	/* Channel c of the anchor at logical (y, x), from any supported layout. */
	static inline int8_t yolox_plane_get(const yolox_plane_t* p, int grid_w, int y, int x, int c)
	{
		size_t off;

		switch (p->input_fmt)
		{
		case YOLOX_INPUT_NHW16C4WC:
			off = (((((size_t)y * (size_t)p->storage_shape[2] + (size_t)x / 16) * (size_t)p->storage_shape[3]
			         + (size_t)c / 4)
			            * 16
			        + (size_t)x % 16)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOX_INPUT_NHW16WC4C:
			off = (((((size_t)y * (size_t)p->storage_shape[2] + (size_t)x / 16) * 16 + (size_t)x % 16)
			            * (size_t)p->storage_shape[4]
			        + (size_t)c / 4)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOX_INPUT_NH2HWC4C:
			off = (((((size_t)y / 2 * 2 + (size_t)y % 2) * (size_t)p->storage_shape[3] + (size_t)x)
			            * (size_t)p->storage_shape[4]
			        + (size_t)c / 4)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOX_INPUT_NH2C4HWC:
			off = (((((size_t)y / 2 * (size_t)p->storage_shape[2] + (size_t)c / 4) * 2 + (size_t)y % 2)
			            * (size_t)p->storage_shape[4]
			        + (size_t)x)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOX_INPUT_NCHWC:
			off = ((((size_t)(c / p->cblock) * (size_t)p->storage_shape[2] + (size_t)y)
			            * (size_t)p->storage_shape[3]
			        + (size_t)x)
			           * (size_t)p->cblock
			       + (size_t)(c % p->cblock));
			break;
		default:
			off = ((size_t)y * (size_t)grid_w + (size_t)x) * (size_t)p->channels + (size_t)c;
			break;
		}
		return p->data[off];
	}

	/* The anchor's channels when they lie back to back, NULL otherwise. */
	static inline const int8_t* yolox_plane_row(const yolox_plane_t* p, int grid_w, int y, int x)
	{
		size_t off;

		switch (p->input_fmt)
		{
		case YOLOX_INPUT_NHWC:
			off = ((size_t)y * (size_t)grid_w + (size_t)x) * (size_t)p->channels;
			break;
		case YOLOX_INPUT_NHW16WC4C:
			off = (((size_t)y * (size_t)p->storage_shape[2] + (size_t)x / 16) * 16 + (size_t)x % 16)
			      * (size_t)p->storage_shape[4] * 4;
			break;
		case YOLOX_INPUT_NH2HWC4C:
			off = ((size_t)y * (size_t)p->storage_shape[3] + (size_t)x) * (size_t)p->storage_shape[4] * 4;
			break;
		default:
			return NULL;
		}
		return p->data + off;
	}

	typedef struct
	{
		float iou_threshold;   /* IoU above this with a kept box suppresses */
		float score_threshold; /* a score must be above this to be a candidate */
		int   agnostic;        /* one suppression for all classes together */
		int   max_det;         /* rows of the output */
	} yolox_nms_cfg_t;

	typedef struct
	{
		int             nc;
		int             nms_enabled; /* contract yolox_tail_nms; nms is unused otherwise */
		yolox_nms_cfg_t nms;
	} yolox_tail_cfg_t;

	/*
	 * Built once at init. Every input is one of 256 codes, so the dequant and
	 * exp collapse into per-scale tables:
	 *   dq_lut[s][q + 128] = (float)q * dequant
	 *   wh_lut[s][q + 128] = stride * exp(dq_lut[s][q + 128]), exp being ORT's (common.c)
	 */
	typedef struct
	{
		yolox_tail_cfg_t cfg;
		int              nscales;
		size_t           anchors;  /* over every scale */
		size_t           out_rows; /* anchors, or min(max_det, anchors) after the NMS */
		float            dequant[YOLOX_MAX_SCALES];
		float            dq_lut[YOLOX_MAX_SCALES][256];
		float            wh_lut[YOLOX_MAX_SCALES][256];
		/*
		 * The screen, in the integer domain: gate[s][o + 128] is, for an
		 * objectness code o, the class code an anchor needs for its best score
		 * dq(o) * dq(c) to pass the threshold. The product is monotone in c,
		 * so for o > 0 an anchor passes exactly when its largest class code is
		 * >= gate (128: no code can), and for o < 0 exactly when its smallest
		 * is <= gate (-129: none can). o = 0 never passes (gate 128). Built
		 * from the same FP32 products the graph computes, so it is exact.
		 */
		int16_t gate[YOLOX_MAX_SCALES][256];
	} yolox_tail_ctx_t;

	/* Whether an anchor with objectness code o can pass at all. */
	static inline int yolox_gate_open(const yolox_tail_ctx_t* ctx, int s, int o)
	{
		const int g = ctx->gate[s][o + 128];
		return o > 0 ? g <= 127 : o < 0 && g >= -128;
	}

	/*
	 * An NMS candidate: an anchor whose best class score passes the threshold,
	 * decoded. `cls_mask` has a bit per class scoring `score` (the graph lets
	 * the anchor compete for each), `cls` is the first of them and `ties` how
	 * many more there are. The anchor's codes (5 + nc) are kept so the output
	 * is filled without reading the NPU buffer a second time.
	 */
	typedef struct
	{
		float    box[4]; /* cx, cy, w, h */
		float    score;
		int32_t  anchor; /* in output anchor order */
		int16_t  cls;
		int8_t   scale;
		int8_t   ties;
		uint64_t cls_mask[2];
		int8_t   codes[YOLOX_MAX_CH];
	} yolox_cand_t;

	/*
	 * NEON primitives (neon.c). Each has a portable scalar fallback giving
	 * bit-identical results, so the kernel builds and validates off aarch64.
	 */

	/*
	 * Copies len bytes out of uncached Device memory with as few transactions
	 * as possible: four independent 64-byte ld1 in flight, then 64, 16, 1.
	 */
	void yolox_device_copy(int8_t* dst, const int8_t* src, size_t len);

	/*
	 * How yolox_device_copy reads (layer 3): 1 = 32-byte ldp q pairs, best on
	 * in-order cores (A53: 0.27 GB/s against 0.07); 0 = four independent
	 * 64-byte ld1 in flight, best on out-of-order cores (A72: 1.0 GB/s against
	 * 0.35). Both copy the same bytes. Set once at init from the core type.
	 */
	void yolox_device_loads_set(int pairs);

	/*
	 * A box as onnxruntime's SuppressByIOU reads it (center_point_box 0, so
	 * [y1, x1, y2, x2]): "x" from corners 1 and 3, "y" from 0 and 2, each
	 * MaxMin'ed, area = (x_max - x_min) * (y_max - y_min). Computed once per
	 * candidate instead of once per pair.
	 */
	typedef struct
	{
		float x_min, x_max, y_min, y_max, area;
	} yolox_box_t;

	/* Boxes as separate arrays, for 4-wide loads. */
	typedef struct
	{
		float* x_min;
		float* x_max;
		float* y_min;
		float* y_max;
		float* area;
	} yolox_boxes_t;

	/* Whether SuppressByIOU(c, sel[j]) holds for some j < n, c being the candidate. */
	int yolox_iou_any(const yolox_box_t* c, const yolox_boxes_t* sel, size_t n, float iou_threshold);

	/*
	 * Screens n anchors of scale s whose 5 + nc codes start `stride` bytes
	 * apart from row0. For each that passes, writes its index in [0, n) to
	 * hit[] and its best class score to best[]; returns how many passed.
	 */
	int yolox_screen_rows(const yolox_tail_ctx_t* ctx,
	                      int                     s,
	                      const int8_t*           row0,
	                      size_t                  stride,
	                      int                     n,
	                      int16_t*                hit,
	                      float*                  best);

	/* out[i] = (float)q[i] * dequant, i < n: the graph's Cast then Mul. */
	void yolox_dequant_row(const int8_t* q, int n, float dequant, float* out);

	/*
	 * The classes c < nc with obj * ((float)cls[c] * dequant) == best, as bits
	 * of mask[2]. Returns how many; *first is the lowest (-1 when none).
	 */
	int yolox_class_ties(const int8_t* cls,
	                     int           nc,
	                     float         dequant,
	                     float         obj,
	                     float         best,
	                     uint64_t      mask[2],
	                     int*          first);

	typedef struct yolox_nms_scratch yolox_nms_scratch_t;

	yolox_nms_scratch_t* yolox_nms_scratch_new(const yolox_scale_t* scales, int nscales);
	void                 yolox_nms_scratch_free(yolox_nms_scratch_t* scratch);

	/* Returns 0, or negative on an invalid config. */
	int yolox_tail_init(yolox_tail_ctx_t*       ctx,
	                    const yolox_tail_cfg_t* cfg,
	                    const yolox_scale_t*    scales,
	                    int                     nscales);

	size_t yolox_tail_num_anchors(const yolox_scale_t* scales, int nscales);

	/*
	 * The 5 + nc decoded values of anchor `anchor` (output anchor order) of one
	 * image, read from its input: what the graph gathers for an output row
	 * before multiplying it by the keep mask. scales[] are the image's.
	 */
	/*
	 * One NHW16C4WC block (16 positions of a grid row) staged as dense codes
	 * [16][nch], kept while consecutive anchors fall in it. scale = -1: empty.
	 */
	typedef struct
	{
		const void* data;
		int         scale, gy, blk;
		int8_t      raw[YOLOX_MAX_CH / 4 * 64 + 64];
		int8_t      dense[16 * YOLOX_MAX_CH];
	} yolox_block_cache_t;

	void   yolox_tail_decode_anchor(const yolox_tail_ctx_t* ctx,
	                                const yolox_scale_t*    scales,
	                                int                     nscales,
	                                size_t                  anchor,
	                                float*                  out,
	                                yolox_block_cache_t*    cache);
	size_t yolox_tail_num_tiles(const yolox_scale_t* scales, int nscales);

	/*
	 * Screens and decodes every anchor of nimg images (scales[b * nscales ...]
	 * for image b) on every core of the pool as one job. cand[b] has a slot per
	 * anchor and receives image b's candidates, in anchor order, ncand[b] of
	 * them; count[b] has one entry per tile. Returns 0, negative on bad nimg.
	 */
	int yolox_tail_candidates(const yolox_tail_ctx_t* ctx,
	                          const yolox_scale_t*    scales,
	                          int                     nscales,
	                          int                     nimg,
	                          yolox_cand_t* const*    cand,
	                          int* const*             count,
	                          size_t*                 ncand);

	/*
	 * The decode alone (contract yolox_tail) for nimg images: every anchor, in
	 * anchor order, into out[b] ([anchors][5 + nc]). All the images' tiles are
	 * one job for the pool. Returns 0, or negative on bad nimg.
	 */
	int yolox_tail_dense(const yolox_tail_ctx_t* ctx,
	                     const yolox_scale_t*    scales,
	                     int                     nscales,
	                     int                     nimg,
	                     float* const*           out);

	/* Phase totals of one or more calls, collected when VAISW_YOLOX_PROFILE is set. */
	typedef struct
	{
		uint64_t decode_ns;   /* screen + candidate decode, all cores */
		uint64_t prepare_ns;  /* boxes and per-class candidate lists */
		uint64_t suppress_ns; /* NonMaxSuppression, (image, class) items */
		uint64_t nms_ns;      /* TopK and output rows */
		uint64_t total_ns;    /* the whole run() */
		uint64_t candidates;
		uint64_t images;
		uint64_t calls;
	} yolox_prof_t;

	uint64_t yolox_now_ns(void);

	/*
	 * The whole tail for nimg images: candidates, suppression, TopK, output
	 * rows. Image b reads scales[b * nscales ...], uses scratch[b], writes
	 * out[b] ([max_det][5 + nc]). `prof`, when not NULL, accumulates the
	 * phase times. Returns 0, or negative on failure.
	 */
	int yolox_tail_nms(const yolox_tail_ctx_t*     ctx,
	                   const yolox_scale_t*        scales,
	                   int                         nscales,
	                   int                         nimg,
	                   yolox_nms_scratch_t* const* scratch,
	                   float* const*               out,
	                   yolox_prof_t*               prof);

#ifdef __cplusplus
}
#endif

#endif /* YOLOX_TAIL_H */
