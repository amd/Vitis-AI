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
 * YOLOv8 detection tail, the subgraph left on the CPU after the backbone runs
 * on the NPU. The exported graph is 31 ONNX nodes that vart_ml_runner would
 * otherwise hand to ONNX Runtime.
 *
 * Contract, for the COCO model at 640x640:
 *
 *   inputs : 3x INT8, logical NHWC  [1, 80, 80, 144]
 *                                   [1, 40, 40, 144]
 *                                   [1, 20, 20, 144]
 *            storage may be contiguous NHWC or Ultrascale/AIE1 DDR64
 *            144 = 4*reg_max (=64, DFL box logits) + nc (=80, class logits)
 *            each tensor carries its own per-tensor dequant scale
 *            (0.25, 0.125, ... - they differ between scales)
 *
 *            Some exports never join the two branches on the NPU and hand over
 *            six tensors instead, a 4*reg_max one and an nc one per scale, each
 *            quantised on its own. The kernel reads a scale as two planes for
 *            that reason; a joined tensor is the case where both planes are the
 *            same buffer and the class one starts at channel 4*reg_max.
 *
 *   output : [1, 84, 8400] FLOAT32, CHANNEL-major
 *            channels 0..3  = box, xywh in pixels
 *            channels 4..83 = per-class sigmoid scores
 *            8400 = 80*80 + 40*40 + 20*20, anchors ordered 80s then 40s then 20s
 *
 * A model whose object detection score threshold has been moved above the head
 * has the same contract with one anchor in a hundred actually decoded: the tail
 * is given a threshold, and every anchor whose best class logit does not pass
 * it reads as zero, boxes included. That is what the exported graph computes --
 * it selects its candidates, decodes those and scatters them into a tensor of
 * zeroes -- and it is where the kernel earns most of its time, because the DFL
 * softmax is the expensive half of the tail and is then never evaluated for the
 * anchors nothing was detected on.
 *
 * None of those numbers are compiled in: nc, reg_max, the grids, the strides,
 * the dequant scales and the threshold all come from the neon_kernel.json that
 * pyVaisw emits next to the node's .onnx at export time, which is why one
 * installed copy of this kernel serves every YOLOv8 tail it matches, threshold
 * or not. See plugin.c.
 *
 * With NHWC storage one anchor's 144 values are contiguous. DDR64 instead
 * blocks width/height and channels in groups of 16/2 and 4, and AIE-ML v1c's
 * N_C_H_W_c puts the channel block outside the grid entirely; the kernel
 * indexes those representations directly rather than materialising an NHWC
 * copy. The channel-major output transpose is resolved inside a tile that
 * stays in L1.
 */

#ifndef YOLOV8_TAIL_H
#define YOLOV8_TAIL_H

#include "profile.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define YOLOV8_MAX_SCALES 4

/*
 * Upper bound on 4 + nc. The NEON kernel stages a tile of transposed results in
 * a fixed-size L1-resident buffer of this many channels, so a config exceeding
 * it is rejected at init rather than overflowing the stage.
 */
