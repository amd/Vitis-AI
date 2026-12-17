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
 * The NMS after the tail: the suppression onnxruntime's NonMaxSuppression
 * makes, on the candidates neon.c decoded, then the max_det best kept anchors
 * the export's TopK picks.
 *
 * What it keeps has to be what the graph keeps, box for box, so the order
 * candidates are visited in and the overlap test are onnxruntime's: best score
 * first and the lower anchor first among equal scores, which is also how its
 * TopK orders the kept ones.
 */

/* An IoU on the threshold decides a box, so the products must round as they
 * do in onnxruntime rather than fuse into the sums. */
#pragma GCC optimize("fp-contract=off")

#include "yolov8_tail.h"

#include <stdlib.h>
#include <string.h>

typedef struct
{
	float   score;
	int32_t anchor;
	int32_t cand;
	int32_t cls;
} nms_entry_t;

struct yolov8_nms_scratch
{
	size_t         anchors;
	yolov8_cand_t* cand;  /* a slot per anchor */
	int*           count; /* a count per tile */
	float (*corner)[4];
	uint8_t*     kept;
	int32_t*     selected;
	nms_entry_t* entry;
	size_t       entry_cap;
	size_t       anchors_before[YOLOV8_MAX_SCALES];
};

yolov8_nms_scratch_t* yolov8_nms_scratch_new(const yolov8_scale_t* scales, int nscales)
{
	yolov8_nms_scratch_t* const sc = calloc(1, sizeof(*sc));

	if (sc == NULL || nscales <= 0 || nscales > YOLOV8_MAX_SCALES)
	{
		free(sc);
		return NULL;
	}

	size_t anchors = 0;
	for (int s = 0; s < nscales; s++)
	{
		sc->anchors_before[s] = anchors;
		anchors += (size_t)scales[s].grid_h * (size_t)scales[s].grid_w;
	}

	sc->anchors   = anchors;
	sc->cand      = malloc(anchors * sizeof(*sc->cand));
	sc->count     = malloc(yolov8_tail_num_tiles(scales, nscales) * sizeof(*sc->count));
	sc->corner    = malloc(anchors * sizeof(*sc->corner));
	sc->kept      = malloc(anchors);
	sc->selected  = malloc(anchors * sizeof(*sc->selected));
	sc->entry_cap = anchors;
	sc->entry     = malloc(anchors * sizeof(*sc->entry));

	if (sc->cand == NULL || sc->count == NULL || sc->corner == NULL || sc->kept == NULL
	    || sc->selected == NULL || sc->entry == NULL)
	{
		yolov8_nms_scratch_free(sc);
		return NULL;
	}

	return sc;
}

void yolov8_nms_scratch_free(yolov8_nms_scratch_t* sc)
{
	if (sc == NULL)
		return;

	free(sc->cand);
	free(sc->count);
	free(sc->corner);
	free(sc->kept);
	free(sc->selected);
	free(sc->entry);
	free(sc);
}

/* Each class's candidates together, best first, the lower anchor first on a tie. */
static int by_class(const void* pa, const void* pb)
{
	const nms_entry_t* const a = (const nms_entry_t*)pa;
	const nms_entry_t* const b = (const nms_entry_t*)pb;

	if (a->cls != b->cls)
		return a->cls < b->cls ? -1 : 1;
	if (a->score != b->score)
		return a->score > b->score ? -1 : 1;
	return (a->anchor > b->anchor) - (a->anchor < b->anchor);
}

static int by_score(const void* pa, const void* pb)
{
	const nms_entry_t* const a = (const nms_entry_t*)pa;
	const nms_entry_t* const b = (const nms_entry_t*)pb;

	if (a->score != b->score)
		return a->score > b->score ? -1 : 1;
	return (a->anchor > b->anchor) - (a->anchor < b->anchor);
}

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

/*
 * onnxruntime's SuppressByIOU, step for step: `cand` is the box being
 * considered, `kept` one already selected. It names coordinates 1 and 3 x,
 * reading boxes as [y1, x1, y2, x2]; the export feeds [x1, y1, x2, y2], which
 * only swaps the names.
 */
static int suppressed(const float* cand, const float* kept, float iou_threshold)
{
	float x1_min, x1_max, x2_min, x2_max;
	min_max(cand[1], cand[3], &x1_min, &x1_max);
	min_max(kept[1], kept[3], &x2_min, &x2_max);

	const float ix_min = x1_min > x2_min ? x1_min : x2_min;
	const float ix_max = x1_max < x2_max ? x1_max : x2_max;
	if (ix_max <= ix_min)
		return 0;

	float y1_min, y1_max, y2_min, y2_max;
	min_max(cand[0], cand[2], &y1_min, &y1_max);
	min_max(kept[0], kept[2], &y2_min, &y2_max);

	const float iy_min = y1_min > y2_min ? y1_min : y2_min;
	const float iy_max = y1_max < y2_max ? y1_max : y2_max;
	if (iy_max <= iy_min)
		return 0;

	const float inter = (ix_max - ix_min) * (iy_max - iy_min);
	if (inter <= 0.0f)
		return 0;

	const float area1 = (x1_max - x1_min) * (y1_max - y1_min);
	const float area2 = (x2_max - x2_min) * (y2_max - y2_min);
	const float uni   = area1 + area2 - inter;
	if (area1 <= 0.0f || area2 <= 0.0f || uni <= 0.0f)
		return 0;

	return inter / uni > iou_threshold;
}

static int grow_entries(yolov8_nms_scratch_t* sc, size_t need)
{
	if (need <= sc->entry_cap)
		return 0;

	nms_entry_t* const e = realloc(sc->entry, need * sizeof(*e));
	if (e == NULL)
		return -1;

	sc->entry     = e;
	sc->entry_cap = need;
	return 0;
}

