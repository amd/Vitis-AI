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
 * Screen and decode of the YOLOX tail: finds the anchors whose best class
 * score passes the NMS threshold and decodes only those. The per-anchor work
 * is in neon.c; this file walks the layouts and shares the tiles out.
 *
 * Work is cut into tiles of at most TILE_ANCHORS anchors of one grid row, all
 * the tiles of every image of the call being one job for the pool. In the row
 * layouts (NHWC, NHW16WC4C, NH2HWC4C) the anchors of a row are a fixed stride
 * apart, so a tile is screened in one call; read from uncached XRT_BO memory it
 * is first copied into a cached buffer, 64 bytes per load. The layouts with
 * the channel group outside the width (NHW16C4WC, NH2C4HWC, NCHWc) read the
 * objectness code alone first and gather an anchor's channels only when the
 * gate says it can pass.
 */

#include "parallel.h"
#include "yolox_tail.h"

#include <string.h>

/* Anchors per tile; a tile never crosses a grid row. */
#define TILE_ANCHORS 128
/* Widest anchor stride staged through the cached tile buffer. */
#define STAGE_MAX_STRIDE 256

/* Bytes from one anchor to the next in a row layout, 0 for any other. */
static inline size_t row_stride(const yolox_plane_t* p)
{
	switch (p->input_fmt)
	{
	case YOLOX_INPUT_NHWC:
		return (size_t)p->channels;
	case YOLOX_INPUT_NHW16WC4C:
	case YOLOX_INPUT_NH2HWC4C:
		return (size_t)p->storage_shape[4] * 4;
	default:
		return 0;
	}
}

/*
 * The anchor's first nch channels back to back, for the layouts that do not
 * keep them so: gathered a group (4 or 8 bytes) per load into scratch, or
 * failing that one indexed read per channel. Never NULL.
 */
static const int8_t* fetch_row(const yolox_plane_t* p, int grid_w, int y, int x, int nch, int8_t* scratch)
{
	const int8_t* const row = yolox_plane_row(p, grid_w, y, x);

	if (row != NULL)
		return row;

	int           cb;
	size_t        stride;
	const int8_t* src;

	switch (p->input_fmt)
	{
	case YOLOX_INPUT_NHW16C4WC:
	{
		const size_t blk = (size_t)y * (size_t)p->storage_shape[2] + (size_t)x / 16;

		cb     = 4;
		stride = 64;
		src    = p->data + blk * (size_t)p->storage_shape[3] * 64 + (size_t)(x % 16) * 4;
		break;
	}
	case YOLOX_INPUT_NH2C4HWC:
	{
		const size_t ws    = (size_t)p->storage_shape[4];
		const size_t plane = ((size_t)y / 2 * (size_t)p->storage_shape[2]) * 2 + (size_t)y % 2;

		cb     = 4;
		stride = 8 * ws;
		src    = p->data + (plane * ws + (size_t)x) * 4;
		break;
	}
	case YOLOX_INPUT_NCHWC:
	{
		const size_t hw = (size_t)p->storage_shape[2] * (size_t)p->storage_shape[3];

		cb     = p->cblock;
		stride = hw * (size_t)cb;
		src    = p->data + ((size_t)y * (size_t)p->storage_shape[3] + (size_t)x) * (size_t)cb;
		break;
	}
	default:
		for (int c = 0; c < nch; c++)
			scratch[c] = yolox_plane_get(p, grid_w, y, x, c);
		return scratch;
	}

	int i = 0;
	if (cb == 4)
		for (; i + 4 <= nch; i += 4, src += stride)
			memcpy(scratch + i, src, 4);
	else
		for (; i + cb <= nch; i += cb, src += stride)
			memcpy(scratch + i, src, (size_t)cb);
	/* The run can end inside a group; what follows there is padding. */
	if (i < nch)
		memcpy(scratch + i, src, (size_t)(nch - i));

	return scratch;
}

