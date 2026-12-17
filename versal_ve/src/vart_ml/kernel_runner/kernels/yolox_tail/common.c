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

/* Tables and sizing shared by the YOLOX tail's decode and NMS. */

/* mlas_expf() spells out every fused multiply-add it wants; nothing else may fuse. */
#pragma GCC optimize("fp-contract=off")

#include "yolox_tail.h"

#include <math.h>
#include <string.h>
#include <time.h>

/*
 * onnxruntime's Exp, operation for operation: MLAS's MlasComputeExpVector
 * (onnxruntime/core/mlas/lib/compute.cpp), the generic kernel aarch64 builds
 * run, where MlasMultiplyAddFloat32x4 is a fused vfmaq_f32. It is not
 * correctly rounded -- glibc's expf differs from it by an ULP on 19 of the 256
 * codes at dequant 1/32 -- so the table is built with it to give the box sizes
 * ORT gives on the board.
 */
static float mlas_expf(float x)
{
	const float   rounding_bias = 12582912.f; /* MLAS_ROUNDING_BIAS_MAGIC */
	const int32_t min_exponent  = (int32_t)0xC1000000;
	const int32_t max_exponent  = (int32_t)0x3F800000;

	/* MlasClampFloat32x4: max(lower, x), then min(upper, x). */
	x = -103.9720840454f > x ? -103.9720840454f : x;
	x = 88.7762626647950f < x ? 88.7762626647950f : x;

	const float biased = fmaf(x, 1.44269504088896341f, rounding_bias);
	const float m      = biased - rounding_bias;

	x = fmaf(m, -6.93145752e-1f, x);
	x = fmaf(m, -1.42860677e-6f, x);

	uint32_t bits;
	memcpy(&bits, &biased, sizeof(bits));

	int32_t overflow = (int32_t)(bits << 23);
	int32_t normal   = overflow;
	normal           = normal < max_exponent ? normal : max_exponent;
	normal           = normal > min_exponent ? normal : min_exponent;
	overflow         = (int32_t)((uint32_t)overflow - (uint32_t)normal + (uint32_t)max_exponent);
	normal           = (int32_t)((uint32_t)normal + (uint32_t)max_exponent);

	float overflow_f, normal_f;
	memcpy(&overflow_f, &overflow, sizeof(overflow_f));
	memcpy(&normal_f, &normal, sizeof(normal_f));

	float p = 0x1.694000p-10f;
	p       = fmaf(p, x, 0x1.125edcp-7f);
	p       = fmaf(p, x, 0x1.555b5ap-5f);
	p       = fmaf(p, x, 0x1.555450p-3f);
	p       = fmaf(p, x, 0x1.fffff6p-2f);
	p       = fmaf(p, x, 0x1.000000p+0f);

	x = x * overflow_f;
	p = fmaf(p, x, overflow_f);
	return p * normal_f;
}

uint64_t yolox_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

size_t yolox_tail_num_anchors(const yolox_scale_t* scales, int nscales)
{
	size_t n = 0;
	for (int s = 0; s < nscales; s++)
		n += (size_t)scales[s].grid_h * (size_t)scales[s].grid_w;
	return n;
}

int
yolox_tail_init(yolox_tail_ctx_t* ctx, const yolox_tail_cfg_t* cfg, const yolox_scale_t* scales, int nscales)
{
	if (ctx == NULL || cfg == NULL || scales == NULL || nscales <= 0 || nscales > YOLOX_MAX_SCALES)
		return -1;
	if (cfg->nc <= 0 || 5 + cfg->nc > YOLOX_MAX_CH)
		return -2;
	if (cfg->nms_enabled
	    && (!(cfg->nms.iou_threshold >= 0.0f && cfg->nms.iou_threshold <= 1.0f)
	        || !isfinite(cfg->nms.score_threshold)))
		return -3;
	if (cfg->nms_enabled && cfg->nms.max_det <= 0)
		return -4;

	memset(ctx, 0, sizeof(*ctx));
	ctx->cfg     = *cfg;
	ctx->nscales = nscales;
	ctx->anchors = yolox_tail_num_anchors(scales, nscales);
	/* The graph's TopK keeps min(max_det, anchors) (pyVaisw read_nms: kept). */
	ctx->out_rows =
	    cfg->nms_enabled && (size_t)cfg->nms.max_det < ctx->anchors ? (size_t)cfg->nms.max_det : ctx->anchors;

	for (int s = 0; s < nscales; s++)
	{
		const yolox_scale_t* const sc = &scales[s];

		if (sc->grid_h <= 0 || sc->grid_w <= 0 || !(sc->stride > 0.0f) || !isfinite(sc->stride)
		    || !(sc->dequant > 0.0f) || !isfinite(sc->dequant))
			return -5;

		/* The graph's Cast then Mul, and Exp then Mul by the stride: the same
		 * FP32 operations, once per code. */
		for (int i = 0; i < 256; i++)
		{
			const float dq    = (float)(i - 128) * sc->dequant;
			ctx->dq_lut[s][i] = dq;
			ctx->wh_lut[s][i] = sc->stride * mlas_expf(dq);
		}
		ctx->dequant[s] = sc->dequant;

		/*
		 * The screen gate (see yolox_tail_ctx_t::gate), from the very products
		 * the graph computes: Mul(obj, cls) in FP32, compared > threshold. For
		 * a positive obj the passing class codes are the codes from the lowest
		 * passing one up, for a negative obj from the highest down.
		 */
		const float* const dq  = ctx->dq_lut[s];
		const float        thr = cfg->nms.score_threshold;

		for (int o = -128; o < 128; o++)
		{
			const float obj = dq[o + 128];
			int         g   = o < 0 ? -129 : 128;

			if (o > 0)
			{
				for (int c = -128; c < 128; c++)
					if (obj * dq[c + 128] > thr)
					{
						g = c;
						break;
					}
			}
			else if (o < 0)
			{
				for (int c = 127; c >= -128; c--)
					if (obj * dq[c + 128] > thr)
					{
						g = c;
						break;
					}
			}
			ctx->gate[s][o + 128] = (int16_t)g;
		}
	}

	return 0;
}
