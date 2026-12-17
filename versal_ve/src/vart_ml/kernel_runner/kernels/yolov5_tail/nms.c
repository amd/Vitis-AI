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
 * The YOLOv5 tail followed by its NMS (contract yolov5_tail_nms), one image at a
 * time, as the graph computes it (see yolov5_tail.h):
 *
 *   1. every anchor: S_k = obj * cls_k, M = max_k S_k. The NMS scores of class
 *      k are Cast(S_k == M) * S_k, i.e. M where S_k ties with M and +0
 *      elsewhere; with a threshold >= 0, the anchor is a candidate of class k
 *      exactly when M > threshold and S_k == M (agnostic: one class, M).
 *   2. ORT's NonMaxSuppression, class after class: candidates best score first,
 *      lower anchor first among equals; a candidate is selected unless
 *      SuppressByIOU() with a box already selected in that class.
 *   3. keep[r] = 1 for every anchor selected in any class. TopK(max_det) of
 *      keep * M: the kept anchors, best first, lower anchor first among equals,
 *      then (value +0) the lowest anchors not kept.
 *   4. output row = keep * decode(anchor): Mul(keep, rows) of the graph.
 *
 * No intrinsics here (neon.c).
 */

#pragma GCC optimize("fp-contract=off")

#include "yolov5_tail.h"

#include <stdlib.h>
#include <string.h>

typedef struct
{
	float   score;
	int32_t anchor;
} entry_t;

/* One image's scratch. Arrays indexed by anchor are written only by the row
 * item owning that anchor (phase A); the per-class ranges only by that class's
 * item (phase B). */
struct yolov5_nms_scratch
{
	size_t cap; /* anchors */
	int    nch;
	int    words;

	uint8_t*      flag;  /* [cap] the anchor is a candidate */
	float*        score; /* [cap] its best class score M */
	yolov5_box_t* box;   /* [cap] the candidate's box as SuppressByIOU reads it */
	int8_t*       codes; /* [cap][nch] */
	uint64_t*     ties;  /* [cap][words] classes scoring M */
	uint8_t*      kept;  /* [cap] selected by the NMS in some class */
	uint32_t*     seg;   /* [segs] candidates per segment, by the row items */

	int32_t* cand; /* the candidate anchors, increasing */
	size_t   ncand;
	size_t*  class_start; /* [groups + 1] */
	entry_t* entry;       /* every (class, candidate), by class */
	size_t   entry_cap;
	entry_t* top; /* [cap] the kept anchors, ranked */
	float*   tmp; /* [nch] */
};

void yolov5_nms_scratch_free(yolov5_nms_scratch_t* sc)
{
	if (sc == NULL)
		return;
	free(sc->flag);
	free(sc->score);
	free(sc->box);
	free(sc->codes);
	free(sc->ties);
	free(sc->kept);
	free(sc->seg);
	free(sc->cand);
	free(sc->class_start);
	free(sc->entry);
	free(sc->top);
	free(sc->tmp);
	free(sc);
}

yolov5_nms_scratch_t* yolov5_nms_scratch_new(const yolov5_tail_ctx_t* ctx)
{
	yolov5_nms_scratch_t* const sc = calloc(1, sizeof(*sc));
	if (sc == NULL)
		return NULL;

	const size_t cap = ctx->anchors;

	sc->cap         = cap;
	sc->nch         = ctx->nch;
	sc->words       = ctx->mask_words;
	sc->flag        = malloc(cap);
	sc->score       = malloc(cap * sizeof(*sc->score));
	sc->box         = malloc(cap * sizeof(*sc->box));
	sc->codes       = malloc(cap * (size_t)ctx->nch);
	sc->ties        = malloc(cap * (size_t)sc->words * sizeof(*sc->ties));
	sc->kept        = malloc(cap);
	sc->seg         = malloc(ctx->segs * sizeof(*sc->seg));
	sc->cand        = malloc(cap * sizeof(*sc->cand));
	sc->class_start = malloc(((size_t)ctx->cfg.nc + 1) * sizeof(*sc->class_start));
	sc->entry_cap   = cap;
	sc->entry       = malloc(cap * sizeof(*sc->entry));
	sc->top         = malloc(cap * sizeof(*sc->top));
	sc->tmp         = malloc((size_t)ctx->nch * sizeof(*sc->tmp));

	if (sc->flag == NULL || sc->score == NULL || sc->box == NULL || sc->codes == NULL || sc->ties == NULL
	    || sc->kept == NULL || sc->seg == NULL || sc->cand == NULL || sc->class_start == NULL
	    || sc->entry == NULL || sc->top == NULL || sc->tmp == NULL)
	{
		yolov5_nms_scratch_free(sc);
		return NULL;
	}
	return sc;
}