/*
 * Layer 3, from yolov8_tail's measurements: reading a blocked layout straight
 * out of uncached memory costs a bus transaction per load (one per objectness
 * byte, then per 4-byte group). Stage the tile instead: copy the contiguous
 * spans its layout stores it in, 16-byte aligned, lines in flight, then regroup
 * into dense codes [n][nch] in cache. Returns NULL for a layout it does not
 * stage. raw and dense hold STAGE_BLOCKED_BYTES each.
 */
#define STAGE_BLOCKED_BYTES (TILE_ANCHORS * YOLOX_MAX_CH)

static const int8_t*
stage_blocked(const yolox_plane_t* p, int gy, int x0, int n, int nch, int8_t* raw, int8_t* dense)
{
	const int64_t* const d = p->storage_shape;

	switch (p->input_fmt)
	{
	case YOLOX_INPUT_NHW16C4WC:
	{
		/* [h][w/16][c4][16][4]: per 16-wide block, the needed groups are one
		 * span of 64-byte lines. Tiles start on a block (TILE_ANCHORS % 16 == 0). */
		const int    c4     = (nch + 3) / 4;
		const int    blocks = (n + 15) / 16;
		const size_t span   = (size_t)c4 * 64;
		for (int k = 0; k < blocks; k++)
			yolox_device_copy(raw + (size_t)k * span,
			                  p->data
			                      + (((size_t)gy * (size_t)d[2] + (size_t)(x0 / 16 + k)) * (size_t)d[3]) * 64,
			                  span);
		for (int i = 0; i < n; i++)
		{
			const int8_t* const blk = raw + (size_t)(i / 16) * span + (size_t)(i % 16) * 4;
			for (int c = 0; c < nch; c += 4)
				memcpy(dense + (size_t)i * (size_t)nch + (size_t)c,
				       blk + (size_t)(c / 4) * 64,
				       (size_t)(nch - c < 4 ? nch - c : 4));
		}
		return dense;
	}
	case YOLOX_INPUT_NH2C4HWC:
	{
		/* [h/2][c4][2][w'][4]: one span of n * 4 bytes per channel group. */
		const int    c4   = (nch + 3) / 4;
		const size_t span = (size_t)n * 4;
		for (int g = 0; g < c4; g++)
			yolox_device_copy(
			    raw + (size_t)g * span,
			    p->data
			        + (((((size_t)gy / 2) * (size_t)d[2] + (size_t)g) * 2 + (size_t)gy % 2) * (size_t)d[4]
			           + (size_t)x0)
			              * 4,
			    span);
		for (int i = 0; i < n; i++)
			for (int c = 0; c < nch; c += 4)
				memcpy(dense + (size_t)i * (size_t)nch + (size_t)c,
				       raw + (size_t)(c / 4) * span + (size_t)i * 4,
				       (size_t)(nch - c < 4 ? nch - c : 4));
		return dense;
	}
	case YOLOX_INPUT_NCHWC:
	{
		/* [c/cb][h][w'][cb]: one span of n * cb bytes per channel block. */
		const int    cb     = p->cblock;
		const int    blocks = (nch + cb - 1) / cb;
		const size_t span   = (size_t)n * (size_t)cb;
		for (int g = 0; g < blocks; g++)
			yolox_device_copy(
			    raw + (size_t)g * span,
			    p->data + (((size_t)g * (size_t)d[2] + (size_t)gy) * (size_t)d[3] + (size_t)x0) * (size_t)cb,
			    span);
		for (int i = 0; i < n; i++)
			for (int c = 0; c < nch; c += cb)
				memcpy(dense + (size_t)i * (size_t)nch + (size_t)c,
				       raw + (size_t)(c / cb) * span + (size_t)i * (size_t)cb,
				       (size_t)(nch - c < cb ? nch - c : cb));
		return dense;
	}
	default:
		return NULL;
	}
}

/*
 * One block of NHW16C4WC ([h][w/16][c4][16][4]): its first ceil(nch / 4)
 * groups are consecutive 64-byte lines; copied with yolox_device_copy and
 * regrouped into dense [16][nch].
 */
