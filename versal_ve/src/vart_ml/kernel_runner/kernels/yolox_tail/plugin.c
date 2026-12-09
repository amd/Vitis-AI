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
 * Entry points of the YOLOX detection-tail kernel (decode + NMS + TopK), so
 * vart_ml_runner evaluates the tail with compiled code instead of ONNX Runtime.
 * A snapshot asks for it by name:
 *
 *   <snapshot>/<node>_call/<node>.onnx        <- what ORT would run
 *   <snapshot>/<node>_call/neon_kernel.json   <- "kernel": "yolox_tail", contract, params
 *
 *   {
 *     "kernel": "yolox_tail", "contract": "yolox_tail_nms",
 *     "params": {
 *       "nc": 80,
 *       "nms": { "iou_threshold": 0.7, "score_threshold": 0.25, "agnostic": 0, "max_det": 300 },
 *       "scales": [ { "grid_h": 80, "grid_w": 80, "stride": 8,  "dequant": 0.03125, "input": 2 },
 *                   { "grid_h": 40, "grid_w": 40, "stride": 16, "dequant": 0.03125, "input": 1 },
 *                   { "grid_h": 20, "grid_w": 20, "stride": 32, "dequant": 0.03125, "input": 0 } ]
 *     }
 *   }
 *
 * "scales" are in output anchor order; "input" names the node input carrying
 * each. A missing or unreadable sidecar, an unknown contract or any tensor that
 * does not match makes init decline the node rather than guess.
 *
 * Environment:
 *   VAISW_NEON_SCORE_THRESHOLD  replaces the NMS score threshold (in (0, 1))
 *   VAISW_YOLOX_PROFILE         prints a phase breakdown when the node is released
 *   VAISW_NEON_DEVICE_LOADS     pairs | lines: how NPU memory is read (default from
 *                               the core type); the output does not depend on it
 *   VAISW_NEON_THREADS          threads of the kernels' pool (default: the online
 *                               cores); the output does not depend on it
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../neon_json.h"
#include "../../kernel_plugin.h"
#include "yolox_tail.h"

#define MAX_SCALES YOLOX_MAX_SCALES
/* NMS scratch kept between runs; more runs at once allocate their own. */
#define SCRATCH_POOL 8

#define SIDECAR_NAME "neon_kernel.json"

/*
 * The contracts this plugin knows. A contract it predates is not here, so init
 * declines the node instead of reading it under the wrong one.
 */
static const struct
{
	const char* name;
	int         nms; /* followed by NMS + TopK(max_det) */
} CONTRACTS[] = {
	{ "yolox_tail", 0 },     /* the decode alone: [n, anchors, 5 + nc] */
	{ "yolox_tail_nms", 1 }, /* decode + NMS + TopK: [n, min(max_det, anchors), 5 + nc] */
};
#define CONTRACT_COUNT ((int)(sizeof(CONTRACTS) / sizeof(CONTRACTS[0])))

struct plugin_ctx
{
	yolox_tail_ctx_t tail;
	yolox_scale_t    scales[MAX_SCALES];
	int              nscales;
	int              input_idx[MAX_SCALES]; /* node input feeding each scale */
	size_t           n_in;
	size_t           batch_size;
	size_t           in_bytes[MAX_SCALES]; /* per image, indexed by scale */
	size_t           out_bytes;            /* per image */

	int             profiling;
	pthread_mutex_t lock; /* guards idle[] and prof */
	yolox_prof_t    prof;

	yolox_nms_scratch_t* idle[SCRATCH_POOL];
	int                  nidle;
};

/*
 * Reads the sidecar. Returns 0, or a distinct negative code:
 *   -1 unreadable, -2 unknown contract / no params, -3 bad nc,
 *   -4 bad nms block, or one present for the dense contract, -5 bad scales
 *   array, -6 bad scale entry.
 */
