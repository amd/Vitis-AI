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
 * Entry points of the YOLOv5 detection-tail kernel (decode, optionally NMS +
 * TopK), so vart_ml_runner evaluates the tail with compiled code instead of ONNX
 * Runtime. A snapshot asks for it by name:
 *
 *   <snapshot>/<node>_call/<node>.onnx        <- what ORT would run
 *   <snapshot>/<node>_call/neon_kernel.json   <- "kernel": "yolov5_tail", contract, params
 *
 *   {
 *     "kernel": "yolov5_tail", "contract": "yolov5_tail_nms",
 *     "params": {
 *       "nc": 80,
 *       "nms": { "iou_threshold": 0.7, "score_threshold": 0.25, "agnostic": 0, "max_det": 300 },
 *       "scales": [ { "grid_h": 80, "grid_w": 80, "stride": 8, "dequant": 0.0625, "input": 2,
 *                     "anchors": [[10, 13], [16, 30], [33, 23]] }, ... ]
 *     }
 *   }
 *
 * "scales" are in output row order; "input" names the node input carrying each.
 * A missing or unreadable sidecar, an unknown contract or any tensor that does
 * not match makes init decline the node (ORT then runs it) rather than guess.
 *
 * Environment:
 *   VAISW_NEON_THREADS       threads of the kernels' pool (default: the online
 *                            cores); the output does not depend on it
 *   VAISW_NEON_DEVICE_LOADS  pairs | lines: how NPU memory is read (default from
 *                            the core type); the output does not depend on it
 *   VAISW_YOLOV5_PROFILE     prints a phase breakdown when the node is released
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../neon_json.h"
#include "../../kernel_plugin.h"
#include "yolov5_tail.h"

#define MAX_SCALES YOLOV5_MAX_SCALES
/* Scratch kept between runs; more runs at once allocate their own. */
#define SCRATCH_POOL 8

#define SIDECAR_NAME "neon_kernel.json"

/*
 * The contracts of Yolov5TailMatcher. A contract this plugin predates is not
 * here, so init declines the node instead of reading it under the wrong one.
 */
static const struct
{
	const char* name;
	int         nms; /* followed by NMS + TopK(max_det) */
} CONTRACTS[] = {
	{ "yolov5_tail", 0 },     /* the decode alone: [n, anchors, 5 + nc] */
	{ "yolov5_tail_nms", 1 }, /* decode + NMS + TopK: [n, max_det, 5 + nc] */
};
#define CONTRACT_COUNT ((int)(sizeof(CONTRACTS) / sizeof(CONTRACTS[0])))

/* Per-call scratch: the participants' buffers, and the NMS scratch of each image. */
typedef struct
{
	yolov5_work_t         work;
	yolov5_nms_scratch_t* nms[YOLOV5_MAX_BATCH];
} scratch_t;

struct plugin_ctx
{
	yolov5_tail_ctx_t tail;
	yolov5_scale_t    scales[MAX_SCALES];
	int               nscales;
	int               input_idx[MAX_SCALES]; /* node input feeding each scale */
	size_t            n_in;
	size_t            batch_size;
	size_t            in_bytes[MAX_SCALES]; /* per image, indexed by scale */
	size_t            out_bytes;            /* per image */

	int             profiling;
	yolov5_prof_t   prof; /* guarded by lock */
	pthread_mutex_t lock; /* guards idle[] and prof */
	scratch_t*      idle[SCRATCH_POOL];
	int             nidle;
};

/*
 * Reads the sidecar. Returns 0, or a distinct negative code:
 *   -1 unreadable, -2 unknown contract / no params, -3 bad nc,
 *   -4 bad nms block, or one present for the dense contract, -5 bad scales
 *   array, -6 bad scale entry, -7 bad anchors of a scale.
 */
