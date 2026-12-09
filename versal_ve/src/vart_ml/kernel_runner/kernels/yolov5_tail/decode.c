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
 * The YOLOv5 decode: staging the NPU maps into cache one grid row at a time, and
 * the per-anchor decode of yolov5_tail.h. No intrinsics here (neon.c).
 *
 * A grid row is copied out of the input with yolov5_device_copy() (the input may
 * be uncached device memory), as the contiguous spans its layout stores it in,
 * then regrouped in cache into dense codes [grid_w][na * (5 + nc)].
 */

#pragma GCC optimize("fp-contract=off")

#include "yolov5_tail.h"

#include <stdlib.h>
#include <string.h>

static int cneed_of(const yolov5_scale_t* sc, int nch) { return sc->na * nch; }

int yolov5_row_alloc(yolov5_row_t* row, const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* scales)
{
	size_t raw = 0, dense = 0, boxes = 0;

	memset(row, 0, sizeof(*row));
	row->scale = -1;
	for (int s = 0; s < ctx->nscales; s++)
	{
		const size_t dn = (size_t)scales[s].grid_w * (size_t)cneed_of(&scales[s], ctx->nch);

		if (scales[s].in.row_bytes > raw)
			raw = scales[s].in.row_bytes;
		if (dn > dense)
			dense = dn;
		if ((size_t)scales[s].grid_w * (size_t)scales[s].na > boxes)
			boxes = (size_t)scales[s].grid_w * (size_t)scales[s].na;
	}
	row->raw       = malloc(raw + 64);
	row->dense     = malloc(dense + 64);
	row->hit       = malloc(boxes * sizeof(*row->hit));
	row->obj       = malloc(boxes);
	row->box       = malloc((size_t)16 * (size_t)ctx->nch);
	row->box_raw   = malloc(((size_t)ctx->nch / 4 + 2) * 64);
	row->box_scale = -1;
	if (row->raw == NULL || row->dense == NULL || row->hit == NULL || row->obj == NULL || row->box == NULL
	    || row->box_raw == NULL)
	{
		yolov5_row_free(row);
		return -1;
	}
	return 0;
}

void yolov5_row_free(yolov5_row_t* row)
{
	free(row->raw);
	free(row->dense);
	free(row->hit);
	free(row->obj);
	free(row->box);
	free(row->box_raw);
	row->obj     = NULL;
	row->box     = NULL;
	row->box_raw = NULL;
	row->hit     = NULL;
	row->raw     = NULL;
	row->dense   = NULL;
	row->scale   = -1;
}