#define YOLOV8_MAX_OUT_CH 128

	typedef enum
	{
		YOLOV8_INPUT_NHWC = 0,
		YOLOV8_INPUT_NHW16C4WC,
		YOLOV8_INPUT_NHW16WC4C,
		YOLOV8_INPUT_NH2HWC4C,
		YOLOV8_INPUT_NH2C4HWC,
		/*
		 * [N,C/c,H,W,c], the AIE-ML v1c DDR layout that
		 * runOptimization.ddrShape=N_C_H_W_c asks for. The channel block is
		 * the outermost axis, so a whole row of anchors is contiguous within
		 * one block and an anchor's channels are not: they sit c at a time,
		 * one block stride apart. `cblock` is c, 4 or 8.
		 */
		YOLOV8_INPUT_NCHWC
	} yolov8_input_fmt_t;

	typedef enum
	{
		YOLOV8_BOX_XYWH = 0, /* centre x, centre y, width, height - what the export produces */
		YOLOV8_BOX_XYXY = 1
	} yolov8_box_fmt_t;

	/*
	 * One run of channels of one detection scale, and how to find it: either
	 * the DFL box logits or the class logits. `channels` is the width of the
	 * tensor the run lives in and `base` where the run starts inside it, so a
	 * branch of a joined tensor and a tensor of its own are the same thing
	 * read two ways.
	 */
	typedef struct
	{
		const int8_t*      data;
		float              in_scale; /* per-tensor dequant scale for THIS tensor */
		yolov8_input_fmt_t input_fmt;
		int64_t            storage_shape[6];
		int                channels;
		int                base;
		int                cblock;    /* channel block of NCHWc, unused otherwise */
		int                is_xrt_bo; /* 1 when data points directly to uncached XRT_BO memory */
	} yolov8_plane_t;

	/* One detection scale, in logical or blocked DDR layout. */
	typedef struct
	{
		yolov8_plane_t box; /* 4*reg_max DFL logits */
		yolov8_plane_t cls; /* nc class logits */
		int            grid_h;
		int            grid_w;
		float          stride; /* 8, 16, 32 */
	} yolov8_scale_t;

	/*
	 * Read entry `i` of a plane at logical NHWC coordinate (y, x), from either
	 * contiguous NHWC or Ultrascale/AIE1 DDR64 storage.
	 */
	static inline int8_t yolov8_plane_get(const yolov8_plane_t* p, int grid_w, int y, int x, int i)
	{
		const int c = p->base + i;
		size_t    off;

		switch (p->input_fmt)
		{
		case YOLOV8_INPUT_NHW16C4WC:
			/* [N,H,W/16,C/4,16,4] */
			off = (((((size_t)y * (size_t)p->storage_shape[2] + (size_t)x / 16) * (size_t)p->storage_shape[3]
			         + (size_t)c / 4)
			            * 16
			        + (size_t)x % 16)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOV8_INPUT_NHW16WC4C:
			/* [N,H,W/16,16,C/4,4] */
			off = (((((size_t)y * (size_t)p->storage_shape[2] + (size_t)x / 16) * 16 + (size_t)x % 16)
			            * (size_t)p->storage_shape[4]
			        + (size_t)c / 4)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOV8_INPUT_NH2HWC4C:
			/* [N,H/2,2,W,C/4,4] */
			off = (((((size_t)y / 2 * 2 + (size_t)y % 2) * (size_t)p->storage_shape[3] + (size_t)x)
			            * (size_t)p->storage_shape[4]
			        + (size_t)c / 4)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOV8_INPUT_NH2C4HWC:
			/* [N,H/2,C/4,2,W,4] */
			off = (((((size_t)y / 2 * (size_t)p->storage_shape[2] + (size_t)c / 4) * 2 + (size_t)y % 2)
			            * (size_t)p->storage_shape[4]
			        + (size_t)x)
			           * 4
			       + (size_t)c % 4);
			break;
		case YOLOV8_INPUT_NCHWC:
			/* [N,C/c,H,W,c] */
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

	/*
	 * The anchor's run of channels when they lie back to back, NULL when they
	 * do not and have to be indexed one at a time.
	 *
	 * Two of the four DDR64 layouts end in (C/4, 4), which leaves an anchor's
	 * channels as contiguous as NHWC leaves them; only the address of the
	 * first one differs. Handing those a pointer is what puts them on the
	 * vectorised class scan and the contiguous DFL read instead of on a
	 * per-byte index, and it costs nothing but the address arithmetic below.
	 */
	static inline const int8_t* yolov8_plane_row(const yolov8_plane_t* p, int grid_w, int y, int x)
	{
		size_t off;

		switch (p->input_fmt)
		{
		case YOLOV8_INPUT_NHWC:
			off = ((size_t)y * (size_t)grid_w + (size_t)x) * (size_t)p->channels;
			break;
		case YOLOV8_INPUT_NHW16WC4C:
			/* [N,H,W/16,16,C/4,4] */
			off = (((size_t)y * (size_t)p->storage_shape[2] + (size_t)x / 16) * 16 + (size_t)x % 16)
			      * (size_t)p->storage_shape[4] * 4;
			break;
		case YOLOV8_INPUT_NH2HWC4C:
			/* [N,H/2,2,W,C/4,4]; the two height dimensions recompose into y */
			off = ((size_t)y * (size_t)p->storage_shape[3] + (size_t)x) * (size_t)p->storage_shape[4] * 4;
			break;
		default:
			return NULL;
		}
		return p->data + off + (size_t)p->base;
	}

	/*
	 * A non maximum suppression after the tail, as the export's NMS
	 * postprocess writes it: ONNX NonMaxSuppression over the xyxy corners of
	 * the head's boxes, one class at a time on the score of each anchor's best
	 * class unless `agnostic`, then the max_det kept anchors with the best
	 * scores, best first. The output is then [4 + nc, max_det] rather than
	 * [4 + nc, anchors], with the columns past the kept ones left at zero.
	 */
	typedef struct
	{
		int   enabled;
		float iou_threshold;   /* overlapping a better box by more than this suppresses */
		float score_threshold; /* a box scoring no more than this is not a candidate */
		int   agnostic;        /* one suppression for every class together */
		int   max_det;
	} yolov8_nms_cfg_t;

	typedef struct
	{
		int              nc;      /* number of classes, 80 for COCO */
		int              reg_max; /* DFL bins, 16 for YOLOv8 */
		yolov8_box_fmt_t box_fmt;
		/*
		 * Whether the tail only decodes the anchors a score threshold keeps,
		 * and the threshold it keeps them by. The value is compared against the
		 * dequantised class logits, that is before the sigmoid of the class
		 * branch, which is where the graph compares it: the sigmoid is
		 * increasing, so the same anchors pass either side of it.
		 */
		int              score_select;
		float            score_threshold;
		yolov8_nms_cfg_t nms;
	} yolov8_tail_cfg_t;

	/*
	 * Precomputed state, built once at model load.
	 *
	 * Because the tail input is INT8, every transcendental is a function of one of
	 * only 256 values, so exp() and sigmoid() collapse into tables and the hot loop
	 * evaluates no transcendentals at all. Tables are per input tensor because the
	 * dequant scales differ between scales: exp from the box plane's, sigmoid from
	 * the class plane's, which are the same number only when the two share a tensor.
	 */
	typedef struct
	{
		yolov8_tail_cfg_t cfg;
		int               nscales;
		float             exp_lut[YOLOV8_MAX_SCALES][256];
		float             sigmoid_lut[YOLOV8_MAX_SCALES][256];
		int               exp_lut_safe[YOLOV8_MAX_SCALES];
		/*
		 * The score threshold, back in the quantised domain: the lowest int8
		 * class logit of this scale's class plane that passes it. The graph
		 * compares dequant * (float)q, and multiplying by a positive scale keeps the
		 * order of the codes, so an anchor passes exactly when the largest of
		 * its class codes is at least this one. 128 means none of them can.
		 * Left at -128, every anchor is decoded.
		 */
		int keep_from[YOLOV8_MAX_SCALES];
		/*
		 * The lowest class code an anchor needs to be an NMS candidate: both
		 * keep_from and a score, after the sigmoid, above the NMS threshold.
		 * Unused without an NMS.
		 */
		int candidate_from[YOLOV8_MAX_SCALES];
	} yolov8_tail_ctx_t;

	/*
	 * An anchor that is an NMS candidate, decoded. `cls` is the first class
	 * scoring `score` and `ties` how many more do: the graph lets an anchor
	 * compete for every class equal to its best, and the sigmoid can round
	 * neighbouring codes to the same score.
	 */
	typedef struct
	{
		float   box[4]; /* as the head outputs it */
		float   score;  /* of the best class, after the sigmoid */
		int32_t anchor; /* in the output's anchor order */
		int16_t cls;
		int8_t  scale;
		int8_t  ties;
		/* INT8 class codes cached at decode time to avoid a second XRT_BO read
		 * in the output fill.  Sized to YOLOV8_MAX_OUT_CH - 4 (max nc). */
		int8_t cls_codes[YOLOV8_MAX_OUT_CH - 4];
	} yolov8_cand_t;

	/*
	 * What one image's NMS works in. A run of the kernel owns one for its
	 * duration: they are not shared between concurrent runs.
	 */
	typedef struct yolov8_nms_scratch yolov8_nms_scratch_t;

	yolov8_nms_scratch_t* yolov8_nms_scratch_new(const yolov8_scale_t* scales, int nscales);
	void                  yolov8_nms_scratch_free(yolov8_nms_scratch_t* scratch);

	/* The width of the output's anchor axis: max_det, or every anchor when fewer. */
	size_t yolov8_tail_nms_out_cols(const yolov8_tail_ctx_t* ctx, const yolov8_scale_t* scales, int nscales);

	/* Returns 0 on success, negative on invalid config. */
	int yolov8_tail_init(yolov8_tail_ctx_t*       ctx,
	                     const yolov8_tail_cfg_t* cfg,
	                     const yolov8_scale_t*    scales,
	                     int                      nscales);

	size_t yolov8_tail_num_anchors(const yolov8_scale_t* scales, int nscales);
	size_t yolov8_tail_out_elems(const yolov8_tail_ctx_t* ctx, const yolov8_scale_t* scales, int nscales);

	/*
	 * Scalar FP32 reference: real expf()/logistic, softmax with max subtraction,
	 * no tables and no tiling. Defines correctness for the NEON kernel. Nothing on
	 * the inference path calls it; it is here so the kernel keeps a checkable
	 * definition of what it is supposed to compute.
	 */
	void yolov8_tail_ref(const yolov8_tail_ctx_t* ctx, const yolov8_scale_t* scales, int nscales, float* out);

	/*
	 * Tiled NEON kernel: one fused pass, no intermediate tensors, no separate
	 * transpose stage. Falls back to portable C off aarch64. Runs the tiles on
	 * every core the pool has.
	 *
	 * `prof` is NULL on the ordinary path and costs nothing there; when it is
	 * not, it collects one frame's phase breakdown. See profile.h.
	 */
	void yolov8_tail_neon(const yolov8_tail_ctx_t* ctx,
	                      const yolov8_scale_t*    scales,
	                      int                      nscales,
	                      float*                   out,
	                      yolov8_prof_t*           prof);

	/* Most images a batched call takes. */
#define YOLOV8_MAX_BATCH 32

	/*
	 * yolov8_tail_neon for nimg images at once, without profiling: image b
	 * reads scales[b * nscales ...] and writes out[b]. Returns 0, or negative
	 * when nimg is out of range or memory runs out.
	 */
	int yolov8_tail_neon_batch(const yolov8_tail_ctx_t* ctx,
	                           const yolov8_scale_t*    scales,
	                           int                      nscales,
	                           int                      nimg,
	                           float* const*            out);

	/*
	 * The tail followed by its NMS, into out[4 + nc][yolov8_tail_nms_out_cols],
	 * for nimg images: image b reads scales[b * nscales ...], uses scratch[b]
	 * and writes out[b]. Only the candidates are decoded, every image's on
	 * every core the pool has, as one job; the suppression then runs on the
	 * calling thread over those few. Returns 0,
	 * or negative when the scratch could not grow to the candidates found.
	 */
	int yolov8_tail_nms(const yolov8_tail_ctx_t*     ctx,
	                    const yolov8_scale_t*        scales,
	                    int                          nscales,
	                    int                          nimg,
	                    yolov8_nms_scratch_t* const* scratch,
	                    float* const*                out);

	/*
	 * Internal to the kernel, between neon.c and nms.c.
	 *
	 * Decodes every candidate of nimg images (scales[b * nscales ...] for
	 * image b) into cand[b][], which has a slot per anchor, and sets ncand[b]
	 * to how many there are, in anchor order from cand[b][0]. count[b][] has
	 * one per yolov8_tail_num_tiles. All the images are one job for the pool.
	 * Returns 0, or negative when nimg is out of range or memory runs out.
	 */
	size_t yolov8_tail_num_tiles(const yolov8_scale_t* scales, int nscales);
	int    yolov8_tail_candidates(const yolov8_tail_ctx_t* ctx,
	                              const yolov8_scale_t*    scales,
	                              int                      nscales,
	                              int                      nimg,
	                              yolov8_cand_t* const*    cand,
	                              int* const*              count,
	                              size_t*                  ncand);
	/* The class codes of the anchor at (gy, gx), back to back. Never NULL. */
	const int8_t* yolov8_tail_class_row(const yolov8_scale_t* sc, int nc, int gy, int gx, int8_t* scratch);

#ifdef __cplusplus
}
#endif

#endif /* YOLOV8_TAIL_H */