static int read_sidecar(const char*        node_dir,
                        yolov5_tail_cfg_t* cfg,
                        yolov5_scale_t*    scales,
                        int*               input_idx,
                        int*               nscales)
{
	char path[4096];
	snprintf(path, sizeof(path), "%s/%s", node_dir, SIDECAR_NAME);

	neon_json_t* const root = neon_json_parse_file(path);
	if (root == NULL)
		return -1;

	int                err      = -2;
	int                contract = -1;
	const char* const  name     = neon_json_get_string(root, "contract");
	const char* const  kernel   = neon_json_get_string(root, "kernel");
	const neon_json_t* params   = neon_json_get(root, "params");
	const neon_json_t* arr      = neon_json_get(params, "scales");

	for (int i = 0; name != NULL && i < CONTRACT_COUNT; i++)
		if (strcmp(name, CONTRACTS[i].name) == 0)
			contract = i;
	if (contract < 0 || params == NULL || kernel == NULL || strcmp(kernel, "yolov5_tail") != 0)
		goto out;

	memset(cfg, 0, sizeof(*cfg));

	err = -3;
	if (neon_json_get_int(params, "nc", &cfg->nc) != 0 || cfg->nc <= 0 || cfg->nc > YOLOV5_MAX_NC)
		goto out;

	/* The contract and the parameters have to agree. */
	err              = -4;
	cfg->nms_enabled = CONTRACTS[contract].nms;
	if (!cfg->nms_enabled)
	{
		if (neon_json_get(params, "nms") != NULL)
			goto out;
	}
	else
	{
		const neon_json_t* const nms = neon_json_get(params, "nms");

		if (nms == NULL || neon_json_get_float(nms, "iou_threshold", &cfg->nms.iou_threshold) != 0
		    || neon_json_get_float(nms, "score_threshold", &cfg->nms.score_threshold) != 0
		    || neon_json_get_int(nms, "agnostic", &cfg->nms.agnostic) != 0
		    || neon_json_get_int(nms, "max_det", &cfg->nms.max_det) != 0)
			goto out;
		/* ORT requires an IoU threshold in [0, 1]; a candidate is a score
		 * above the threshold, which the kernel derives from "M > threshold"
		 * only for a threshold >= 0 (what the matcher accepts). */
		if (!(cfg->nms.iou_threshold >= 0.0f && cfg->nms.iou_threshold <= 1.0f)
		    || !(cfg->nms.score_threshold >= 0.0f) || cfg->nms.max_det <= 0
		    || (cfg->nms.agnostic != 0 && cfg->nms.agnostic != 1))
			goto out;
	}

	err = -5;
	if (arr == NULL || arr->type != NEON_JSON_ARRAY || arr->count == 0 || arr->count > MAX_SCALES)
		goto out;

	for (size_t s = 0; s < arr->count; s++)
	{
		const neon_json_t* const js = neon_json_at(arr, s);
		yolov5_scale_t* const    sc = &scales[s];

		err = -6;
		memset(sc, 0, sizeof(*sc));
		if (neon_json_get_int(js, "grid_h", &sc->grid_h) != 0
		    || neon_json_get_int(js, "grid_w", &sc->grid_w) != 0
		    || neon_json_get_float(js, "stride", &sc->stride) != 0
		    || neon_json_get_float(js, "dequant", &sc->dequant) != 0
		    || neon_json_get_int(js, "input", &input_idx[s]) != 0)
			goto out;
		/* grid coordinates up to 2^15 stay exact as (float)x - 0.5 */
		if (sc->grid_h <= 0 || sc->grid_w <= 0 || sc->grid_h > 32767 || sc->grid_w > 32767
		    || !(sc->stride > 0.0f) || !(sc->dequant > 0.0f) || input_idx[s] < 0
		    || input_idx[s] >= MAX_SCALES)
			goto out;

		err                        = -7;
		const neon_json_t* const a = neon_json_get(js, "anchors");
		if (a == NULL || a->type != NEON_JSON_ARRAY || a->count == 0 || a->count > YOLOV5_MAX_NA)
			goto out;
		for (size_t i = 0; i < a->count; i++)
		{
			const neon_json_t* const wh = neon_json_at(a, i);
			if (wh == NULL || wh->type != NEON_JSON_ARRAY || wh->count != 2)
				goto out;
			for (size_t j = 0; j < 2; j++)
			{
				const neon_json_t* const v = neon_json_at(wh, j);
				if (v == NULL || v->type != NEON_JSON_NUMBER)
					goto out;
				sc->anchor[i][j] = (float)v->number;
				if (!(sc->anchor[i][j] > 0.0f) || !((double)sc->anchor[i][j] == v->number))
					goto out; /* positive and an FP32 value, as the graph's constant */
			}
		}
		sc->na = (int)a->count;
	}
	*nscales = (int)arr->count;
	err      = 0;

out:
	neon_json_free(root);
	return err;
}