static void stage_block(const yolox_plane_t* p, int gy, int blk, int nch, int8_t* raw, int8_t* dense)
{
	const int64_t* const d  = p->storage_shape;
	const int            c4 = (nch + 3) / 4;

	yolox_device_copy(
	    raw, p->data + (((size_t)gy * (size_t)d[2] + (size_t)blk) * (size_t)d[3]) * 64, (size_t)c4 * 64);
	for (int i = 0; i < 16; i++)
		for (int c = 0; c < nch; c += 4)
			memcpy(dense + (size_t)i * (size_t)nch + (size_t)c,
			       raw + (size_t)(c / 4) * 64 + (size_t)i * 4,
			       (size_t)(nch - c < 4 ? nch - c : 4));
}

/* How the tiles of one image map onto its scales. */
typedef struct
{
	size_t tiles_before[YOLOX_MAX_SCALES + 1]; /* [nscales] = tiles per image */
	size_t anchors_before[YOLOX_MAX_SCALES];
	int    tiles_per_row[YOLOX_MAX_SCALES];
} tile_plan_t;

static void plan_tiles(tile_plan_t* plan, const yolox_scale_t* scales, int nscales)
{
	size_t t = 0, a = 0;

	for (int s = 0; s < nscales; s++)
	{
		plan->tiles_per_row[s]  = (scales[s].grid_w + TILE_ANCHORS - 1) / TILE_ANCHORS;
		plan->tiles_before[s]   = t;
		plan->anchors_before[s] = a;
		t += (size_t)scales[s].grid_h * (size_t)plan->tiles_per_row[s];
		a += (size_t)scales[s].grid_h * (size_t)scales[s].grid_w;
	}
	plan->tiles_before[nscales] = t;
}

size_t yolox_tail_num_tiles(const yolox_scale_t* scales, int nscales)
{
	tile_plan_t plan;
	plan_tiles(&plan, scales, nscales);
	return plan.tiles_before[nscales];
}

typedef struct
{
	const yolox_tail_ctx_t* ctx;
	const yolox_scale_t*    scales; /* nimg * nscales */
	int                     nscales;
	tile_plan_t             plan;
	yolox_cand_t* const*    cand;  /* NMS path: candidate slots per image */
	int* const*             count; /* NMS path: candidates per tile */
	float* const*           out;   /* dense path: [anchors][5 + nc] per image */
} work_t;

/* An anchor that passed the screen, decoded into c. `r` is its 5 + nc codes. */
static inline void decode_cand(const yolox_tail_ctx_t* ctx,
                               int                     s,
                               const yolox_scale_t*    sc,
                               const int8_t*           r,
                               int                     gy,
                               int                     gx,
                               float                   best,
                               int32_t                 anchor,
                               yolox_cand_t*           c)
{
	const float* const dq = ctx->dq_lut[s];
	const float* const wh = ctx->wh_lut[s];
	const int          nc = ctx->cfg.nc;

	/* The graph's Add(grid, xy) then Mul(stride, .), and Exp then Mul. */
	c->box[0] = ((float)gx + dq[r[0] + 128]) * sc->stride;
	c->box[1] = ((float)gy + dq[r[1] + 128]) * sc->stride;
	c->box[2] = wh[r[2] + 128];
	c->box[3] = wh[r[3] + 128];

	/* Every class whose product equals the best competes for it in the NMS,
	 * as the graph's Equal(scores, ReduceMax) mask lets it. */
	int       first;
	const int nties = yolox_class_ties(r + 5, nc, ctx->dequant[s], dq[r[4] + 128], best, c->cls_mask, &first);

	c->score  = best;
	c->anchor = anchor;
	c->cls    = (int16_t)first;
	c->scale  = (int8_t)s;
	c->ties   = (int8_t)(nties - 1);
	memcpy(c->codes, r, (size_t)(5 + nc));
}