/* ORT's MaxMin (nms_helpers.h). */
static inline void max_min(float lhs, float rhs, float* min, float* max)
{
	if (lhs >= rhs)
	{
		*min = rhs;
		*max = lhs;
	}
	else
	{
		*min = lhs;
		*max = rhs;
	}
}

/* Best score first, the lower anchor first among equal scores (ORT's NMS
 * priority queue and TopK). A total order: anchors differ within a class. */
static int by_score(const void* l, const void* r)
{
	const entry_t* const a = l;
	const entry_t* const b = r;

	if (a->score > b->score)
		return -1;
	if (a->score < b->score)
		return 1;
	return (a->anchor > b->anchor) - (a->anchor < b->anchor);
}

static int grow_entries(yolov5_nms_scratch_t* sc, size_t need)
{
	if (need <= sc->entry_cap)
		return 0;
	entry_t* const e = realloc(sc->entry, need * sizeof(*e));
	if (e == NULL)
		return -1;
	sc->entry     = e;
	sc->entry_cap = need;
	return 0;
}

typedef struct
{
	const yolov5_tail_ctx_t*     ctx;
	const yolov5_scale_t*        scales;
	int                          nimg;
	yolov5_nms_scratch_t* const* scratch;
	yolov5_work_t*               work;
	float* const*                out;
	int                          failed; /* set (atomically) by an item that could not run */
} nms_job_t;

/* Phase A, one grid row of one image: every anchor's best score; the
 * candidates' boxes, class ties and codes, in slots of their own anchors. */
/* One anchor box the screen let through: its exact score, and if it passes,
 * everything the later phases need, in the slots of its own anchor r. */
static inline int take_box(const yolov5_tail_ctx_t* ctx,
                           yolov5_nms_scratch_t*    sc,
                           int                      s,
                           int                      a,
                           int                      x,
                           int                      y,
                           size_t                   r,
                           const int8_t*            q,
                           float*                   S)
{
	const int          nch  = ctx->nch;
	const int          nc   = ctx->cfg.nc;
	const float* const sig  = ctx->sig[s];
	const float        obj  = sig[(int)q[4] + 128];
	const float        best = yolov5_class_scores(q + 5, nc, sig, obj, S);

	if (!(best > ctx->cfg.nms.score_threshold))
		return 0;
	sc->flag[r] = 1;

	uint64_t* const mask = sc->ties + r * (size_t)sc->words;
	if (ctx->cfg.nms.agnostic)
		mask[0] = 1;
	else
		yolov5_class_ties(S, nc, best, mask);

	sc->score[r] = best;
	memcpy(sc->codes + r * (size_t)nch, q, (size_t)nch);

	/* The box as the graph decodes it, then its corners:
	 * half = Mul(0.5, wh), low = Sub(xy, half), high = Add(half, xy),
	 * Concat [x1, y1, x2, y2], then as SuppressByIOU reads them
	 * ([y1, x1, y2, x2] for center_point_box 0): MaxMin, area. */
	const float         cx = ctx->stride[s] * (((float)x - 0.5f) + ctx->xy2[s][(int)q[0] + 128]);
	const float         cy = ctx->stride[s] * (((float)y - 0.5f) + ctx->xy2[s][(int)q[1] + 128]);
	const float         hw = 0.5f * ctx->wh[s][a][0][(int)q[2] + 128];
	const float         hh = 0.5f * ctx->wh[s][a][1][(int)q[3] + 128];
	const float         c0 = cx - hw, c1 = cy - hh, c2 = hw + cx, c3 = hh + cy;
	yolov5_box_t* const bx = sc->box + r;
	max_min(c1, c3, &bx->x_min, &bx->x_max);
	max_min(c0, c2, &bx->y_min, &bx->y_max);
	bx->area = (bx->x_max - bx->x_min) * (bx->y_max - bx->y_min);
	return 1;
}