/*
 * Checks the physical layout of a scale's input and records it in p. Only
 * layouts read exactly are accepted; anything else declines. `nch` is the
 * channels the kernel reads (na * (5 + nc)); a channel-block axis may hold more.
 * Also sets p->row_bytes, the staging bytes of one grid row (decode.c).
 */
static int set_storage_layout(yolov5_plane_t*                  p,
                              const struct kernel_tensor_info* t,
                              int                              grid_h,
                              int                              grid_w,
                              int                              nch,
                              int64_t                          batch)
{
	const int64_t* d  = t->storage_shape;
	const int64_t  c4 = (nch + 3) / 4;

	memset(p->storage_shape, 0, sizeof(p->storage_shape));
	p->cblock = 0;

	switch (t->storage_layout)
	{
	/*
	 * Plain NHWC, and NHWC with the channels padded to a multiple of 4 or 8
	 * (VEK280 reports NHWC outputs as NHWC8). The rows are the same; only the
	 * stride between positions can differ, and when the storage shape is given
	 * it is that shape's channel count, not the logical one.
	 */
	case KERNEL_LAYOUT_NHWC:
	case KERNEL_LAYOUT_NHWC4:
	case KERNEL_LAYOUT_NHWC8:
	{
		const int64_t align = t->storage_layout == KERNEL_LAYOUT_NHWC8   ? 8
		                      : t->storage_layout == KERNEL_LAYOUT_NHWC4 ? 4
		                                                                 : 1;

		if (t->storage_ndim == 4)
		{
			if (d[0] != batch || d[1] != grid_h || d[2] != grid_w || d[3] < nch || d[3] % align != 0
			    || t->storage_size_in_bytes < (size_t)grid_h * (size_t)grid_w * (size_t)d[3])
				return -1;
			memcpy(p->storage_shape, d, 4 * sizeof(*d));
			p->channels  = (int)d[3];
			p->input_fmt = YOLOV5_INPUT_NHWC;
			p->row_bytes = (size_t)grid_w * (size_t)p->channels;
			return 0;
		}
		/* No storage shape to read the stride from: only a logical width that
		 * already satisfies the alignment is the same layout. */
		if (p->channels % align != 0)
			return -1;
	}
		/* fall through */
	case KERNEL_LAYOUT_UNKNOWN:
		if (t->storage_size_in_bytes < t->size_in_bytes)
			return -1;
		p->input_fmt = YOLOV5_INPUT_NHWC;
		p->row_bytes = (size_t)grid_w * (size_t)p->channels;
		return 0;

	case KERNEL_LAYOUT_NHW16C4WC:
		if (t->storage_ndim != 6 || d[0] != batch || d[1] != grid_h || d[2] != (grid_w + 15) / 16 || d[3] < c4
		    || d[4] != 16 || d[5] != 4)
			return -1;
		p->input_fmt = YOLOV5_INPUT_NHW16C4WC;
		p->row_bytes = (size_t)d[2] * (size_t)d[3] * 64;
		break;

	case KERNEL_LAYOUT_NHW16WC4C:
		if (t->storage_ndim != 6 || d[0] != batch || d[1] != grid_h || d[2] != (grid_w + 15) / 16
		    || d[3] != 16 || d[4] < c4 || d[5] != 4)
			return -1;
		p->input_fmt = YOLOV5_INPUT_NHW16WC4C;
		p->row_bytes = (size_t)d[2] * 16 * (size_t)d[4] * 4;
		break;

	case KERNEL_LAYOUT_NH2HWC4C:
		if (t->storage_ndim != 6 || d[0] != batch || d[1] != (grid_h + 1) / 2 || d[2] != 2 || d[3] < grid_w
		    || d[4] < c4 || d[5] != 4)
			return -1;
		p->input_fmt = YOLOV5_INPUT_NH2HWC4C;
		p->row_bytes = (size_t)d[3] * (size_t)d[4] * 4;
		break;

	case KERNEL_LAYOUT_NH2C4HWC:
		if (t->storage_ndim != 6 || d[0] != batch || d[1] != (grid_h + 1) / 2 || d[2] < c4 || d[3] != 2
		    || d[4] < grid_w || d[5] != 4)
			return -1;
		p->input_fmt = YOLOV5_INPUT_NH2C4HWC;
		p->row_bytes = (size_t)c4 * (size_t)d[4] * 4;
		break;

	case KERNEL_LAYOUT_NC4HW4:
	case KERNEL_LAYOUT_NC8HW8:
	{
		const int64_t cb = t->storage_layout == KERNEL_LAYOUT_NC4HW4 ? 4 : 8;

		if (t->storage_ndim != 5 || d[0] != batch || d[1] < (nch + cb - 1) / cb || d[2] != grid_h
		    || d[3] != grid_w || d[4] != cb)
			return -1;
		p->input_fmt = YOLOV5_INPUT_NCHWC;
		p->cblock    = (int)cb;
		p->row_bytes = (size_t)((nch + cb - 1) / cb) * (size_t)d[3] * (size_t)cb;
		break;
	}

	default:
		return -1;
	}

	/* Sizes are per image while shapes are for the call: skip the batch. */
	size_t elems = 1;
	for (int i = 0; i < t->storage_ndim; i++)
	{
		if (d[i] <= 0)
			return -1;
		p->storage_shape[i] = d[i];
		if (i > 0)
			elems *= (size_t)d[i];
	}
	return t->storage_size_in_bytes >= elems ? 0 : -1;
}