static int
read_sidecar(const char* node_dir, yolox_tail_cfg_t* cfg, yolox_scale_t* scales, int* input_idx, int* nscales)
{
	char path[4096];
	snprintf(path, sizeof(path), "%s/%s", node_dir, SIDECAR_NAME);

	neon_json_t* const root = neon_json_parse_file(path);
	if (root == NULL)
		return -1;

	int                err      = -2;
	int                contract = -1;
	const char* const  name     = neon_json_get_string(root, "contract");
	const neon_json_t* params   = neon_json_get(root, "params");
	const neon_json_t* arr      = neon_json_get(params, "scales");

	for (int i = 0; name != NULL && i < CONTRACT_COUNT; i++)
		if (strcmp(name, CONTRACTS[i].name) == 0)
			contract = i;
	if (contract < 0 || params == NULL)
		goto out;

	memset(cfg, 0, sizeof(*cfg));

	err = -3;
	if (neon_json_get_int(params, "nc", &cfg->nc) != 0 || cfg->nc <= 0 || 5 + cfg->nc > YOLOX_MAX_CH)
		goto out;

	/* The contract and the parameters have to agree: a dense tail run with an
	 * NMS block, or an NMS tail without one, is declined rather than guessed. */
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
		if (!(cfg->nms.iou_threshold >= 0.0f && cfg->nms.iou_threshold <= 1.0f)
		    || !(cfg->nms.score_threshold >= 0.0f) || cfg->nms.max_det <= 0
		    || (cfg->nms.agnostic != 0 && cfg->nms.agnostic != 1))
			goto out;
	}

	err = -5;
	if (arr == NULL || arr->type != NEON_JSON_ARRAY || arr->count == 0 || arr->count > MAX_SCALES)
		goto out;

	err = -6;
	for (size_t s = 0; s < arr->count; s++)
	{
		const neon_json_t* const js = neon_json_at(arr, s);
		yolox_scale_t* const     sc = &scales[s];

		memset(sc, 0, sizeof(*sc));
		if (neon_json_get_int(js, "grid_h", &sc->grid_h) != 0
		    || neon_json_get_int(js, "grid_w", &sc->grid_w) != 0
		    || neon_json_get_float(js, "stride", &sc->stride) != 0
		    || neon_json_get_float(js, "dequant", &sc->dequant) != 0
		    || neon_json_get_int(js, "input", &input_idx[s]) != 0)
			goto out;
		if (sc->grid_h <= 0 || sc->grid_w <= 0 || !(sc->stride > 0.0f) || !(sc->dequant > 0.0f)
		    || input_idx[s] < 0 || input_idx[s] >= MAX_SCALES)
			goto out;
	}
	*nscales = (int)arr->count;
	err      = 0;

out:
	neon_json_free(root);
	return err;
}

/*
 * VAISW_NEON_SCORE_THRESHOLD replaces the NMS score threshold to try another
 * one without exporting again. The YOLOX score dq(obj) * dq(cls) is what the
 * NMS compares, so the confidence is used as is.
 */
static void override_score_threshold(yolox_tail_cfg_t* cfg)
{
	const char* const request = getenv("VAISW_NEON_SCORE_THRESHOLD");
	char*             end;

	if (request == NULL || request[0] == '\0')
		return;

	if (!cfg->nms_enabled)
	{
		fprintf(stderr,
		        "[NEON] yolox_tail: VAISW_NEON_SCORE_THRESHOLD ignored: this tail has no threshold\n");
		return;
	}

	const float conf = strtof(request, &end);
	if (end == request || *end != '\0' || !(conf > 0.0f && conf < 1.0f))
	{
		fprintf(stderr,
		        "[NEON] VAISW_NEON_SCORE_THRESHOLD=%s ignored: expected a confidence in (0, 1)\n",
		        request);
		return;
	}

	fprintf(stderr,
	        "[NEON] yolox_tail: VAISW_NEON_SCORE_THRESHOLD=%g: NMS score threshold %g instead of %g\n",
	        conf,
	        conf,
	        cfg->nms.score_threshold);
	cfg->nms.score_threshold = conf;
}