/* The suppression of one image whose ncand candidates are in sc->cand. */
static int nms_select(const yolov8_tail_ctx_t* ctx,
                      const yolov8_scale_t*    scales,
                      int                      nscales,
                      yolov8_nms_scratch_t*    sc,
                      size_t                   ncand,
                      float*                   out)
{
	const yolov8_nms_cfg_t* const nms  = &ctx->cfg.nms;
	const int                     nc   = ctx->cfg.nc;
	const size_t                  cols = yolov8_tail_nms_out_cols(ctx, scales, nscales);

	/* An anchor competes for each class scoring its best, or once for all. */
	size_t nentry = ncand;
	if (!nms->agnostic)
		for (size_t i = 0; i < ncand; i++)
			nentry += (size_t)sc->cand[i].ties;
	if (grow_entries(sc, nentry) != 0)
		return -1;

	size_t e = 0;

	for (size_t i = 0; i < ncand; i++)
	{
		const yolov8_cand_t* const c = &sc->cand[i];

		/* The corners the export takes: the centre, less and plus half the size. */
		if (ctx->cfg.box_fmt == YOLOV8_BOX_XYWH)
		{
			const float hw = c->box[2] * 0.5f;
			const float hh = c->box[3] * 0.5f;

			sc->corner[i][0] = c->box[0] - hw;
			sc->corner[i][1] = c->box[1] - hh;
			sc->corner[i][2] = c->box[0] + hw;
			sc->corner[i][3] = c->box[1] + hh;
		}
		else
			memcpy(sc->corner[i], c->box, sizeof(sc->corner[i]));

		sc->kept[i] = 0;

		nms_entry_t base = { c->score, c->anchor, (int32_t)i, nms->agnostic ? 0 : c->cls };
		sc->entry[e++]   = base;

		if (!nms->agnostic && c->ties > 0)
		{
			const float* const sig = ctx->sigmoid_lut[c->scale];

			for (int j = c->cls + 1; j < nc; j++)
				if (sig[(int)c->cls_codes[j] + 128] == c->score)
				{
					base.cls       = j;
					sc->entry[e++] = base;
				}
		}
	}

	qsort(sc->entry, e, sizeof(*sc->entry), by_class);

	int32_t      cls       = -1;
	size_t       nselected = 0;
	const size_t class_cap = (size_t)nms->max_det;

	for (size_t k = 0; k < e; k++)
	{
		const nms_entry_t* const en = &sc->entry[k];

		if (en->cls != cls)
		{
			cls       = en->cls;
			nselected = 0;
		}

		/* A class can't contribute more than max_det to the final top-K:
		 * entries are sorted best-first, so the (max_det+1)-th kept box of
		 * any class has a lower score than the max_det already kept and
		 * can never appear in the output. Without this cap the inner loop
		 * is O(candidates * kept), which is quadratic when a low threshold
		 * makes most anchors candidates and most boxes non-overlapping. */
		if (nselected >= class_cap)
			continue;

		int keep = 1;
		for (size_t m = 0; m < nselected && keep; m++)
			keep = !suppressed(sc->corner[en->cand], sc->corner[sc->selected[m]], nms->iou_threshold);

		if (keep)
		{
			sc->selected[nselected++] = en->cand;
			sc->kept[en->cand]        = 1;
		}
	}

	/* The entries are done with, and there are at least as many as kept anchors. */
	size_t nkept = 0;
	for (size_t i = 0; i < ncand; i++)
		if (sc->kept[i])
		{
			const nms_entry_t ranked = { sc->cand[i].score, sc->cand[i].anchor, (int32_t)i, 0 };
			sc->entry[nkept++]       = ranked;
		}

	qsort(sc->entry, nkept, sizeof(*sc->entry), by_score);

	/* One pass, row by row: each output row gets its kept columns and then
	 * its zeros, so the tensor is written once (no clearing pass first). */
	const size_t nout = nkept < cols ? nkept : cols;

	for (int ch = 0; ch < 4 + nc; ch++)
	{
		float* const row = out + (size_t)ch * cols;

		for (size_t j = 0; j < nout; j++)
		{
			const yolov8_cand_t* const c = &sc->cand[sc->entry[j].cand];

			row[j] = ch < 4 ? c->box[ch] : ctx->sigmoid_lut[c->scale][(int)c->cls_codes[ch - 4] + 128];
		}
		memset(row + nout, 0, (cols - nout) * sizeof(*row));
	}

	return 0;
}

int yolov8_tail_nms(const yolov8_tail_ctx_t*     ctx,
                    const yolov8_scale_t*        scales,
                    int                          nscales,
                    int                          nimg,
                    yolov8_nms_scratch_t* const* scratch,
                    float* const*                out)
{
	yolov8_cand_t* cand[YOLOV8_MAX_BATCH];
	int*           count[YOLOV8_MAX_BATCH];
	size_t         ncand[YOLOV8_MAX_BATCH];

	if (nimg <= 0 || nimg > YOLOV8_MAX_BATCH)
		return -1;

	for (int b = 0; b < nimg; b++)
	{
		cand[b]  = scratch[b]->cand;
		count[b] = scratch[b]->count;
	}

	if (yolov8_tail_candidates(ctx, scales, nscales, nimg, cand, count, ncand) != 0)
		return -1;

	for (int b = 0; b < nimg; b++)
	{
		const yolov8_scale_t* const img = scales + (size_t)b * (size_t)nscales;

		if (nms_select(ctx, img, nscales, scratch[b], ncand[b], out[b]) != 0)
			return -1;
	}

	return 0;
}