/* One anchor's output row for the dense contract: the box, then obj and classes. */
static inline void dense_row(const yolox_tail_ctx_t* ctx,
                             int                     s,
                             const yolox_scale_t*    sc,
                             const int8_t*           r,
                             int                     gy,
                             int                     gx,
                             float*                  o)
{
	const float* const dq = ctx->dq_lut[s];
	const float* const wh = ctx->wh_lut[s];

	o[0] = ((float)gx + dq[r[0] + 128]) * sc->stride;
	o[1] = ((float)gy + dq[r[1] + 128]) * sc->stride;
	o[2] = wh[r[2] + 128];
	o[3] = wh[r[3] + 128];
	yolox_dequant_row(r + 4, 1 + ctx->cfg.nc, ctx->dequant[s], o + 4);
}

static void tile_fn(void* arg, size_t idx, int part)
{
	(void)part;
	const work_t* const w   = (const work_t*)arg;
	const size_t        tpi = w->plan.tiles_before[w->nscales];
	const int           b   = (int)(idx / tpi);
	const size_t        t   = idx - (size_t)b * tpi;

	int s = 0;
	while (s + 1 < w->nscales && t >= w->plan.tiles_before[s + 1])
		s++;

	const yolox_tail_ctx_t* const ctx = w->ctx;
	const yolox_scale_t* const    sc  = &w->scales[(size_t)b * (size_t)w->nscales + (size_t)s];
	const yolox_plane_t* const    p   = &sc->in;
	const int                     W   = sc->grid_w;
	const int                     tpr = w->plan.tiles_per_row[s];
	const size_t                  ts  = t - w->plan.tiles_before[s];
	const int                     gy  = (int)(ts / (size_t)tpr);
	const int                     x0  = (int)(ts % (size_t)tpr) * TILE_ANCHORS;
	const int                     n   = W - x0 < TILE_ANCHORS ? W - x0 : TILE_ANCHORS;
	const int                     nch = 5 + ctx->cfg.nc;
	const size_t                  a0  = w->plan.anchors_before[s] + (size_t)gy * (size_t)W + (size_t)x0;
	size_t                        rs  = row_stride(p);

	if (ctx->cfg.nms_enabled && p->input_fmt == YOLOX_INPUT_NHW16C4WC && x0 % 16 == 0 && nch <= YOLOX_MAX_CH)
	{
		/*
		 * Layer 3 sparse staging: in NHW16C4WC the objectness codes of 16
		 * positions are one 64-byte line (group 1, lane 0 of each 4-byte
		 * group), so the screen reads that line per block and the block's
		 * other lines only when the integer gate opens for one of its
		 * positions. Same codes, same screen, same candidates.
		 */
		const int64_t* const d        = p->storage_shape;
		const int8_t* const  row_base = p->data + (size_t)gy * (size_t)d[2] * (size_t)d[3] * 64;
		yolox_cand_t* const  out      = w->cand[b] + a0;
		int8_t               objl[64];
		int8_t               raw[YOLOX_MAX_CH / 4 * 64 + 64];
		int8_t               dense[16 * YOLOX_MAX_CH];
		int16_t              hit[16];
		float                best[16];
		int                  k = 0;

		for (int i0 = 0; i0 < n; i0 += 16)
		{
			const int blk  = (x0 + i0) / 16;
			const int m    = n - i0 < 16 ? n - i0 : 16;
			int       open = 0;

			yolox_device_copy(objl, row_base + ((size_t)blk * (size_t)d[3] + 1) * 64, 64);
			for (int i = 0; i < m && !open; i++)
				open = yolox_gate_open(ctx, s, objl[i * 4]);
			if (!open)
				continue;

			stage_block(p, gy, blk, nch, raw, dense);
			const int nhit = yolox_screen_rows(ctx, s, dense, (size_t)nch, m, hit, best);
			for (int j = 0; j < nhit; j++)
			{
				const int i = i0 + hit[j];
				decode_cand(ctx,
				            s,
				            sc,
				            dense + (size_t)hit[j] * (size_t)nch,
				            gy,
				            x0 + i,
				            best[j],
				            (int32_t)(a0 + (size_t)i),
				            &out[k++]);
			}
		}
		w->count[b][t] = k;
		return;
	}

	/* Row layout: the tile is one span; staged first when it sits in
	 * uncached memory. */
	static _Thread_local int8_t stage[TILE_ANCHORS * STAGE_MAX_STRIDE];
	const int8_t*               rows = rs != 0 ? yolox_plane_row(p, W, gy, x0) : NULL;

	if (rows != NULL && p->is_xrt_bo && rs <= STAGE_MAX_STRIDE)
	{
		yolox_device_copy(stage, rows, (size_t)n * rs);
		rows = stage;
	}
	else if (rows == NULL && p->is_xrt_bo && nch <= YOLOX_MAX_CH)
	{
		/* Blocked layout in uncached memory: staged and regrouped, then
		 * screened as a row layout of stride nch. */
		static _Thread_local int8_t raw[STAGE_BLOCKED_BYTES];
		static _Thread_local int8_t dense[STAGE_BLOCKED_BYTES];

		rows = stage_blocked(p, gy, x0, n, nch, raw, dense);
		if (rows != NULL)
			rs = (size_t)nch;
	}

	if (!ctx->cfg.nms_enabled)
	{
		/* Dense contract: every anchor decoded, in anchor order. */
		float* const o = w->out[b] + a0 * (size_t)nch;
		int8_t       scratch[YOLOX_MAX_CH];

		for (int i = 0; i < n; i++)
		{
			const int8_t* const r =
			    rows != NULL ? rows + (size_t)i * rs : fetch_row(p, W, gy, x0 + i, nch, scratch);
			dense_row(ctx, s, sc, r, gy, x0 + i, o + (size_t)i * (size_t)nch);
		}
		return;
	}

	yolox_cand_t* const out = w->cand[b] + a0;
	int16_t             hit[TILE_ANCHORS];
	float               best[TILE_ANCHORS];
	int                 k = 0;

	if (rows != NULL)
	{
		/* Row layout: screened in one call. */
		const int nhit = yolox_screen_rows(ctx, s, rows, rs, n, hit, best);

		for (int j = 0; j < nhit; j++)
		{
			const int i = hit[j];
			decode_cand(
			    ctx, s, sc, rows + (size_t)i * rs, gy, x0 + i, best[j], (int32_t)(a0 + (size_t)i), &out[k++]);
		}
	}
	else
	{
		/* Blocked layout: the objectness code alone first, the gather only
		 * for the anchors the gate lets through. */
		int8_t scratch[YOLOX_MAX_CH];

		for (int i = 0; i < n; i++)
		{
			const int gx = x0 + i;

			if (!yolox_gate_open(ctx, s, yolox_plane_get(p, W, gy, gx, 4)))
				continue;

			const int8_t* const r = fetch_row(p, W, gy, gx, nch, scratch);
			int16_t             h;
			float               bs;

			if (yolox_screen_rows(ctx, s, r, 0, 1, &h, &bs) == 1)
				decode_cand(ctx, s, sc, r, gy, gx, bs, (int32_t)(a0 + (size_t)i), &out[k++]);
		}
	}

	w->count[b][t] = k;
}

