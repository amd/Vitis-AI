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
 * YOLOv5 detection tail, on its own or followed by its NMS: the subgraph left on
 * the CPU after the backbone and head run on the NPU. The contracts are the ones
 * pyVaisw's Yolov5TailMatcher (front_modules/neon_kernels/yolov5_tail.py) writes:
 *
 *   "yolov5_tail"      the decode alone: output [n, anchors, 5 + nc]
 *   "yolov5_tail_nms"  decode + NMS + TopK(max_det): output [n, max_det, 5 + nc]
 *
 * What the graph computes, and so what this kernel computes, operation for
 * operation (FP32 throughout, no operation fused or reordered):
 *
 *   inputs : one INT8 map per scale, logical NHWC [n, h, w, C], C >= na * (5 + nc)
 *            (the graph slices the first na * (5 + nc) channels: channel
 *            a * (5 + nc) + k is item k of anchor box a), in any of the NPU
 *            storage layouts of set_storage_layout() (plugin.c).
 *
 *   decode : v = Sigmoid((float)q * dequant)          (ORT's MLAS logistic, common.c)
 *            x  = stride * (((float)gx - 0.5) + 2 * v0)
 *            y  = stride * (((float)gy - 0.5) + 2 * v1)
 *            w  = anchor_w * ((2 * v2) * (2 * v2))
 *            h  = anchor_h * ((2 * v3) * (2 * v3))
 *            obj = v4, cls_k = v(5 + k)
 *            rows: scale after scale (sidecar order), in each anchor box after
 *            anchor box, in each the grid row-major: r = base_s + a*h*w + gy*w + gx.
 *
 *   nms    : score S_k = obj * cls_k, best M = max_k S_k.
 *            per class (agnostic 0): class k's NMS scores are Cast(S_k == M) * S_k,
 *              so an anchor competes, with score M, in every class it ties at M;
 *            agnostic (1): one class, scores M.
 *            ONNX NonMaxSuppression (ORT): score > score_threshold, best first,
 *            lower anchor first among equals, IoU > iou_threshold suppresses
 *            (ORT's SuppressByIOU on the corners [x - w/2, y - h/2, w/2 + x, h/2 + y]).
 *            keep[r] = 1 where any class selected r, else 0.
 *            TopK(max_det, largest, sorted) of keep[r] * M[r], the lower anchor
 *            first among equal values.
 *
 *   output : FLOAT32 [n, rows, 5 + nc], row j = keep[r_j] * decode(r_j):
 *            yolov5_tail:     every anchor, rows = anchors, decode(r) as is.
 *            yolov5_tail_nms: the kept anchors best first, then the lowest
 *            anchors not kept, multiplied by 0 (so -0.0 where decode < 0).
 *
 * None of those numbers are compiled in: nc, the grids, strides, anchor boxes,
 * dequant scales and the NMS parameters come from neon_kernel.json.
 */

#ifndef YOLOV5_TAIL_H
#define YOLOV5_TAIL_H

#include <stddef.h>
#include <stdint.h>

#include "parallel.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define YOLOV5_MAX_SCALES 4
#define YOLOV5_MAX_NA     8    /* anchor boxes per scale */
#define YOLOV5_MAX_NC     1024 /* classes */
#define YOLOV5_MAX_BATCH  32   /* images one call takes */

	typedef enum
	{
		YOLOV5_INPUT_NHWC = 0,
		YOLOV5_INPUT_NHW16C4WC, /* [N,H,W/16,C/4,16,4] */
		YOLOV5_INPUT_NHW16WC4C, /* [N,H,W/16,16,C/4,4] */
		YOLOV5_INPUT_NH2HWC4C,  /* [N,H/2,2,W,C/4,4]   */
		YOLOV5_INPUT_NH2C4HWC,  /* [N,H/2,C/4,2,W,4]   */
		YOLOV5_INPUT_NCHWC      /* [N,C/c,H,W,c], c = cblock (4 or 8) */
	} yolov5_input_fmt_t;

	/* One scale's input tensor, in logical or blocked DDR layout. */
	typedef struct
	{
		const int8_t*      data;
		yolov5_input_fmt_t input_fmt;
		int64_t            storage_shape[6];
		int                channels;  /* NHWC: bytes per grid position, padding included */
		int                cblock;    /* NCHWc channel block, unused otherwise */
		int                is_xrt_bo; /* data is uncached XRT_BO memory */
		size_t             row_bytes; /* staging bytes for one grid row (decode.c) */
	} yolov5_plane_t;

	typedef struct
	{
		yolov5_plane_t in;
		int            grid_h;
		int            grid_w;
		int            na; /* anchor boxes */
		float          stride;
		float          dequant;
		float          anchor[YOLOV5_MAX_NA][2]; /* w, h in pixels */
	} yolov5_scale_t;

	/* Channel c of grid position (y, x), from any supported layout. */
	static inline int8_t yolov5_plane_get(const yolov5_plane_t* p, int grid_w, int y, int x, int c)
	{
		size_t off;

		switch (p->input_fmt)
		{
		case YOLOV5_INPUT_NHW16C4WC:
			off = (((((size_t)y * (size_t)p->storage_shape[2] + (size_t)x / 16) * (size_t)p->storage_shape[3]
			         + (size_t)c / 4)
			            * 16
			        + (size_t)x % 16)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOV5_INPUT_NHW16WC4C:
			off = (((((size_t)y * (size_t)p->storage_shape[2] + (size_t)x / 16) * 16 + (size_t)x % 16)
			            * (size_t)p->storage_shape[4]
			        + (size_t)c / 4)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOV5_INPUT_NH2HWC4C:
			off = ((((size_t)y * (size_t)p->storage_shape[3] + (size_t)x) * (size_t)p->storage_shape[4]
			        + (size_t)c / 4)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOV5_INPUT_NH2C4HWC:
			off = (((((size_t)y / 2 * (size_t)p->storage_shape[2] + (size_t)c / 4) * 2 + (size_t)y % 2)
			            * (size_t)p->storage_shape[4]
			        + (size_t)x)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOV5_INPUT_NCHWC:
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

	typedef struct
	{
		float iou_threshold;   /* IoU above this with a kept box suppresses */
		float score_threshold; /* a score must be above this to be a candidate */
		int   agnostic;        /* one class for all (scores = best class score) */
		int   max_det;         /* k of the TopK: rows of the output */
	} yolov5_nms_cfg_t;

	typedef struct
	{
		int              nc;
		int              nms_enabled; /* contract yolov5_tail_nms; nms is unused otherwise */
		yolov5_nms_cfg_t nms;
	} yolov5_tail_cfg_t;

	/*
	 * Built once at init. Every value of the decode is a function of one code,
	 * so the graph's float operations on it are evaluated once per code:
	 *   sig[s][q + 128] = Sigmoid((float)q * dequant_s)
	 *   xy2[s][q + 128] = 2 * sig                           (Mul 2)
	 *   wh[s][a][j][q + 128] = anchor_j * ((2 * sig) * (2 * sig))   (Mul 2, Mul self, Mul anchor)
	 */
	typedef struct
	{
		yolov5_tail_cfg_t cfg;
		int               nscales;
		int               nch;                     /* 5 + nc: channels per anchor box */
		size_t            anchors;                 /* rows of the decode, every scale */
		size_t            base[YOLOV5_MAX_SCALES]; /* first row of each scale */
		size_t            out_rows;                /* anchors, or max_det after the NMS */
		int               mask_words;              /* uint64 words of a class tie mask */
		/*
		 * Segments: one (scale, anchor box, grid row), W anchors in a row of the
		 * output. seg_base[s] + a * grid_h + y numbers them in output order; the
		 * NMS counts candidates per segment so collecting skips the empty ones.
		 */
		size_t seg_base[YOLOV5_MAX_SCALES];
		size_t segs;
		int    seg_h[YOLOV5_MAX_SCALES];
		int    seg_w[YOLOV5_MAX_SCALES];
		int    seg_na[YOLOV5_MAX_SCALES];
		float  sig[YOLOV5_MAX_SCALES][256];
		float  xy2[YOLOV5_MAX_SCALES][256];
		float  wh[YOLOV5_MAX_SCALES][YOLOV5_MAX_NA][2][256];
		float  stride[YOLOV5_MAX_SCALES];
		/*
		 * The NMS screen in the integer domain (layer 2, P1/P2): gate[s][o + 128]
		 * is the smallest class code c with sig[o] * sig[c] > score_threshold,
		 * 128 when none. Built by brute force from the very FP32 products the
		 * graph computes. With sig non-decreasing in the code (checked:
		 * gate_ok), the product is non-decreasing in c, so an anchor's best
		 * score passes exactly when its largest class code is >= gate.
		 */
		int     gate_ok;
		int16_t gate[YOLOV5_MAX_SCALES][256];
		/*
		 * The gate opens (gate[o] <= 127) exactly for the objectness codes
		 * o >= gate_omin[s]: the best product sig[o] * sig[127] is non-decreasing
		 * in o. Read off the gate table and checked code by code at init;
		 * gate_omin_ok = 0 if that ever failed.
		 */
		int     gate_omin_ok;
		int16_t gate_omin[YOLOV5_MAX_SCALES];
	} yolov5_tail_ctx_t;

	/* Returns 0, or negative on an invalid config. */
	int yolov5_tail_init(yolov5_tail_ctx_t*       ctx,
	                     const yolov5_tail_cfg_t* cfg,
	                     const yolov5_scale_t*    scales,
	                     int                      nscales);

	/*
	 * NEON primitives (neon.c). Each has a portable scalar path giving
	 * bit-identical results, so the kernel builds and validates off aarch64.
	 */

	/* len bytes out of (possibly uncached Device) memory, 16-byte aligned loads. */
	void yolov5_device_copy(int8_t* dst, const int8_t* src, size_t len);

	/* out[i] = lut[q[i] + 128], i < n. */
	void yolov5_lut_row(const int8_t* q, int n, const float* lut, float* out);

	/*
	 * S[k] = obj * lut[q[k] + 128], k < nc; returns max_k S[k] (nc >= 1).
	 * obj and the table must be finite and >= +0 (here sigmoids, in [0, 1]):
	 * no product is then NaN or -0, the only cases where the NEON max and the
	 * scalar one could pick differently.
	 */
	float yolov5_class_scores(const int8_t* q, int nc, const float* lut, float obj, float* S);

	/* Bits of the k < nc with S[k] == best into mask[]; returns how many. */
	int yolov5_class_ties(const float* S, int nc, float best, uint64_t* mask);

	/* out[i] = k * in[i], i < n: the graph's Mul by the keep mask. */
	void yolov5_scale_row(const float* in, int n, float k, float* out);

	/* Device loads: 1 = ldp q pairs (in-order cores), 0 = 4 x 64-byte ld1 in flight. */
	void yolov5_device_loads_set(int pairs);

	/*
	 * The largest of the 16 codes at bytes lane, lane + 4, ..., lane + 60 of the
	 * 64-byte line at src (one channel of a 16-wide NHW16C4WC block), read from
	 * (possibly Device) memory with the core's load shape; the 16 codes go to
	 * out16. src must be 16-byte aligned.
	 */
	int yolov5_line_lane_max(const int8_t* src, int lane, int8_t* out16);

	/*
	 * Integer screen of nbox anchor boxes nch codes apart (codes[i * nch + k]):
	 * writes to hit[] the i whose largest class code (k = 5 .. 5 + nc) reaches
	 * gate[obj code + 128]; returns how many.
	 */
	int yolov5_screen(const int8_t* codes, int nbox, int nch, int nc, const int16_t* gate, int32_t* hit);

	/*
	 * A box as ORT's SuppressByIOU reads it (center_point_box 0, [y1, x1, y2, x2]):
	 * "x" from corners 1 and 3, "y" from 0 and 2, each MaxMin'ed, and
	 * area = (x_max - x_min) * (y_max - y_min).
	 */
	typedef struct
	{
		float x_min, x_max, y_min, y_max, area;
	} yolov5_box_t;

	/* Boxes as separate arrays, for 4-wide loads. */
	typedef struct
	{
		float* x_min;
		float* x_max;
		float* y_min;
		float* y_max;
		float* area;
		size_t cap;
	} yolov5_boxes_t;

	/* Whether SuppressByIOU(c, sel[j]) holds for some j < n (c the candidate). */
	int yolov5_iou_any(const yolov5_box_t* c, const yolov5_boxes_t* sel, int n, float iou_threshold);

	/*
	 * decode.c: staging and the per-anchor decode.
	 */

	/* Scratch to stage one grid row of any scale (raw bytes + dense codes). */
	typedef struct
	{
		int8_t*       raw;
		int8_t*       dense;
		const int8_t* codes; /* the staged row: raw or dense */
		int32_t*      hit;   /* screen hits of the row: grid_w * na at most */
		const void*   image; /* the input buffer it was staged from */
		int           scale; /* the row held, -1 none */
		int           y;

		/* Sparse staging (NHW16C4WC, see yolov5_stage_obj / yolov5_stage_box). */
		int8_t*     obj;       /* [na][grid_w] objectness codes of a row */
		int8_t*     box;       /* [16][nch] one anchor box of one 16-wide block */
		int8_t*     box_raw;   /* that block's lines as copied */
		const void* box_image; /* key of the block held: input, scale, row, box, block */
		int         box_scale; /* -1 none */
		int         box_y, box_a, box_blk;
	} yolov5_row_t;

	int  yolov5_row_alloc(yolov5_row_t* row, const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* scales);
	void yolov5_row_free(yolov5_row_t* row);

	/*
	 * Stages grid row y of scale s and returns its codes as dense
	 * [grid_w][na * (5 + nc)] (a pointer into row's buffers).
	 */
	const int8_t*
	yolov5_stage_row(const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* sc, int s, int y, yolov5_row_t* row);

	/*
	 * Layer 3, sparse staging: in NHW16C4WC ([h][w/16][c/4][16][4]) each group
	 * of 4 channels of a 16-wide block is one 64-byte line, so the objectness
	 * codes of a row are na lines per block out of c/4. The screen reads those
	 * only, and an anchor box's other channels only for the blocks where the
	 * gate lets some objectness through. Same codes, same arithmetic.
	 */
	int yolov5_sparse_layout(const yolov5_plane_t* p);

	/* row->obj[a * grid_w + x] = objectness code of anchor box a at (x, y). */
	void yolov5_stage_obj(const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* sc, int y, yolov5_row_t* row);

	/*
	 * The nch codes of anchor box a for the 16 positions of block blk of row y,
	 * as [16][nch] (positions past grid_w are padding). Kept in row until
	 * another block is asked for.
	 */
	const int8_t* yolov5_stage_box(const yolov5_tail_ctx_t* ctx,
	                               const yolov5_scale_t*    sc,
	                               int                      s,
	                               int                      y,
	                               int                      a,
	                               int                      blk,
	                               yolov5_row_t*            row);

	/* The scale, anchor box and grid cell of output row r. */
	void yolov5_anchor_pos(const yolov5_tail_ctx_t* ctx,
	                       const yolov5_scale_t*    scales,
	                       size_t                   r,
	                       int*                     s,
	                       int*                     a,
	                       int*                     y,
	                       int*                     x);

	/* The 5 + nc decoded values of anchor box a at (gx, gy) of scale s, from its codes q. */
	void yolov5_decode_anchor(const yolov5_tail_ctx_t* ctx,
	                          int                      s,
	                          int                      a,
	                          int                      gx,
	                          int                      gy,
	                          const int8_t*            q,
	                          float*                   out);

	/*
	 * Per-participant buffers of a parallel job (parallel.h): participant p
	 * stages rows in row[p] and keeps one class's selected boxes in sel[p].
	 * Everything a participant writes elsewhere is owned by the item it runs,
	 * so the result does not depend on how the items are split.
	 */
	typedef struct
	{
		yolov5_row_t   row[YOLOV5_PARALLEL_MAX_PARTS];
		yolov5_boxes_t sel[YOLOV5_PARALLEL_MAX_PARTS]; /* NMS only, grown on demand */
	} yolov5_work_t;

	int  yolov5_work_alloc(yolov5_work_t* work, const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* scales);
	void yolov5_work_free(yolov5_work_t* work);

	/*
	 * Items of a row job: image b, scale s, grid row y, for nimg images.
	 * scales[b * nscales + s] points at image b's inputs.
	 */
	size_t yolov5_row_items(const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* scales, int nimg);
	void   yolov5_row_item(const yolov5_tail_ctx_t* ctx,
	                       const yolov5_scale_t*    scales,
	                       size_t                   item,
	                       int*                     b,
	                       int*                     s,
	                       int*                     y);

	/* The decode alone (contract yolov5_tail) of nimg images, one job: out[b] is [anchors][5 + nc]. */
	int yolov5_tail_dense(const yolov5_tail_ctx_t* ctx,
	                      const yolov5_scale_t*    scales,
	                      int                      nimg,
	                      yolov5_work_t*           work,
	                      float* const*            out);

	/*
	 * nms.c: candidates, NonMaxSuppression, TopK and the output rows.
	 */
	typedef struct yolov5_nms_scratch yolov5_nms_scratch_t; /* one image's */

	yolov5_nms_scratch_t* yolov5_nms_scratch_new(const yolov5_tail_ctx_t* ctx);
	void                  yolov5_nms_scratch_free(yolov5_nms_scratch_t* scratch);

	/*
	 * The whole tail for nimg images: scales[b * nscales ...] point at image b's
	 * inputs, scratch[b] is its scratch, out[b] its [max_det][5 + nc] output.
	 */
	/* Phase totals, collected when VAISW_YOLOV5_PROFILE is set (layer 3, T0). */
	typedef struct
	{
		uint64_t screen_ns;   /* A: staging, screen, candidates */
		uint64_t collect_ns;  /* candidate lists per class */
		uint64_t suppress_ns; /* B: NonMaxSuppression */
		uint64_t output_ns;   /* C: TopK and output rows */
		uint64_t total_ns;    /* the whole run() */
		uint64_t candidates;
		uint64_t images;
		uint64_t calls;
	} yolov5_prof_t;

	uint64_t yolov5_now_ns(void);

	int yolov5_tail_nms(const yolov5_tail_ctx_t*     ctx,
	                    const yolov5_scale_t*        scales,
	                    int                          nimg,
	                    yolov5_nms_scratch_t* const* scratch,
	                    yolov5_work_t*               work,
	                    float* const*                out,
	                    yolov5_prof_t*               prof);

#ifdef __cplusplus
}
#endif

#endif /* YOLOV5_TAIL_H */
