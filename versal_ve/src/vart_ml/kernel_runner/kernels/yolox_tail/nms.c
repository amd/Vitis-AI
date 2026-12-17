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
 * The NMS of the YOLOX tail: onnxruntime's NonMaxSuppression on the candidates
 * decode.c found, then the graph's TopK(max_det) over the kept anchors and the
 * GatherElements of their decoded rows, times the keep mask.
 *
 * Phases (each a job for the pool when it has enough work; the result does not
 * depend on the split, see each):
 *   prepare   per image: each candidate's box as SuppressByIOU reads it, and
 *             its entries bucketed by class (counting, in candidate order);
 *   suppress  per (image, class): classes do not interact in the NMS, so each
 *             item sorts its own bucket and selects into its own slice;
 *   output    per image: TopK, kept rows times 1, then the lowest anchors not
 *             kept times 0 (so -0.0 where the decode is negative, as the graph).
 *
 * Kept has to mean what the graph keeps, so candidates are visited the way
 * onnxruntime's priority queue pops them (best score first, the lower anchor
 * first among equal scores) and the overlap test is its SuppressByIOU. Its
 * TopK breaks ties the same way.
 */

/* An IoU on the threshold decides a box, so products must round as they do in
 * onnxruntime rather than fuse into the sums. */
#pragma GCC optimize("fp-contract=off")

#include "parallel.h"
#include "yolox_tail.h"

#include <stdlib.h>
#include <string.h>

typedef struct
{
	float   score;
	int32_t anchor;
	int32_t cand;
} nms_entry_t;

/* Below this many entries over the call, suppression runs on the calling
 * thread: a job costs a fork/join, a real frame has a few dozen candidates. */
#define PARALLEL_MIN_ENTRIES 512

struct yolox_nms_scratch
{
	size_t        anchors;
	yolox_cand_t* cand;  /* a slot per anchor */
	int*          count; /* a count per tile */
	size_t        ncand;
	yolox_box_t*  box;  /* per candidate */
	uint8_t*      kept; /* per candidate, set by any class that selects it */

	/* Per class k: entries [start[k], start[k + 1]), and the boxes it selects
	 * in the same slice of sel. */
	size_t        start[YOLOX_MAX_CH + 1];
	nms_entry_t*  entry;
	yolox_boxes_t sel;
	size_t        entry_cap;
	nms_entry_t*  top; /* per candidate: the kept ones, ranked */
};

yolox_nms_scratch_t* yolox_nms_scratch_new(const yolox_scale_t* scales, int nscales)
{
	if (nscales <= 0 || nscales > YOLOX_MAX_SCALES)
		return NULL;

	yolox_nms_scratch_t* const sc = calloc(1, sizeof(*sc));
	if (sc == NULL)
		return NULL;

	const size_t anchors = yolox_tail_num_anchors(scales, nscales);

	sc->anchors = anchors;
	sc->cand    = malloc(anchors * sizeof(*sc->cand));
	sc->count   = malloc(yolox_tail_num_tiles(scales, nscales) * sizeof(*sc->count));
	sc->box     = malloc(anchors * sizeof(*sc->box));
	sc->kept    = malloc(anchors);
	sc->top     = malloc(anchors * sizeof(*sc->top));

	if (sc->cand == NULL || sc->count == NULL || sc->box == NULL || sc->kept == NULL || sc->top == NULL)
	{
		yolox_nms_scratch_free(sc);
		return NULL;
	}
	return sc;
}

static void free_entries(yolox_nms_scratch_t* sc)
{
	free(sc->entry);
	free(sc->sel.x_min);
	free(sc->sel.x_max);
	free(sc->sel.y_min);
	free(sc->sel.y_max);
	free(sc->sel.area);
}

void yolox_nms_scratch_free(yolox_nms_scratch_t* sc)
{
	if (sc == NULL)
		return;
	free(sc->cand);
	free(sc->count);
	free(sc->box);
	free(sc->kept);
	free(sc->top);
	free_entries(sc);
	free(sc);
}

/* Room for `need` entries and as many selected boxes. */
static int grow_entries(yolox_nms_scratch_t* sc, size_t need)
{
	if (need <= sc->entry_cap)
		return 0;

	void** const p[6]  = { (void**)&sc->entry,     (void**)&sc->sel.x_min, (void**)&sc->sel.x_max,
		                   (void**)&sc->sel.y_min, (void**)&sc->sel.y_max, (void**)&sc->sel.area };
	const size_t sz[6] = { sizeof(nms_entry_t), sizeof(float), sizeof(float),
		                   sizeof(float),       sizeof(float), sizeof(float) };

	for (int i = 0; i < 6; i++)
	{
		void* const q = realloc(*p[i], need * sz[i]);
		if (q == NULL)
			return -1;
		*p[i] = q;
	}
	sc->entry_cap = need;
	return 0;
}

/* Best score first, the lower anchor first on a tie: onnxruntime's priority
 * queue and TopK. A total order within a class (anchors differ). */