static void candidates_row(void* arg, size_t item, int part)
{
	const nms_job_t* const         j   = arg;
	const yolov5_tail_ctx_t* const ctx = j->ctx;
	const int                      nch = ctx->nch;
	const int                      nc  = ctx->cfg.nc;
	float                          S[YOLOV5_MAX_NC];
	int                            b, s, y;

	yolov5_row_item(ctx, j->scales, item, &b, &s, &y);

	const yolov5_scale_t* const sc_s               = &j->scales[(size_t)b * (size_t)ctx->nscales + (size_t)s];
	yolov5_nms_scratch_t* const sc                 = j->scratch[b];
	yolov5_row_t* const         row                = &j->work->row[part];
	const int                   W                  = sc_s->grid_w;
	const size_t                cells              = (size_t)sc_s->grid_h * (size_t)W;
	const int                   na                 = sc_s->na;
	int32_t* const              hit                = row->hit;
	uint32_t                    cnt[YOLOV5_MAX_NA] = { 0 };

	for (int a = 0; a < na; a++)
		memset(sc->flag + ctx->base[s] + (size_t)a * cells + (size_t)y * (size_t)W, 0, (size_t)W);

	if (ctx->gate_ok && yolov5_sparse_layout(&sc_s->in))
	{
		/* Layer 3 sparse staging + layer 2 gate: the objectness lines first;
		 * a box's other channels only for the blocks the gate opens. */
		const int16_t* const gate = ctx->gate[s];
		const int64_t* const d    = sc_s->in.storage_shape;
		const int8_t* const  rowp = sc_s->in.data + (size_t)y * (size_t)d[2] * (size_t)d[3] * 64;
		const int            fast = ctx->gate_omin_ok && (((uintptr_t)rowp) & 15u) == 0;

		if (!fast)
			yolov5_stage_obj(ctx, sc_s, y, row);
		for (int a = 0; a < na; a++)
			for (int blk = 0; blk * 16 < W; blk++)
			{
				const int n    = W - blk * 16 < 16 ? W - blk * 16 : 16;
				int       open = 0;

				if (fast)
				{
					/* One objectness line: 16 codes and their max in a few
					 * instructions; the gate is o >= omin. Positions past W
					 * in the last block can only open it needlessly. */
					const int c = a * nch + 4;
					int8_t    o16[16];
					open = yolov5_line_lane_max(
					           rowp + ((size_t)blk * (size_t)d[3] + (size_t)(c / 4)) * 64, c % 4, o16)
					       >= ctx->gate_omin[s];
				}
				else
				{
					const int8_t* const o = row->obj + (size_t)a * (size_t)W + (size_t)blk * 16;
					for (int i = 0; i < n && !open; i++)
						open = gate[(int)o[i] + 128] <= 127;
				}
				if (!open)
					continue;

				const int8_t* const q    = yolov5_stage_box(ctx, sc_s, s, y, a, blk, row);
				const int           nhit = yolov5_screen(q, n, nch, nc, gate, hit);

				for (int h = 0; h < nhit; h++)
				{
					const int x = blk * 16 + hit[h];
					cnt[a] += (uint32_t)take_box(ctx,
					                             sc,
					                             s,
					                             a,
					                             x,
					                             y,
					                             ctx->base[s] + (size_t)a * cells + (size_t)y * (size_t)W
					                                 + (size_t)x,
					                             q + (size_t)hit[h] * (size_t)nch,
					                             S);
				}
			}
		goto counted;
	}

	/* Whole rows staged; layer 2 P1/P2: the integer screen decides most
	 * boxes from their codes (exact, see gate in yolov5_tail.h). Without it,
	 * every box is computed. */
	const int8_t* const codes = yolov5_stage_row(ctx, sc_s, s, y, row);
	const int           nbox  = W * na;
	int                 nhit  = nbox;

	if (ctx->gate_ok)
		nhit = yolov5_screen(codes, nbox, nch, nc, ctx->gate[s], hit);
	else
		for (int i = 0; i < nbox; i++)
			hit[i] = i;

	for (int h = 0; h < nhit; h++)
	{
		const int x = hit[h] / na;
		const int a = hit[h] % na;
		cnt[a] += (uint32_t)take_box(ctx,
		                             sc,
		                             s,
		                             a,
		                             x,
		                             y,
		                             ctx->base[s] + (size_t)a * cells + (size_t)y * (size_t)W + (size_t)x,
		                             codes + (size_t)hit[h] * (size_t)nch, /* cneed = na * nch */
		                             S);
	}

counted:
	/* This row's segments (one per anchor box), for collect_image. */
	for (int a = 0; a < na; a++)
		sc->seg[ctx->seg_base[s] + (size_t)a * (size_t)sc_s->grid_h + (size_t)y] = cnt[a];
}

/* Between A and B, one image: the candidates in anchor order, and each
 * class's (score, anchor) entries. */