static const int8_t* stage(const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* sc, int y, yolov5_row_t* row)
{
	const yolov5_plane_t* const p     = &sc->in;
	const int64_t* const        d     = p->storage_shape;
	const int                   W     = sc->grid_w;
	const int                   cneed = cneed_of(sc, ctx->nch);
	int8_t* const               raw   = row->raw;
	int8_t* const               dense = row->dense;

	switch (p->input_fmt)
	{
	case YOLOV5_INPUT_NHWC:
	{
		/* [h][w][channels]: the row is one span; positions are `channels` apart. */
		const size_t span = (size_t)W * (size_t)p->channels;
		yolov5_device_copy(raw, p->data + (size_t)y * span, span);
		if (p->channels == cneed)
			return raw;
		for (int x = 0; x < W; x++)
			memcpy(dense + (size_t)x * (size_t)cneed, raw + (size_t)x * (size_t)p->channels, (size_t)cneed);
		return dense;
	}

	case YOLOV5_INPUT_NHW16WC4C:
	{
		/* [h][w/16][16][c4][4]: one span; positions are c4 * 4 apart. */
		const size_t pos  = (size_t)d[4] * 4;
		const size_t span = (size_t)d[2] * 16 * pos;
		yolov5_device_copy(raw, p->data + (size_t)y * span, span);
		for (int x = 0; x < W; x++)
			memcpy(dense + (size_t)x * (size_t)cneed, raw + (size_t)x * pos, (size_t)cneed);
		return dense;
	}

	case YOLOV5_INPUT_NH2HWC4C:
	{
		/* [h/2][2][w'][c4][4] = [h][w'][c4][4]: one span; positions c4 * 4 apart. */
		const size_t pos  = (size_t)d[4] * 4;
		const size_t span = (size_t)d[3] * pos;
		yolov5_device_copy(raw, p->data + (size_t)y * span, span);
		for (int x = 0; x < W; x++)
			memcpy(dense + (size_t)x * (size_t)cneed, raw + (size_t)x * pos, (size_t)cneed);
		return dense;
	}

	case YOLOV5_INPUT_NHW16C4WC:
	{
		/* [h][w/16][c4][16][4]: one span; 4-channel groups 64 bytes apart. */
		const size_t span = (size_t)d[2] * (size_t)d[3] * 64;
		yolov5_device_copy(raw, p->data + (size_t)y * span, span);
		for (int x = 0; x < W; x++)
		{
			const int8_t* const blk = raw + (size_t)(x / 16) * (size_t)d[3] * 64 + (size_t)(x % 16) * 4;
			int8_t* const       out = dense + (size_t)x * (size_t)cneed;
			int                 c   = 0;
			for (; c + 4 <= cneed; c += 4)
				memcpy(out + c, blk + (size_t)(c / 4) * 64, 4);
			if (c < cneed)
				memcpy(out + c, blk + (size_t)(c / 4) * 64, (size_t)(cneed - c));
		}
		return dense;
	}

	case YOLOV5_INPUT_NH2C4HWC:
	{
		/* [h/2][c4][2][w'][4]: one span of w' * 4 bytes per channel group. */
		const int    c4   = (cneed + 3) / 4;
		const size_t span = (size_t)d[4] * 4;
		for (int g = 0; g < c4; g++)
			yolov5_device_copy(
			    raw + (size_t)g * span,
			    p->data + ((((size_t)y / 2) * (size_t)d[2] + (size_t)g) * 2 + (size_t)y % 2) * span,
			    span);
		for (int x = 0; x < W; x++)
		{
			int8_t* const out = dense + (size_t)x * (size_t)cneed;
			int           c   = 0;
			for (; c + 4 <= cneed; c += 4)
				memcpy(out + c, raw + (size_t)(c / 4) * span + (size_t)x * 4, 4);
			if (c < cneed)
				memcpy(out + c, raw + (size_t)(c / 4) * span + (size_t)x * 4, (size_t)(cneed - c));
		}
		return dense;
	}

	case YOLOV5_INPUT_NCHWC:
	{
		/* [c/cb][h][w'][cb]: one span of w' * cb bytes per channel block. */
		const int    cb     = p->cblock;
		const int    blocks = (cneed + cb - 1) / cb;
		const size_t span   = (size_t)d[3] * (size_t)cb;
		for (int g = 0; g < blocks; g++)
			yolov5_device_copy(
			    raw + (size_t)g * span, p->data + ((size_t)g * (size_t)d[2] + (size_t)y) * span, span);
		for (int x = 0; x < W; x++)
		{
			int8_t* const out = dense + (size_t)x * (size_t)cneed;
			for (int c = 0; c < cneed; c += cb)
			{
				const int n = cneed - c < cb ? cneed - c : cb;
				memcpy(out + c, raw + (size_t)(c / cb) * span + (size_t)x * (size_t)cb, (size_t)n);
			}
		}
		return dense;
	}
	}

	/* Not reached: set_storage_layout() only binds the formats above. Read
	 * element by element, which is exact for any of them. */
	for (int x = 0; x < W; x++)
		for (int c = 0; c < cneed; c++)
			dense[(size_t)x * (size_t)cneed + (size_t)c] = yolov5_plane_get(p, W, y, x, c);
	return dense;
}

const int8_t*
yolov5_stage_row(const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* sc, int s, int y, yolov5_row_t* row)
{
	row->codes = stage(ctx, sc, y, row);
	row->image = sc->in.data;
	row->scale = s;
	row->y     = y;
	return row->codes;
}