/* Checks a node input really is the scale's tensor and binds p to it. */
static int bind_plane(yolov5_plane_t*                  p,
                      const struct kernel_tensor_info* in,
                      int                              grid_h,
                      int                              grid_w,
                      int                              nch,
                      int64_t                          batch)
{
	if (in->dtype != KERNEL_DT_INT8)
		return -14;

	/* The NPU pads channels to its alignment (255 -> 256); the graph slices
	 * the leading ones back out, so the stride is the tensor's own width. */
	p->channels = in->ndim == 4 ? (int)in->shape[3] : nch;

	if (set_storage_layout(p, in, grid_h, grid_w, nch, batch) != 0)
		return -21;

	if (in->ndim == 4)
	{
		if (in->shape[0] != batch || in->shape[1] != grid_h || in->shape[2] != grid_w || in->shape[3] < nch)
			return -16;
		/* NHWC read with the logical width: the logical buffer has to hold it. */
		if (p->input_fmt == YOLOV5_INPUT_NHWC && p->channels == (int)in->shape[3]
		    && in->size_in_bytes < (size_t)grid_h * (size_t)grid_w * (size_t)p->channels)
			return -16;
	}
	else if (in->ndim == 5 || in->ndim == 6)
	{
		/* The physical shape exposed directly: it has to be the storage one. */
		if (p->input_fmt == YOLOV5_INPUT_NHWC || in->storage_ndim != in->ndim)
			return -15;
		for (int d = 0; d < in->ndim; d++)
			if (in->shape[d] != in->storage_shape[d])
				return -16;
	}
	else
		return -15;

	return 0;
}

/*
 * Says on stderr why an input was declined: the runtime only reports the code,
 * and what the kernel was handed is what decides whether the layout is missing
 * from set_storage_layout() or the sidecar disagrees with the graph.
 */
static void describe_decline(const struct kernel_tensor_info* t,
                             int                              input,
                             int                              scale,
                             int                              grid_h,
                             int                              grid_w,
                             int                              nch,
                             int64_t                          batch,
                             int                              err)
{
	char shape[128] = "", storage[128] = "";
	int  n = 0;

	for (int d = 0; d < t->ndim && n < (int)sizeof(shape) - 24; d++)
		n += snprintf(shape + n, sizeof(shape) - (size_t)n, "%s%lld", d ? "," : "", (long long)t->shape[d]);
	n = 0;
	for (int d = 0; d < t->storage_ndim && n < (int)sizeof(storage) - 24; d++)
		n += snprintf(
		    storage + n, sizeof(storage) - (size_t)n, "%s%lld", d ? "," : "", (long long)t->storage_shape[d]);

	fprintf(
	    stderr,
	    "[NEON] yolov5_tail: declined input %d (%s) for scale %d (expected %lldx%dx%dx>=%d INT8), err %d: "
	    "dtype %d, shape [%s], size %zu B; storage layout %d, shape [%s], size %zu B\n",
	    input,
	    t->name != NULL ? t->name : "?",
	    scale,
	    (long long)batch,
	    grid_h,
	    grid_w,
	    nch,
	    err,
	    t->dtype,
	    shape,
	    t->size_in_bytes,
	    t->storage_layout,
	    storage,
	    t->storage_size_in_bytes);
}