static void collect_image(void* arg, size_t b, int part)
{
	(void)part;
	nms_job_t* const               j      = arg;
	const yolov5_tail_ctx_t* const ctx    = j->ctx;
	yolov5_nms_scratch_t* const    sc     = j->scratch[b];
	const int                      groups = ctx->cfg.nms.agnostic ? 1 : ctx->cfg.nc;
	size_t* const                  start  = sc->class_start;
	size_t                         n      = 0;

	memset(sc->kept, 0, sc->cap);
	/* Segments in output order, each scanned only if its row item found
	 * candidates in it: anchors come out increasing, as a full scan would. */
	for (int s = 0; s < ctx->nscales; s++)
	{
		const size_t cells = (size_t)ctx->seg_h[s] * (size_t)ctx->seg_w[s];
		for (int a = 0; a < ctx->seg_na[s]; a++)
			for (int y = 0; y < ctx->seg_h[s]; y++)
			{
				if (sc->seg[ctx->seg_base[s] + (size_t)a * (size_t)ctx->seg_h[s] + (size_t)y] == 0)
					continue;
				const size_t r0 = ctx->base[s] + (size_t)a * cells + (size_t)y * (size_t)ctx->seg_w[s];
				for (size_t r = r0; r < r0 + (size_t)ctx->seg_w[s]; r++)
					if (sc->flag[r])
						sc->cand[n++] = (int32_t)r;
			}
	}
	sc->ncand = n;

	memset(start, 0, ((size_t)groups + 1) * sizeof(*start));
	for (size_t i = 0; i < n; i++)
	{
		const uint64_t* const m = sc->ties + (size_t)sc->cand[i] * (size_t)sc->words;
		for (int w = 0; w < sc->words; w++)
			for (uint64_t bits = m[w]; bits != 0; bits &= bits - 1)
				start[w * 64 + __builtin_ctzll(bits) + 1]++;
	}
	for (int k = 0; k < groups; k++)
		start[k + 1] += start[k];
	if (grow_entries(sc, start[groups]) != 0)
	{
		__atomic_store_n(&j->failed, 1, __ATOMIC_RELAXED);
		sc->ncand = 0;
		memset(start, 0, ((size_t)groups + 1) * sizeof(*start));
		return;
	}

	for (size_t i = 0; i < n; i++)
	{
		const int32_t         r = sc->cand[i];
		const uint64_t* const m = sc->ties + (size_t)r * (size_t)sc->words;
		for (int w = 0; w < sc->words; w++)
			for (uint64_t bits = m[w]; bits != 0; bits &= bits - 1)
			{
				const int     k       = w * 64 + __builtin_ctzll(bits);
				const entry_t e       = { sc->score[r], r };
				sc->entry[start[k]++] = e;
			}
	}
	/* start[k] now ends class k: shift back. */
	for (int k = groups; k > 0; k--)
		start[k] = start[k - 1];
	start[0] = 0;
}

/* Phase B, one class of one image: ORT's NonMaxSuppression for that class.
 * Classes do not interact; an anchor kept by several only gets kept = 1 again. */
static void suppress_class(void* arg, size_t item, int part)
{
	const nms_job_t* const         j      = arg;
	const yolov5_tail_ctx_t* const ctx    = j->ctx;
	const size_t                   groups = ctx->cfg.nms.agnostic ? 1 : (size_t)ctx->cfg.nc;
	yolov5_nms_scratch_t* const    sc     = j->scratch[item / groups];
	const size_t                   k      = item % groups;
	const float                    iou    = ctx->cfg.nms.iou_threshold;
	entry_t* const                 e      = sc->entry + sc->class_start[k];
	const size_t                   n      = sc->class_start[k + 1] - sc->class_start[k];
	yolov5_boxes_t* const          sel    = &j->work->sel[part];
	int                            nsel   = 0;

	if (n > sel->cap)
	{
		float** const f[5] = { &sel->x_min, &sel->x_max, &sel->y_min, &sel->y_max, &sel->area };
		for (int i = 0; i < 5; i++)
		{
			float* const p = realloc(*f[i], n * sizeof(float));
			if (p == NULL)
			{
				__atomic_store_n((int*)&j->failed, 1, __ATOMIC_RELAXED);
				return;
			}
			*f[i] = p;
		}
		sel->cap = n;
	}

	qsort(e, n, sizeof(*e), by_score);
	for (size_t i = 0; i < n; i++)
	{
		const yolov5_box_t* const bx = sc->box + e[i].anchor;

		if (yolov5_iou_any(bx, sel, nsel, iou))
			continue;
		sel->x_min[nsel] = bx->x_min;
		sel->x_max[nsel] = bx->x_max;
		sel->y_min[nsel] = bx->y_min;
		sel->y_max[nsel] = bx->y_max;
		sel->area[nsel]  = bx->area;
		nsel++;
		__atomic_store_n(&sc->kept[e[i].anchor], 1, __ATOMIC_RELAXED);
	}
}