int yolov5_sparse_layout(const yolov5_plane_t* p) { return p->input_fmt == YOLOV5_INPUT_NHW16C4WC; }

void yolov5_stage_obj(const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* sc, int y, yolov5_row_t* row)
{
	const yolov5_plane_t* const p    = &sc->in;
	const int64_t* const        d    = p->storage_shape;
	const int                   W    = sc->grid_w;
	const size_t                line = 64;
	const int8_t* const         base = p->data + (size_t)y * (size_t)d[2] * (size_t)d[3] * line;
	int8_t                      buf[64];

	for (int blk = 0; blk < (int)d[2]; blk++)
		for (int a = 0; a < sc->na; a++)
		{
			const int c = a * ctx->nch + 4;

			yolov5_device_copy(buf, base + ((size_t)blk * (size_t)d[3] + (size_t)(c / 4)) * line, line);
			for (int i = 0; i < 16 && blk * 16 + i < W; i++)
				row->obj[(size_t)a * (size_t)W + (size_t)(blk * 16 + i)] = buf[i * 4 + c % 4];
		}
}

const int8_t* yolov5_stage_box(const yolov5_tail_ctx_t* ctx,
                               const yolov5_scale_t*    sc,
                               int                      s,
                               int                      y,
                               int                      a,
                               int                      blk,
                               yolov5_row_t*            row)
{
	const yolov5_plane_t* const p = &sc->in;

	if (row->box_scale == s && row->box_image == p->data && row->box_y == y && row->box_a == a
	    && row->box_blk == blk)
		return row->box;

	const int64_t* const d   = p->storage_shape;
	const int            nch = ctx->nch;
	const int            c0  = a * nch;
	const int            g0  = c0 / 4;
	const int            g1  = (c0 + nch - 1) / 4;

	/* The box's groups are consecutive lines of the block. */
	yolov5_device_copy(row->box_raw,
	                   p->data + (((size_t)y * (size_t)d[2] + (size_t)blk) * (size_t)d[3] + (size_t)g0) * 64,
	                   (size_t)(g1 - g0 + 1) * 64);
	for (int i = 0; i < 16; i++)
		for (int c = 0; c < nch; c++)
		{
			const int cc                                  = c0 + c;
			row->box[(size_t)i * (size_t)nch + (size_t)c] = row->box_raw[(cc / 4 - g0) * 64 + i * 4 + cc % 4];
		}

	row->box_image = p->data;
	row->box_scale = s;
	row->box_y     = y;
	row->box_a     = a;
	row->box_blk   = blk;
	return row->box;
}

void yolov5_anchor_pos(const yolov5_tail_ctx_t* ctx,
                       const yolov5_scale_t*    scales,
                       size_t                   r,
                       int*                     s,
                       int*                     a,
                       int*                     y,
                       int*                     x)
{
	int k = 0;
	while (k + 1 < ctx->nscales && r >= ctx->base[k + 1])
		k++;

	const size_t W     = (size_t)scales[k].grid_w;
	const size_t cells = (size_t)scales[k].grid_h * W;
	const size_t rem   = r - ctx->base[k];

	*s = k;
	*a = (int)(rem / cells);
	*y = (int)(rem % cells / W);
	*x = (int)(rem % cells % W);
}

void
yolov5_decode_anchor(const yolov5_tail_ctx_t* ctx, int s, int a, int gx, int gy, const int8_t* q, float* out)
{
	const float stride = ctx->stride[s];

	/* Add(grid - 0.5, Mul(2, sigmoid)), then Mul(stride, .): the grid constant
	 * holds cell - 0.5, exact in FP32. */
	out[0] = stride * (((float)gx - 0.5f) + ctx->xy2[s][(int)q[0] + 128]);
	out[1] = stride * (((float)gy - 0.5f) + ctx->xy2[s][(int)q[1] + 128]);
	out[2] = ctx->wh[s][a][0][(int)q[2] + 128];
	out[3] = ctx->wh[s][a][1][(int)q[3] + 128];
	/* objectness and classes, the sigmoid as is */
	yolov5_lut_row(q + 4, ctx->nch - 4, ctx->sig[s], out + 4);
}