/* Output layouts that leave a 3-D float tensor dense and row-major. */
static int output_layout_ok(int layout)
{
	switch (layout)
	{
	case KERNEL_LAYOUT_UNKNOWN:
	case KERNEL_LAYOUT_NHC:
	case KERNEL_LAYOUT_NHWC:
	case KERNEL_LAYOUT_GENERIC:
		return 1;
	default:
		return 0;
	}
}

/*
 * Layer 3: how device memory is read, by core type (see yolov5_device_copy).
 * MIDR_EL1 part numbers 0xd03 / 0xd04 / 0xd05 (A53 / A35 / A55) are in-order
 * cores, which read ldp q pairs best; others keep 64-byte ld1 lines in flight.
 */
static void choose_device_loads(void)
{
	const char* const request = getenv("VAISW_NEON_DEVICE_LOADS");

	if (request != NULL && strcmp(request, "pairs") == 0)
	{
		yolov5_device_loads_set(1);
		return;
	}
	if (request != NULL && strcmp(request, "lines") == 0)
	{
		yolov5_device_loads_set(0);
		return;
	}

	unsigned long long midr = 0;
	FILE* const        f    = fopen("/sys/devices/system/cpu/cpu0/regs/identification/midr_el1", "r");
	if (f != NULL)
	{
		if (fscanf(f, "%llx", &midr) != 1)
			midr = 0;
		fclose(f);
	}
	const unsigned part = (unsigned)(midr >> 4) & 0xfffu;
	yolov5_device_loads_set(part == 0xd03 || part == 0xd04 || part == 0xd05);
}

static int yolov5_tail_plugin_init(const char*                      node_dir,
                                   size_t                           batch_size,
                                   const struct kernel_tensor_info* inputs,
                                   size_t                           n_in,
                                   const struct kernel_tensor_info* outputs,
                                   size_t                           n_out,
                                   void**                           ctx_out)
{
	yolov5_tail_cfg_t cfg;
	yolov5_scale_t    scales[MAX_SCALES];
	int               input_idx[MAX_SCALES];
	int               nscales = 0;
	int               err;

	if (n_out != 1)
		return -10;

	if ((err = read_sidecar(node_dir, &cfg, scales, input_idx, &nscales)) != 0)
	{
		fprintf(stderr,
		        "[NEON] yolov5_tail: declined: sidecar %s/%s unreadable or invalid (err %d)\n",
		        node_dir,
		        SIDECAR_NAME,
		        err);
		return -100 + err; /* -101 .. -107, see read_sidecar */
	}

	if ((size_t)nscales != n_in)
		return -12;

	const int     nch              = 5 + cfg.nc;
	const int64_t batch            = batch_size ? (int64_t)batch_size : 1;
	int           seen[MAX_SCALES] = { 0 };

	if (batch > YOLOV5_MAX_BATCH)
		return -22;

	for (int s = 0; s < nscales; s++)
	{
		const int i     = input_idx[s];
		const int cneed = scales[s].na * nch;

		/* The mapping must be a permutation of the node's inputs. */
		if ((size_t)i >= n_in || seen[i])
			return -13;
		seen[i] = 1;

		if ((err = bind_plane(&scales[s].in, &inputs[i], scales[s].grid_h, scales[s].grid_w, cneed, batch))
		    != 0)
		{
			describe_decline(&inputs[i], i, s, scales[s].grid_h, scales[s].grid_w, cneed, batch, err);
			return err;
		}
	}

	struct plugin_ctx* pc = calloc(1, sizeof(*pc));
	if (pc == NULL)
		return -20;

	if ((err = yolov5_tail_init(&pc->tail, &cfg, scales, nscales)) != 0)
	{
		free(pc);
		fprintf(stderr, "[NEON] yolov5_tail: declined: invalid configuration (err %d)\n", -30 + err);
		return -30 + err; /* -31 .. -35, see yolov5_tail_init */
	}

	/* [batch, rows, 5 + nc] FLOAT32: every anchor for the dense contract, the
	 * TopK's max_det after the NMS. */
	const struct kernel_tensor_info* const o    = &outputs[0];
	const size_t                           rows = pc->tail.out_rows;
	err                                         = 0;
	if (o->dtype != KERNEL_DT_FLOAT32)
		err = -17;
	else if (o->ndim != 3 || o->shape[0] != batch || (size_t)o->shape[1] != rows || o->shape[2] != nch)
		err = -18;
	else if (o->size_in_bytes < rows * (size_t)nch * sizeof(float))
		err = -19;
	else if (!output_layout_ok(o->storage_layout))
		err = -23;
	if (err != 0)
	{
		fprintf(
		    stderr,
		    "[NEON] yolov5_tail: declined output (%s), err %d: dtype %d, ndim %d, expected [%lld, %zu, %d] "
		    "FLOAT32, storage layout %d\n",
		    o->name != NULL ? o->name : "?",
		    err,
		    o->dtype,
		    o->ndim,
		    (long long)batch,
		    rows,
		    nch,
		    o->storage_layout);
		free(pc);
		return err;
	}

	memcpy(pc->scales, scales, sizeof(scales));
	memcpy(pc->input_idx, input_idx, sizeof(input_idx));
	pc->nscales    = nscales;
	pc->n_in       = n_in;
	pc->batch_size = (size_t)batch;
	pc->out_bytes  = o->size_in_bytes;
	for (int s = 0; s < nscales; s++)
	{
		/* One image's span in a contiguous batch: the logical size for NHWC read
		 * at its logical width, else what the storage holds. */
		const struct kernel_tensor_info* const in = &inputs[input_idx[s]];
		const yolov5_plane_t* const            p  = &pc->scales[s].in;
		const int                              logical_nhwc =
		    p->input_fmt == YOLOV5_INPUT_NHWC && in->ndim == 4 && p->channels == (int)in->shape[3];
		pc->in_bytes[s] = logical_nhwc ? in->size_in_bytes : in->storage_size_in_bytes;
	}
	choose_device_loads();
	const char* const prof = getenv("VAISW_YOLOV5_PROFILE");
	pc->profiling          = prof != NULL && prof[0] != '\0' && strcmp(prof, "0") != 0;
	pthread_mutex_init(&pc->lock, NULL);

	*ctx_out = pc;
	return 0;
}

