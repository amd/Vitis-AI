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
 * Init-time tables of the YOLOv5 tail: every decoded value is a function of one
 * INT8 code, so the graph's float operations on it are evaluated here once per
 * code, in the graph's order, and looked up at run time.
 */

#pragma GCC optimize("fp-contract=off")

#include "yolov5_tail.h"

#include <math.h>
#include <time.h>
#include <string.h>

/*
 * ORT's Sigmoid: MLAS's logistic kernel (onnxruntime/core/mlas/lib/logistic.cpp),
 * a rational approximation evaluated with MlasMultiplyAddFloat32x4, which is a
 * fused multiply-add on aarch64 (vfmaq_f32) and in ORT's x86 AVX2 kernel, hence
 * fmaf() here. Checked bitwise against ORT's Sigmoid on all the codes of a 2^-k
 * dequant and on 1M random floats in [-30, 30].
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

int yolov5_tail_init(yolov5_tail_ctx_t*       ctx,
                     const yolov5_tail_cfg_t* cfg,
                     const yolov5_scale_t*    scales,
                     int                      nscales)
{
	if (ctx == NULL || cfg == NULL || scales == NULL)
		return -1;
	if (cfg->nc <= 0 || cfg->nc > YOLOV5_MAX_NC)
		return -2;
	if (nscales <= 0 || nscales > YOLOV5_MAX_SCALES)
		return -3;

	memset(ctx, 0, sizeof(*ctx));
	ctx->cfg        = *cfg;
	ctx->nscales    = nscales;
	ctx->nch        = 5 + cfg->nc;
	ctx->mask_words = cfg->nms.agnostic ? 1 : (cfg->nc + 63) / 64;

	size_t rows = 0;
	for (int s = 0; s < nscales; s++)
	{
		const yolov5_scale_t* const sc = &scales[s];

		if (sc->na <= 0 || sc->na > YOLOV5_MAX_NA)
			return -4;
		ctx->base[s]     = rows;
		ctx->seg_base[s] = ctx->segs;
		ctx->seg_h[s]    = sc->grid_h;
		ctx->seg_w[s]    = sc->grid_w;
		ctx->seg_na[s]   = sc->na;
		ctx->segs += (size_t)sc->na * (size_t)sc->grid_h;
		ctx->stride[s] = sc->stride;
		rows += (size_t)sc->na * (size_t)sc->grid_h * (size_t)sc->grid_w;

		for (int i = 0; i < 256; i++)
		{
			/* Cast, then Mul by the scale; then Sigmoid. */
			const float v   = mlas_logistic((float)(i - 128) * sc->dequant);
			const float two = 2.0f * v; /* Mul(2, sigmoid) */

			ctx->sig[s][i] = v;
			ctx->xy2[s][i] = two;
			for (int a = 0; a < sc->na; a++)
			{
				const float sq = two * two; /* the square, as Mul(x, x) */

				ctx->wh[s][a][0][i] = sc->anchor[a][0] * sq;
				ctx->wh[s][a][1][i] = sc->anchor[a][1] * sq;
			}
		}
	}
	ctx->anchors = rows;

	/* The integer screen: valid only if every table is non-decreasing. */
	ctx->gate_ok = 1;
	for (int s = 0; s < nscales; s++)
		for (int i = 1; i < 256; i++)
			if (!(ctx->sig[s][i - 1] <= ctx->sig[s][i]))
				ctx->gate_ok = 0;
	if (cfg->nms_enabled)
		for (int s = 0; s < nscales; s++)
			for (int o = 0; o < 256; o++)
			{
				int g = 128;
				for (int c = 0; c < 256; c++)
					if (ctx->sig[s][o] * ctx->sig[s][c] > cfg->nms.score_threshold)
					{
						g = c - 128;
						break;
					}
				ctx->gate[s][o] = (int16_t)g;
			}

	/* The gate as a threshold on the objectness code, when it is one. */
	ctx->gate_omin_ok = cfg->nms_enabled && ctx->gate_ok;
	for (int s = 0; s < nscales && ctx->gate_omin_ok; s++)
	{
		int omin = 128;
		for (int o = 0; o < 256 && omin == 128; o++)
			if (ctx->gate[s][o] <= 127)
				omin = o - 128;
		for (int o = 0; o < 256; o++)
			if ((ctx->gate[s][o] <= 127) != (o - 128 >= omin))
				ctx->gate_omin_ok = 0;
		ctx->gate_omin[s] = (int16_t)omin;
	}

	if (cfg->nms_enabled)
	{
		/* ORT's TopK rejects k > the axis: the node is left to it. */
		if (cfg->nms.max_det <= 0 || (size_t)cfg->nms.max_det > rows)
			return -5;
		ctx->out_rows = (size_t)cfg->nms.max_det;
	}
	else
		ctx->out_rows = rows;
	return 0;
}

uint64_t yolov5_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