/* Phase C, one image: TopK of keep * M, then the output rows keep * decode. */
static void output_image(void* arg, size_t b, int part)
{
	const nms_job_t* const         j      = arg;
	const yolov5_tail_ctx_t* const ctx    = j->ctx;
	yolov5_nms_scratch_t* const    sc     = j->scratch[b];
	const yolov5_scale_t* const    scales = j->scales + b * (size_t)ctx->nscales;
	yolov5_row_t* const            row    = &j->work->row[part];
	float* const                   out    = j->out[b];
	const int                      nch    = ctx->nch;
	const size_t                   rows   = ctx->out_rows;
	size_t                         nkept  = 0;
	int                            s, a, y, x;

	for (size_t i = 0; i < sc->ncand; i++)
	{
		const int32_t r = sc->cand[i];
		if (sc->kept[r])
		{
			const entry_t e  = { sc->score[r], r };
			sc->top[nkept++] = e;
		}
	}
	qsort(sc->top, nkept, sizeof(*sc->top), by_score);

	/* The kept anchors' rows times 1 ... */
	size_t o = 0;
	for (; o < nkept && o < rows; o++)
	{
		const int32_t r = sc->top[o].anchor;
		yolov5_anchor_pos(ctx, scales, (size_t)r, &s, &a, &y, &x);
		yolov5_decode_anchor(ctx, s, a, x, y, sc->codes + (size_t)r * (size_t)nch, sc->tmp);
		yolov5_scale_row(sc->tmp, nch, 1.0f, out + o * (size_t)nch);
	}

	/* ... then the lowest anchors not kept, times 0. */
	for (size_t r = 0; o < rows && r < ctx->anchors; r++)
	{
		if (sc->kept[r])
			continue;
		yolov5_anchor_pos(ctx, scales, r, &s, &a, &y, &x);

		const yolov5_scale_t* const sc_s = &scales[s];
		const int8_t*               q;
		if (yolov5_sparse_layout(&sc_s->in))
			/* Only this box's lines of the block (sparse staging). */
			q = yolov5_stage_box(ctx, sc_s, s, y, a, x / 16, row) + (size_t)(x % 16) * (size_t)nch;
		else
		{
			if (row->image != sc_s->in.data || row->scale != s || row->y != y)
				yolov5_stage_row(ctx, sc_s, s, y, row);
			q = row->codes + (size_t)x * (size_t)(sc_s->na * nch) + (size_t)a * (size_t)nch;
		}
		yolov5_decode_anchor(ctx, s, a, x, y, q, sc->tmp);
		yolov5_scale_row(sc->tmp, nch, 0.0f, out + o * (size_t)nch);
		o++;
	}
}

int yolov5_tail_nms(const yolov5_tail_ctx_t*     ctx,
                    const yolov5_scale_t*        scales,
                    int                          nimg,
                    yolov5_nms_scratch_t* const* scratch,
                    yolov5_work_t*               work,
                    float* const*                out,
                    yolov5_prof_t*               prof)
{
	nms_job_t    job    = { ctx, scales, nimg, scratch, work, out, 0 };
	const size_t groups = ctx->cfg.nms.agnostic ? 1 : (size_t)ctx->cfg.nc;

	if (nimg <= 0)
		return -1;
	/* rows staged from the previous call may sit at the same addresses */
	for (int p = 0; p < YOLOV5_PARALLEL_MAX_PARTS; p++)
	{
		work->row[p].scale     = -1;
		work->row[p].box_scale = -1;
	}

	const uint64_t t0 = prof ? yolov5_now_ns() : 0;
	yolov5_parallel_for(yolov5_row_items(ctx, scales, nimg), candidates_row, &job);
	const uint64_t t1 = prof ? yolov5_now_ns() : 0;
	yolov5_parallel_for((size_t)nimg, collect_image, &job);
	if (job.failed)
		return -2;
	const uint64_t t2 = prof ? yolov5_now_ns() : 0;
	yolov5_parallel_for((size_t)nimg * groups, suppress_class, &job);
	if (job.failed)
		return -3;
	const uint64_t t3 = prof ? yolov5_now_ns() : 0;
	yolov5_parallel_for((size_t)nimg, output_image, &job);
	if (prof)
	{
		prof->screen_ns += t1 - t0;
		prof->collect_ns += t2 - t1;
		prof->suppress_ns += t3 - t2;
		prof->output_ns += yolov5_now_ns() - t3;
		for (int b = 0; b < nimg; b++)
			prof->candidates += scratch[b]->ncand;
	}
	return 0;
}