static void scratch_free(scratch_t* sc)
{
	if (sc == NULL)
		return;
	yolov5_work_free(&sc->work);
	for (int b = 0; b < YOLOV5_MAX_BATCH; b++)
		yolov5_nms_scratch_free(sc->nms[b]);
	free(sc);
}

static scratch_t* scratch_new(const struct plugin_ctx* pc)
{
	scratch_t* const sc = calloc(1, sizeof(*sc));
	if (sc == NULL)
		return NULL;
	if (yolov5_work_alloc(&sc->work, &pc->tail, pc->scales) != 0)
		goto fail;
	if (pc->tail.cfg.nms_enabled)
		for (size_t b = 0; b < pc->batch_size; b++)
			if ((sc->nms[b] = yolov5_nms_scratch_new(&pc->tail)) == NULL)
				goto fail;
	return sc;
fail:
	scratch_free(sc);
	return NULL;
}

static scratch_t* take_scratch(struct plugin_ctx* pc)
{
	scratch_t* sc = NULL;

	pthread_mutex_lock(&pc->lock);
	if (pc->nidle > 0)
		sc = pc->idle[--pc->nidle];
	pthread_mutex_unlock(&pc->lock);

	return sc != NULL ? sc : scratch_new(pc);
}

static void give_scratch(struct plugin_ctx* pc, scratch_t* sc)
{
	pthread_mutex_lock(&pc->lock);
	if (pc->nidle < SCRATCH_POOL)
	{
		pc->idle[pc->nidle++] = sc;
		sc                    = NULL;
	}
	pthread_mutex_unlock(&pc->lock);

	scratch_free(sc);
}

/* Image b of a tensor: its own buffer when the images are apart, else the
 * b-th along the contiguous batch. */
static inline void* image_at(const struct kernel_tensor_info* t, size_t b, size_t stride)
{
	return t->images != NULL ? t->images[b] : (uint8_t*)t->data + b * stride;
}