int yolox_tail_candidates(const yolox_tail_ctx_t* ctx,
                          const yolox_scale_t*    scales,
                          int                     nscales,
                          int                     nimg,
                          yolox_cand_t* const*    cand,
                          int* const*             count,
                          size_t*                 ncand)
{
	if (nimg <= 0 || nimg > YOLOX_MAX_BATCH || nscales <= 0 || nscales > YOLOX_MAX_SCALES)
		return -1;

	work_t w;
	w.ctx     = ctx;
	w.scales  = scales;
	w.nscales = nscales;
	w.cand    = cand;
	w.count   = count;
	w.out     = NULL;
	plan_tiles(&w.plan, scales, nscales);

	const size_t tpi = w.plan.tiles_before[nscales];
	yolox_parallel_for((size_t)nimg * tpi, tile_fn, &w);

	/* Each tile wrote its candidates from its first anchor's slot; pack them
	 * to the front, in anchor order. Destinations never pass their sources. */
	for (int b = 0; b < nimg; b++)
	{
		size_t n = 0;

		for (int s = 0; s < nscales; s++)
		{
			const yolox_scale_t* const sc  = &scales[(size_t)b * (size_t)nscales + (size_t)s];
			const int                  tpr = w.plan.tiles_per_row[s];

			for (int gy = 0; gy < sc->grid_h; gy++)
				for (int tx = 0; tx < tpr; tx++)
				{
					const size_t t  = w.plan.tiles_before[s] + (size_t)gy * (size_t)tpr + (size_t)tx;
					const size_t a0 = w.plan.anchors_before[s] + (size_t)gy * (size_t)sc->grid_w
					                  + (size_t)tx * TILE_ANCHORS;
					const int cnt = count[b][t];

					if (cnt > 0 && a0 != n)
						memmove(&cand[b][n], &cand[b][a0], (size_t)cnt * sizeof(cand[b][0]));
					n += (size_t)cnt;
				}
		}
		ncand[b] = n;
	}

	return 0;
}

