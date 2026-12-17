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
 * Setup shared by the reference and the NEON kernel: lookup-table construction
 * and output sizing.
 */

#include "yolov8_tail.h"

#include <math.h>
#include <string.h>

/*
 * The sigmoid onnxruntime's Sigmoid computes: MLAS's rational approximation,
 * whose multiply-adds are fused on both x86 and aarch64. It differs from
 * 1 / (1 + exp(-x)) by a rounding on most codes, and is not even monotonic
 * next to 1, which is enough to rank two anchors the other way round in an NMS.
 */
static float mlas_logistic(float x)
{
	const float v  = fminf(fmaxf(x, -18.0f), 18.0f);
	const float x2 = v * v;

	float p = fmaf(x2, 4.37031012579801e-11f, 1.15627324459942e-07f);
	p       = fmaf(p, x2, 6.08574864600143e-05f);
	p       = fmaf(p, x2, 8.51377133304701e-03f);
	p       = fmaf(p, x2, 2.48287947061529e-01f);
	p       = p * v;

	float q = fmaf(x2, 6.10247389755681e-13f, 5.76102136993427e-09f);
	q       = fmaf(q, x2, 6.29106785017040e-06f);
	q       = fmaf(q, x2, 1.70198817374094e-03f);
	q       = fmaf(q, x2, 1.16817656904453e-01f);
	q       = fmaf(q, x2, 9.93151921023180e-01f);

	return fminf(fmaxf(p / q + 0.5f, 0.0f), 1.0f);
}

int yolov8_tail_init(yolov8_tail_ctx_t*       ctx,
                     const yolov8_tail_cfg_t* cfg,
                     const yolov8_scale_t*    scales,
                     int                      nscales)
{
	if (ctx == NULL || cfg == NULL || scales == NULL)
		return -1;
	if (cfg->reg_max <= 0 || cfg->reg_max > 16)
		return -2;
	if (cfg->nc <= 0)
		return -3;
	if (4 + cfg->nc > YOLOV8_MAX_OUT_CH)
		return -6; /* would overflow the NEON kernel's tile stage */
	if (nscales <= 0 || nscales > YOLOV8_MAX_SCALES)
		return -4;

	memset(ctx, 0, sizeof(*ctx));
	ctx->cfg     = *cfg;
	ctx->nscales = nscales;

	for (int s = 0; s < nscales; s++)
	{
		/* The two branches of a scale are quantised apart when they reach the
		 * CPU as separate tensors, so each table is built from the scale of
		 * the plane whose codes it will be indexed by. */
		const float box_sc = scales[s].box.in_scale;
		const float cls_sc = scales[s].cls.in_scale;

		if (!(box_sc > 0.0f) || !(cls_sc > 0.0f))
			return -5;
		if (scales[s].box.channels <= 0 || scales[s].cls.channels <= 0)
			return -7;
		if (scales[s].box.base < 0 || scales[s].box.base + 4 * cfg->reg_max > scales[s].box.channels)
			return -7;
		if (scales[s].cls.base < 0 || scales[s].cls.base + cfg->nc > scales[s].cls.channels)
			return -7;

		/*
		 * Softmax input range is box_sc * [-128, 127]. If that stays inside what
		 * expf() can represent, the raw table is safe and the hot loop can skip
		 * the max-finding pass, since softmax normalisation cancels it anyway.
		 */
		ctx->exp_lut_safe[s] = (box_sc * 128.0f < 80.0f) ? 1 : 0;

		for (int i = 0; i < 256; i++)
		{
			ctx->exp_lut[s][i]     = expf(box_sc * (float)(i - 128));
			ctx->sigmoid_lut[s][i] = mlas_logistic(cls_sc * (float)(i - 128));
		}

		/*
		 * Turn the threshold into the lowest code that passes it, so the hot
		 * loop compares int8 and never dequantises an anchor it drops. Done by
		 * walking the codes rather than by dividing, because that is the
		 * comparison the graph makes and rounding it the other way would keep
		 * or drop the anchors sitting exactly on the threshold.
		 */
		ctx->keep_from[s] = -128;
		if (cfg->score_select)
		{
			int q = -128;
			while (q <= 127 && !(cls_sc * (float)q > cfg->score_threshold))
				q++;
			ctx->keep_from[s] = q;
		}

		/* Walked on the table for the same reason: the comparison is on the
		 * sigmoid the output carries. */
		ctx->candidate_from[s] = ctx->keep_from[s];
		if (cfg->nms.enabled)
			while (ctx->candidate_from[s] <= 127
			       && !(ctx->sigmoid_lut[s][ctx->candidate_from[s] + 128] > cfg->nms.score_threshold))
				ctx->candidate_from[s]++;
	}

	if (cfg->nms.enabled && cfg->nms.max_det <= 0)
		return -8;

	return 0;
}

size_t yolov8_tail_nms_out_cols(const yolov8_tail_ctx_t* ctx, const yolov8_scale_t* scales, int nscales)
{
	const size_t na = yolov8_tail_num_anchors(scales, nscales);

	return (size_t)ctx->cfg.nms.max_det < na ? (size_t)ctx->cfg.nms.max_det : na;
}

size_t yolov8_tail_num_anchors(const yolov8_scale_t* scales, int nscales)
{
	size_t n = 0;
	for (int s = 0; s < nscales; s++)
		n += (size_t)scales[s].grid_h * (size_t)scales[s].grid_w;
	return n;
}

size_t yolov8_tail_out_elems(const yolov8_tail_ctx_t* ctx, const yolov8_scale_t* scales, int nscales)
{
	const size_t cols = ctx->cfg.nms.enabled ? yolov8_tail_nms_out_cols(ctx, scales, nscales)
	                                         : yolov8_tail_num_anchors(scales, nscales);

	return cols * (size_t)(4 + ctx->cfg.nc);
}