static int yolov5_tail_plugin_run(void*                            ctx,
                                  size_t                           batch_size,
                                  const struct kernel_tensor_info* inputs,
                                  size_t                           n_in,
                                  const struct kernel_tensor_info* outputs,
                                  size_t                           n_out)
{
	struct plugin_ctx* pc = (struct plugin_ctx*)ctx;

	if (pc == NULL || n_in != pc->n_in || n_out != 1)
		return -1;
	if (batch_size > pc->batch_size)
		return -2;
	if (batch_size == 0)
		return 0;

	scratch_t* const sc = take_scratch(pc);
	if (sc == NULL)
		return -3;

	/* Every image's scales, image after image; local so runs are re-entrant. */
	yolov5_scale_t scales[YOLOV5_MAX_BATCH * MAX_SCALES];
	float*         image[YOLOV5_MAX_BATCH];

	for (size_t b = 0; b < batch_size; b++)
	{
		yolov5_scale_t* const sb = scales + b * (size_t)pc->nscales;

		memcpy(sb, pc->scales, (size_t)pc->nscales * sizeof(*sb));
		for (int s = 0; s < pc->nscales; s++)
		{
			const struct kernel_tensor_info* const in = &inputs[pc->input_idx[s]];

			sb[s].in.data      = (const int8_t*)image_at(in, b, pc->in_bytes[s]);
			sb[s].in.is_xrt_bo = in->xrt_bo;
		}
		image[b] = (float*)image_at(&outputs[0], b, pc->out_bytes);
	}

	/* All the images in one parallel job per phase. */
	int            err;
	yolov5_prof_t  frame;
	const uint64_t t0 = pc->profiling ? yolov5_now_ns() : 0;
	memset(&frame, 0, sizeof(frame));
	if (pc->tail.cfg.nms_enabled)
		err =
		    yolov5_tail_nms(
		        &pc->tail, scales, (int)batch_size, sc->nms, &sc->work, image, pc->profiling ? &frame : NULL)
		            != 0
		        ? -4
		        : 0;
	else
		err = yolov5_tail_dense(&pc->tail, scales, (int)batch_size, &sc->work, image) != 0 ? -5 : 0;

	if (pc->profiling && err == 0)
	{
		const uint64_t total = yolov5_now_ns() - t0;

		pthread_mutex_lock(&pc->lock);
		pc->prof.screen_ns += frame.screen_ns;
		pc->prof.collect_ns += frame.collect_ns;
		pc->prof.suppress_ns += frame.suppress_ns;
		pc->prof.output_ns += frame.output_ns;
		pc->prof.candidates += frame.candidates;
		pc->prof.total_ns += total;
		pc->prof.images += batch_size;
		pc->prof.calls++;
		pthread_mutex_unlock(&pc->lock);
	}

	give_scratch(pc, sc);
	return err;
}

static void yolov5_tail_plugin_release(void* ctx)
{
	struct plugin_ctx* pc = (struct plugin_ctx*)ctx;

	if (pc == NULL)
		return;
	if (pc->profiling && pc->prof.images > 0)
	{
		const double n = (double)pc->prof.images;
		fprintf(
		    stderr,
		    "[NEON] yolov5_tail profile: %llu images in %llu calls, per image: screen %.3f ms, collect %.3f "
		    "ms, nms %.3f ms, output %.3f ms, total %.3f ms, %.1f candidates\n",
		    (unsigned long long)pc->prof.images,
		    (unsigned long long)pc->prof.calls,
		    (double)pc->prof.screen_ns / n / 1e6,
		    (double)pc->prof.collect_ns / n / 1e6,
		    (double)pc->prof.suppress_ns / n / 1e6,
		    (double)pc->prof.output_ns / n / 1e6,
		    (double)pc->prof.total_ns / n / 1e6,
		    (double)pc->prof.candidates / n);
	}
	for (int i = 0; i < pc->nidle; i++)
		scratch_free(pc->idle[i]);
	pthread_mutex_destroy(&pc->lock);
	free(pc);
}

/*
 * Layer 3 flags, as yolov8_tail measured them on the board: XRT_BO inputs are
 * read in place (every read goes through yolov5_device_copy, 16-byte aligned,
 * lines in flight), every output row is written by the kernel (so outputs go
 * straight to the tensor), and a batch of separate image buffers is one call,
 * one parallel job. -DYOLOV5_TAIL_FLAGS=0 builds with none of them.
 */
#ifndef YOLOV5_TAIL_FLAGS
#define YOLOV5_TAIL_FLAGS                                                                                    \
	(KERNEL_FLAG_XRT_INPUTS_IN_PLACE | KERNEL_FLAG_OUTPUTS_IN_PLACE | KERNEL_FLAG_IMAGES_APART)
#endif

REGISTER_KERNEL(yolov5_tail,
                yolov5_tail_plugin_init,
                yolov5_tail_plugin_run,
                yolov5_tail_plugin_release,
                YOLOV5_TAIL_FLAGS);