/*
 * Checks the physical layout of a scale's input and records it in p. Only
 * layouts read exactly are accepted; anything else declines. `nch` is the
 * channels the kernel reads (5 + nc); a channel-block axis may hold more.
 */
static int set_storage_layout(yolox_plane_t*                   p,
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
	 * (what the VEK280 reports for these heads: 85 maps + 3 ghosts = 88, which
	 * NHWC8 leaves as is). The rows are the same; only the stride between
	 * anchors can differ, and when the storage shape is given it is that
	 * shape's channel count, not the logical one, so it is read from there.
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
			p->input_fmt = YOLOX_INPUT_NHWC;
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
		p->input_fmt = YOLOX_INPUT_NHWC;
		return 0;

	case KERNEL_LAYOUT_NHW16C4WC:
		if (t->storage_ndim != 6 || d[0] != batch || d[1] != grid_h || d[2] != (grid_w + 15) / 16 || d[3] < c4
		    || d[4] != 16 || d[5] != 4)
			return -1;
		p->input_fmt = YOLOX_INPUT_NHW16C4WC;
		break;

	case KERNEL_LAYOUT_NHW16WC4C:
		if (t->storage_ndim != 6 || d[0] != batch || d[1] != grid_h || d[2] != (grid_w + 15) / 16
		    || d[3] != 16 || d[4] < c4 || d[5] != 4)
			return -1;
		p->input_fmt = YOLOX_INPUT_NHW16WC4C;
		break;

	case KERNEL_LAYOUT_NH2HWC4C:
		if (t->storage_ndim != 6 || d[0] != batch || d[1] != (grid_h + 1) / 2 || d[2] != 2 || d[3] < grid_w
		    || d[4] < c4 || d[5] != 4)
			return -1;
		p->input_fmt = YOLOX_INPUT_NH2HWC4C;
		break;

	case KERNEL_LAYOUT_NH2C4HWC:
		if (t->storage_ndim != 6 || d[0] != batch || d[1] != (grid_h + 1) / 2 || d[2] < c4 || d[3] != 2
		    || d[4] < grid_w || d[5] != 4)
			return -1;
		p->input_fmt = YOLOX_INPUT_NH2C4HWC;
		break;

	case KERNEL_LAYOUT_NC4HW4:
	case KERNEL_LAYOUT_NC8HW8:
	{
		const int64_t cb = t->storage_layout == KERNEL_LAYOUT_NC4HW4 ? 4 : 8;

		if (t->storage_ndim != 5 || d[0] != batch || d[1] < (nch + cb - 1) / cb || d[2] != grid_h
		    || d[3] != grid_w || d[4] != cb)
			return -1;
		p->input_fmt = YOLOX_INPUT_NCHWC;
		p->cblock    = (int)cb;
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
static int bind_plane(yolox_plane_t*                   p,
                      const struct kernel_tensor_info* in,
                      int                              grid_h,
                      int                              grid_w,
                      int                              nch,
                      int64_t                          batch)
{
	if (in->dtype != KERNEL_DT_INT8)
		return -14;

	/* The NPU pads channels to its alignment (85 -> 88); the graph slices the
	 * leading ones back out, so the stride is the tensor's own width. */
	p->channels = in->ndim == 4 ? (int)in->shape[3] : nch;

	if (set_storage_layout(p, in, grid_h, grid_w, nch, batch) != 0)
		return -21;

	if (in->ndim == 4)
	{
		if (in->shape[0] != batch || in->shape[1] != grid_h || in->shape[2] != grid_w || in->shape[3] < nch)
			return -16;
		/* NHWC read with the logical width: the logical buffer has to hold it.
		 * (A storage stride was already checked against the storage size.) */
		if (p->input_fmt == YOLOX_INPUT_NHWC && p->channels == (int)in->shape[3]
		    && in->size_in_bytes < (size_t)grid_h * (size_t)grid_w * (size_t)p->channels)
			return -16;
	}
	else if (in->ndim == 5 || in->ndim == 6)
	{
		/* The physical shape exposed directly: it has to be the storage one. */
		if (p->input_fmt == YOLOX_INPUT_NHWC || in->storage_ndim != in->ndim)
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

	fprintf(stderr,
	        "[NEON] yolox_tail: declined input %d (%s) for scale %d (expected %lldx%dx%dx>=%d INT8), err %d: "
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
 * Layer 3: how device memory is read, by core type (yolox_device_copy).
 * MIDR_EL1 part numbers 0xd03 / 0xd04 / 0xd05 (A53 / A35 / A55) are in-order
 * cores, which read ldp q pairs best; others keep 64-byte ld1 lines in flight.
 * VAISW_NEON_DEVICE_LOADS=pairs|lines overrides; the output does not change.
 */
static void choose_device_loads(void)
{
	const char* const request = getenv("VAISW_NEON_DEVICE_LOADS");

	if (request != NULL && strcmp(request, "pairs") == 0)
	{
		yolox_device_loads_set(1);
		return;
	}
	if (request != NULL && strcmp(request, "lines") == 0)
	{
		yolox_device_loads_set(0);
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
	yolox_device_loads_set(part == 0xd03 || part == 0xd04 || part == 0xd05);
}

static int yolox_tail_plugin_init(const char*                      node_dir,
                                  size_t                           batch_size,
                                  const struct kernel_tensor_info* inputs,
                                  size_t                           n_in,
                                  const struct kernel_tensor_info* outputs,
                                  size_t                           n_out,
                                  void**                           ctx_out)
{
	yolox_tail_cfg_t cfg;
	yolox_scale_t    scales[MAX_SCALES];
	int              input_idx[MAX_SCALES];
	int              nscales = 0;
	int              err;

	if (n_out != 1)
		return -10;

	if ((err = read_sidecar(node_dir, &cfg, scales, input_idx, &nscales)) != 0)
		return -100 + err; /* -101 .. -106, see read_sidecar */
	override_score_threshold(&cfg);

	if ((size_t)nscales != n_in)
		return -12;

	const int     nch              = 5 + cfg.nc;
	const int64_t batch            = batch_size ? (int64_t)batch_size : 1;
	int           seen[MAX_SCALES] = { 0 };
	size_t        na               = 0;

	if (batch > YOLOX_MAX_BATCH)
		return -22;

	for (int s = 0; s < nscales; s++)
	{
		const int i = input_idx[s];

		/* The mapping must be a permutation of the node's inputs. */
		if ((size_t)i >= n_in || seen[i])
			return -13;
		seen[i] = 1;

		if ((err = bind_plane(&scales[s].in, &inputs[i], scales[s].grid_h, scales[s].grid_w, nch, batch))
		    != 0)
		{
			describe_decline(&inputs[i], i, s, scales[s].grid_h, scales[s].grid_w, nch, batch, err);
			return err;
		}

		na += (size_t)scales[s].grid_h * (size_t)scales[s].grid_w;
	}

	/* [batch, rows, 5 + nc] FLOAT32: every anchor for the dense contract, the
	 * TopK's min(max_det, anchors) after the NMS. */
	const struct kernel_tensor_info* const o = &outputs[0];
	const size_t rows = cfg.nms_enabled && (size_t)cfg.nms.max_det < na ? (size_t)cfg.nms.max_det : na;

	if (o->dtype != KERNEL_DT_FLOAT32)
		return -17;
	if (o->ndim != 3 || o->shape[0] != batch || (size_t)o->shape[1] != rows || o->shape[2] != nch)
		return -18;
	if (o->size_in_bytes < rows * (size_t)nch * sizeof(float))
		return -19;
	if (!output_layout_ok(o->storage_layout))
		return -23;

	struct plugin_ctx* pc = calloc(1, sizeof(*pc));
	if (pc == NULL)
		return -20;

	if ((err = yolox_tail_init(&pc->tail, &cfg, scales, nscales)) != 0)
	{
		free(pc);
		return -30 + err; /* -31 .. -35, see yolox_tail_init */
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
		 * at its logical width (as yolov8_tail), else what the storage holds. */
		const struct kernel_tensor_info* const in = &inputs[input_idx[s]];
		const yolox_plane_t* const             p  = &pc->scales[s].in;
		const int                              logical_nhwc =
		    p->input_fmt == YOLOX_INPUT_NHWC && in->ndim == 4 && p->channels == (int)in->shape[3];
		pc->in_bytes[s] = logical_nhwc ? in->size_in_bytes : in->storage_size_in_bytes;
	}

	const char* const prof = getenv("VAISW_YOLOX_PROFILE");
	pc->profiling          = prof != NULL && prof[0] != '\0' && strcmp(prof, "0") != 0;
	pthread_mutex_init(&pc->lock, NULL);
	choose_device_loads();

	*ctx_out = pc;
	return 0;
}

static yolox_nms_scratch_t* take_scratch(struct plugin_ctx* pc)
{
	yolox_nms_scratch_t* sc = NULL;

	pthread_mutex_lock(&pc->lock);
	if (pc->nidle > 0)
		sc = pc->idle[--pc->nidle];
	pthread_mutex_unlock(&pc->lock);

	return sc != NULL ? sc : yolox_nms_scratch_new(pc->scales, pc->nscales);
}

static void give_scratch(struct plugin_ctx* pc, yolox_nms_scratch_t* sc)
{
	pthread_mutex_lock(&pc->lock);
	if (pc->nidle < SCRATCH_POOL)
	{
		pc->idle[pc->nidle++] = sc;
		sc                    = NULL;
	}
	pthread_mutex_unlock(&pc->lock);

	yolox_nms_scratch_free(sc);
}

/* Image b of a tensor: its own buffer when the images are apart, else the
 * b-th along the contiguous batch. */
static inline void* image_at(const struct kernel_tensor_info* t, size_t b, size_t stride)
{
	return t->images != NULL ? t->images[b] : (uint8_t*)t->data + b * stride;
}

static int yolox_tail_plugin_run(void*                            ctx,
                                 size_t                           batch_size,
                                 const struct kernel_tensor_info* inputs,
                                 size_t                           n_in,
                                 const struct kernel_tensor_info* outputs,
                                 size_t                           n_out)
{
	struct plugin_ctx* pc = (struct plugin_ctx*)ctx;

	if (n_in != pc->n_in || n_out != 1)
		return -1;
	if (batch_size > pc->batch_size || batch_size > YOLOX_MAX_BATCH)
		return -2;
	if (batch_size == 0)
		return 0;

	const uint64_t t0 = pc->profiling ? yolox_now_ns() : 0;

	/* Every image's scales, image after image; local so runs are re-entrant. */
	yolox_scale_t        scales[YOLOX_MAX_BATCH * MAX_SCALES];
	float*               image[YOLOX_MAX_BATCH];
	yolox_nms_scratch_t* sc[YOLOX_MAX_BATCH];

	for (size_t b = 0; b < batch_size; b++)
	{
		yolox_scale_t* const sb = scales + b * (size_t)pc->nscales;

		memcpy(sb, pc->scales, (size_t)pc->nscales * sizeof(*sb));
		for (int s = 0; s < pc->nscales; s++)
		{
			const struct kernel_tensor_info* const in = &inputs[pc->input_idx[s]];

			sb[s].in.data      = (const int8_t*)image_at(in, b, pc->in_bytes[s]);
			sb[s].in.is_xrt_bo = in->xrt_bo;
		}
		image[b] = (float*)image_at(&outputs[0], b, pc->out_bytes);
	}

	int          err = 0;
	yolox_prof_t frame;
	memset(&frame, 0, sizeof(frame));

	if (!pc->tail.cfg.nms_enabled)
	{
		/* Dense contract: no candidates, no scratch. */
		err = yolox_tail_dense(&pc->tail, scales, pc->nscales, (int)batch_size, image) != 0 ? -5 : 0;
		frame.decode_ns = pc->profiling ? yolox_now_ns() - t0 : 0;
		frame.images    = batch_size;
	}
	else
	{
		int got = 0;
		for (; got < (int)batch_size; got++)
			if ((sc[got] = take_scratch(pc)) == NULL)
			{
				err = -3;
				break;
			}

		if (err == 0
		    && yolox_tail_nms(
		           &pc->tail, scales, pc->nscales, (int)batch_size, sc, image, pc->profiling ? &frame : NULL)
		           != 0)
			err = -4;

		while (got > 0)
			give_scratch(pc, sc[--got]);
	}

	if (pc->profiling && err == 0)
	{
		const uint64_t total = yolox_now_ns() - t0;

		pthread_mutex_lock(&pc->lock);
		pc->prof.decode_ns += frame.decode_ns;
		pc->prof.prepare_ns += frame.prepare_ns;
		pc->prof.suppress_ns += frame.suppress_ns;
		pc->prof.nms_ns += frame.nms_ns;
		pc->prof.total_ns += total;
		pc->prof.candidates += frame.candidates;
		pc->prof.images += frame.images;
		pc->prof.calls++;
		pthread_mutex_unlock(&pc->lock);
	}

	return err;
}

static void yolox_tail_plugin_release(void* ctx)
{
	struct plugin_ctx* pc = (struct plugin_ctx*)ctx;

	if (pc == NULL)
		return;

	if (pc->profiling && pc->prof.images > 0)
	{
		const double n = (double)pc->prof.images;
		fprintf(stderr,
		        "[NEON] yolox-tail profile: %llu images in %llu calls, per image: decode %.3f ms, prepare "
		        "%.3f ms, nms %.3f ms, topk+out %.3f ms, total %.3f ms, %.1f candidates\n",
		        (unsigned long long)pc->prof.images,
		        (unsigned long long)pc->prof.calls,
		        (double)pc->prof.decode_ns / n / 1e6,
		        (double)pc->prof.prepare_ns / n / 1e6,
		        (double)pc->prof.suppress_ns / n / 1e6,
		        (double)pc->prof.nms_ns / n / 1e6,
		        (double)pc->prof.total_ns / n / 1e6,
		        (double)pc->prof.candidates / n);
	}

	for (int i = 0; i < pc->nidle; i++)
		yolox_nms_scratch_free(pc->idle[i]);
	pthread_mutex_destroy(&pc->lock);
	free(pc);
}

/*
 * Layer 3 flags, as yolov8_tail measured them on the board: XRT_BO inputs are
 * read in place (every tile, row or blocked, is staged through cached memory
 * with aligned device loads, decode.c), every output row is written by the
 * kernel (so outputs go straight to the tensor), and a batch of separate image
 * buffers is one call, one job for the pool. -DYOLOX_TAIL_FLAGS=0 builds with
 * none of them.
 */
#ifndef YOLOX_TAIL_FLAGS
#define YOLOX_TAIL_FLAGS                                                                                     \
	(KERNEL_FLAG_XRT_INPUTS_IN_PLACE | KERNEL_FLAG_OUTPUTS_IN_PLACE | KERNEL_FLAG_IMAGES_APART)
#endif

REGISTER_KERNEL(yolox_tail,
                yolox_tail_plugin_init,
                yolox_tail_plugin_run,
                yolox_tail_plugin_release,
                YOLOX_TAIL_FLAGS);