static int by_score(const void* pa, const void* pb)
{
	const nms_entry_t* const a = (const nms_entry_t*)pa;
	const nms_entry_t* const b = (const nms_entry_t*)pb;

	if (a->score != b->score)
		return a->score > b->score ? -1 : 1;
	return (a->anchor > b->anchor) - (a->anchor < b->anchor);
}

/* onnxruntime's MaxMin. */
static inline void min_max(float lhs, float rhs, float* lo, float* hi)
{
	if (lhs >= rhs)
	{
		*lo = rhs;
		*hi = lhs;
	}
	else
	{
		*lo = lhs;
		*hi = rhs;
	}
}

typedef struct
{
	const yolox_tail_ctx_t*     ctx;
	const yolox_scale_t*        scales; /* nimg * nscales */
	int                         nscales;
	yolox_nms_scratch_t* const* scratch;
	float* const*               out;
	int                         groups; /* classes, or 1 when agnostic */
	int                         failed;
} nms_job_t;

/* Runs fn over n items, on the pool when `parallel`, else here, item by item. */
static void run_items(size_t n, yolox_parallel_fn fn, void* arg, int parallel)
{
	if (parallel && n > 1)
		yolox_parallel_for(n, fn, arg);
	else
		for (size_t i = 0; i < n; i++)
			fn(arg, i, 0);
}

static void prepare_image(void* arg, size_t b, int part)
{
	(void)part;
	nms_job_t* const           j      = arg;
	yolox_nms_scratch_t* const sc     = j->scratch[b];
	const int                  groups = j->groups;
	size_t* const              start  = sc->start;

	memset(start, 0, ((size_t)groups + 1) * sizeof(*start));
	for (size_t i = 0; i < sc->ncand; i++)
	{
		const yolox_cand_t* const c = &sc->cand[i];

		/* The graph's corners, Sub(xy, 0.5 * wh) and Add(0.5 * wh, xy), as
		 * SuppressByIOU reads [y1, x1, y2, x2]. */
		const float        hw = 0.5f * c->box[2];
		const float        hh = 0.5f * c->box[3];
		const float        c0 = c->box[0] - hw, c1 = c->box[1] - hh, c2 = hw + c->box[0], c3 = hh + c->box[1];
		yolox_box_t* const bx = &sc->box[i];
		min_max(c1, c3, &bx->x_min, &bx->x_max);
		min_max(c0, c2, &bx->y_min, &bx->y_max);
		bx->area    = (bx->x_max - bx->x_min) * (bx->y_max - bx->y_min);
		sc->kept[i] = 0;

		if (groups == 1)
			start[1]++;
		else
			for (int w = 0; w < 2; w++)
				for (uint64_t m = c->cls_mask[w]; m != 0; m &= m - 1)
					start[64 * w + __builtin_ctzll(m) + 1]++;
	}
	for (int k = 0; k < groups; k++)
		start[k + 1] += start[k];
	if (grow_entries(sc, start[groups]) != 0)
	{
		__atomic_store_n(&j->failed, 1, __ATOMIC_RELAXED);
		return;
	}

	/* Fill the buckets in candidate order, start[k] walking to the end of k. */
	for (size_t i = 0; i < sc->ncand; i++)
	{
		const yolox_cand_t* const c = &sc->cand[i];
		const nms_entry_t         e = { c->score, c->anchor, (int32_t)i };

		if (groups == 1)
			sc->entry[start[0]++] = e;
		else
			for (int w = 0; w < 2; w++)
				for (uint64_t m = c->cls_mask[w]; m != 0; m &= m - 1)
					sc->entry[start[64 * w + __builtin_ctzll(m)]++] = e;
	}
	for (int k = groups; k > 0; k--)
		start[k] = start[k - 1];
	start[0] = 0;
}

/* One class of one image: onnxruntime's NonMaxSuppression for that class. */
static void suppress_class(void* arg, size_t item, int part)
{
	(void)part;
	const nms_job_t* const        j    = arg;
	const yolox_tail_ctx_t* const ctx  = j->ctx;
	yolox_nms_scratch_t* const    sc   = j->scratch[item / (size_t)j->groups];
	const size_t                  k    = item % (size_t)j->groups;
	const size_t                  lo   = sc->start[k];
	const size_t                  n    = sc->start[k + 1] - lo;
	nms_entry_t* const            e    = sc->entry + lo;
	const size_t                  rows = ctx->out_rows; /* min(max_det, anchors) */
	const float                   iou  = ctx->cfg.nms.iou_threshold;
	/* This class's slice of the selected boxes. */
	const yolox_boxes_t sel = {
		sc->sel.x_min + lo, sc->sel.x_max + lo, sc->sel.y_min + lo, sc->sel.y_max + lo, sc->sel.area + lo
	};
	size_t nsel = 0;

	qsort(e, n, sizeof(*e), by_score);
	for (size_t i = 0; i < n; i++)
	{
		/* Past max_det kept boxes a class can add nothing to the TopK: the
		 * ones it already kept outrank every later entry of the class. */
		if (nsel >= rows)
			break;

		const yolox_box_t* const bx = &sc->box[e[i].cand];
		if (yolox_iou_any(bx, &sel, nsel, iou))
			continue;
		sel.x_min[nsel] = bx->x_min;
		sel.x_max[nsel] = bx->x_max;
		sel.y_min[nsel] = bx->y_min;
		sel.y_max[nsel] = bx->y_max;
		sel.area[nsel]  = bx->area;
		nsel++;
		__atomic_store_n(&sc->kept[e[i].cand], 1, __ATOMIC_RELAXED);
	}
}