int yolov5_work_alloc(yolov5_work_t* work, const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* scales)
{
	memset(work, 0, sizeof(*work));
	for (int p = 0; p < YOLOV5_PARALLEL_MAX_PARTS; p++)
	{
		if (yolov5_row_alloc(&work->row[p], ctx, scales) != 0)
			goto fail;
	}
	return 0;
fail:
	yolov5_work_free(work);
	return -1;
}

void yolov5_work_free(yolov5_work_t* work)
{
	for (int p = 0; p < YOLOV5_PARALLEL_MAX_PARTS; p++)
	{
		yolov5_boxes_t* const b = &work->sel[p];
		yolov5_row_free(&work->row[p]);
		free(b->x_min);
		free(b->x_max);
		free(b->y_min);
		free(b->y_max);
		free(b->area);
		memset(b, 0, sizeof(*b));
	}
}

size_t yolov5_row_items(const yolov5_tail_ctx_t* ctx, const yolov5_scale_t* scales, int nimg)
{
	size_t rows = 0;
	for (int s = 0; s < ctx->nscales; s++)
		rows += (size_t)scales[s].grid_h;
	return rows * (size_t)nimg;
}

void yolov5_row_item(const yolov5_tail_ctx_t* ctx,
                     const yolov5_scale_t*    scales,
                     size_t                   item,
                     int*                     b,
                     int*                     s,
                     int*                     y)
{
	size_t rows = 0;
	for (int k = 0; k < ctx->nscales; k++)
		rows += (size_t)scales[k].grid_h;

	size_t rem = item % rows;
	int    k   = 0;
	while (rem >= (size_t)scales[k].grid_h)
		rem -= (size_t)scales[k++].grid_h;

	*b = (int)(item / rows);
	*s = k;
	*y = (int)rem;
}

typedef struct
{
	const yolov5_tail_ctx_t* ctx;
	const yolov5_scale_t*    scales;
	yolov5_work_t*           work;
	float* const*            out;
} dense_job_t;

/* One grid row of one image: every anchor box of its cells, rows it alone writes. */
static void dense_row(void* arg, size_t item, int part)
{
	const dense_job_t* const       j   = arg;
	const yolov5_tail_ctx_t* const ctx = j->ctx;
	const int                      nch = ctx->nch;
	int                            b, s, y;

	yolov5_row_item(ctx, j->scales, item, &b, &s, &y);

	const yolov5_scale_t* const sc    = &j->scales[(size_t)b * (size_t)ctx->nscales + (size_t)s];
	const int                   W     = sc->grid_w;
	const size_t                cells = (size_t)sc->grid_h * (size_t)W;
	const int                   cneed = cneed_of(sc, nch);
	const int8_t* const         codes = yolov5_stage_row(ctx, sc, s, y, &j->work->row[part]);
	float* const                out   = j->out[b];

	for (int x = 0; x < W; x++)
		for (int a = 0; a < sc->na; a++)
		{
			const size_t r = ctx->base[s] + (size_t)a * cells + (size_t)y * (size_t)W + (size_t)x;
			yolov5_decode_anchor(ctx,
			                     s,
			                     a,
			                     x,
			                     y,
			                     codes + (size_t)x * (size_t)cneed + (size_t)a * (size_t)nch,
			                     out + r * (size_t)nch);
		}
}

int yolov5_tail_dense(const yolov5_tail_ctx_t* ctx,
                      const yolov5_scale_t*    scales,
                      int                      nimg,
                      yolov5_work_t*           work,
                      float* const*            out)
{
	dense_job_t job = { ctx, scales, work, out };

	if (nimg <= 0)
		return -1;
	yolov5_parallel_for(yolov5_row_items(ctx, scales, nimg), dense_row, &job);
	return 0;
}