int yolox_tail_dense(const yolox_tail_ctx_t* ctx,
                     const yolox_scale_t*    scales,
                     int                     nscales,
                     int                     nimg,
                     float* const*           out)
{
	if (ctx->cfg.nms_enabled || nimg <= 0 || nimg > YOLOX_MAX_BATCH || nscales <= 0
	    || nscales > YOLOX_MAX_SCALES)
		return -1;

	work_t w;
	w.ctx     = ctx;
	w.scales  = scales;
	w.nscales = nscales;
	w.cand    = NULL;
	w.count   = NULL;
	w.out     = out;
	plan_tiles(&w.plan, scales, nscales);

	yolox_parallel_for((size_t)nimg * w.plan.tiles_before[nscales], tile_fn, &w);
	return 0;
}

void yolox_tail_decode_anchor(const yolox_tail_ctx_t* ctx,
                              const yolox_scale_t*    scales,
                              int                     nscales,
                              size_t                  anchor,
                              float*                  out,
                              yolox_block_cache_t*    cache)
{
	size_t base = 0;
	int    s    = 0;

	while (s + 1 < nscales && anchor >= base + (size_t)scales[s].grid_h * (size_t)scales[s].grid_w)
	{
		base += (size_t)scales[s].grid_h * (size_t)scales[s].grid_w;
		s++;
	}

	const yolox_scale_t* const sc  = &scales[s];
	const yolox_plane_t* const p   = &sc->in;
	const int                  W   = sc->grid_w;
	const int                  gy  = (int)((anchor - base) / (size_t)W);
	const int                  gx  = (int)((anchor - base) % (size_t)W);
	const int                  nch = 5 + ctx->cfg.nc;
	int8_t                     buf[YOLOX_MAX_CH];
	const int8_t*              r = yolox_plane_row(p, W, gy, gx);

	if (cache != NULL && p->input_fmt == YOLOX_INPUT_NHW16C4WC && nch <= YOLOX_MAX_CH)
	{
		/* Consecutive anchors share a block: staged once for up to 16 rows. */
		if (cache->scale != s || cache->data != p->data || cache->gy != gy || cache->blk != gx / 16)
		{
			stage_block(p, gy, gx / 16, nch, cache->raw, cache->dense);
			cache->data  = p->data;
			cache->scale = s;
			cache->gy    = gy;
			cache->blk   = gx / 16;
		}
		r = cache->dense + (size_t)(gx % 16) * (size_t)nch;
	}
	else if (r != NULL && p->is_xrt_bo)
	{
		yolox_device_copy(buf, r, (size_t)nch);
		r = buf;
	}
	else if (r == NULL)
		r = fetch_row(p, W, gy, gx, nch, buf);
	dense_row(ctx, s, sc, r, gy, gx, out);
}