/* One output row: the decoded box, then the dequantised obj and class codes. */
static inline void write_row(const yolox_tail_ctx_t* ctx, const yolox_cand_t* c, float* row)
{
	memcpy(row, c->box, sizeof(c->box));
	yolox_dequant_row(c->codes + 4, 1 + ctx->cfg.nc, ctx->dequant[c->scale], row + 4);
}

/* TopK over keep * best of one image, and its output rows, keep * decode. */
static void output_image(void* arg, size_t b, int part)
{
	(void)part;
	const nms_job_t* const        j     = arg;
	const yolox_tail_ctx_t* const ctx   = j->ctx;
	yolox_nms_scratch_t* const    sc    = j->scratch[b];
	float* const                  out   = j->out[b];
	const int                     nch   = 5 + ctx->cfg.nc;
	const size_t                  rows  = ctx->out_rows;
	size_t                        nkept = 0;

	for (size_t i = 0; i < sc->ncand; i++)
		if (sc->kept[i])
		{
			const nms_entry_t ranked = { sc->cand[i].score, sc->cand[i].anchor, (int32_t)i };
			sc->top[nkept++]         = ranked;
		}
	qsort(sc->top, nkept, sizeof(*sc->top), by_score);

	/* Kept rows: keep is 1, and 1 * x is x. */
	size_t o = 0;
	for (; o < nkept && o < rows; o++)
		write_row(ctx, &sc->cand[sc->top[o].cand], out + o * (size_t)nch);

	/* Then TopK's value-0 entries, the lowest anchors not kept (candidates are
	 * in anchor order), whose rows the graph multiplies by 0: -0.0 where the
	 * decode is negative. */
	const yolox_scale_t* const scales = j->scales + b * (size_t)j->nscales;
	float                      tmp[YOLOX_MAX_CH];
	size_t                     ci = 0;
	yolox_block_cache_t        cache;

	cache.scale = -1;

	for (size_t a = 0; o < rows && a < sc->anchors; a++)
	{
		while (ci < sc->ncand && (size_t)sc->cand[ci].anchor < a)
			ci++;
		if (ci < sc->ncand && (size_t)sc->cand[ci].anchor == a && sc->kept[ci])
			continue;

		yolox_tail_decode_anchor(ctx, scales, j->nscales, a, tmp, &cache);
		float* const row = out + o * (size_t)nch;
		for (int c = 0; c < nch; c++)
			row[c] = 0.0f * tmp[c];
		o++;
	}
}

int yolox_tail_nms(const yolox_tail_ctx_t*     ctx,
                   const yolox_scale_t*        scales,
                   int                         nscales,
                   int                         nimg,
                   yolox_nms_scratch_t* const* scratch,
                   float* const*               out,
                   yolox_prof_t*               prof)
{
	yolox_cand_t* cand[YOLOX_MAX_BATCH];
	int*          count[YOLOX_MAX_BATCH];
	size_t        ncand[YOLOX_MAX_BATCH];

	if (nimg <= 0 || nimg > YOLOX_MAX_BATCH)
		return -1;

	for (int b = 0; b < nimg; b++)
	{
		cand[b]  = scratch[b]->cand;
		count[b] = scratch[b]->count;
	}

	const uint64_t t0 = prof != NULL ? yolox_now_ns() : 0;

	if (yolox_tail_candidates(ctx, scales, nscales, nimg, cand, count, ncand) != 0)
		return -2;

	const uint64_t t1 = prof != NULL ? yolox_now_ns() : 0;

	nms_job_t job   = { ctx, scales, nscales, scratch, out, ctx->cfg.nms.agnostic ? 1 : ctx->cfg.nc, 0 };
	size_t    total = 0;

	for (int b = 0; b < nimg; b++)
	{
		scratch[b]->ncand = ncand[b];
		total += ncand[b];
	}

	run_items((size_t)nimg, prepare_image, &job, nimg > 1);
	if (job.failed)
		return -3;

	size_t entries = 0;
	for (int b = 0; b < nimg; b++)
		entries += scratch[b]->start[job.groups];

	const uint64_t t2 = prof != NULL ? yolox_now_ns() : 0;
	run_items((size_t)nimg * (size_t)job.groups, suppress_class, &job, entries >= PARALLEL_MIN_ENTRIES);
	const uint64_t t3 = prof != NULL ? yolox_now_ns() : 0;
	run_items((size_t)nimg, output_image, &job, nimg > 1);

	if (prof != NULL)
	{
		prof->decode_ns += t1 - t0;
		prof->prepare_ns += t2 - t1;
		prof->suppress_ns += t3 - t2;
		prof->nms_ns += yolox_now_ns() - t3;
		prof->candidates += total;
		prof->images += (uint64_t)nimg;
	}

	return 0;
}
