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
 * Entry points of the YOLOv8 detection-tail NEON kernel.
 *
 * Implements the kernel contract described in kernel_plugin.h so vart_ml_runner
 * can evaluate the tail subgraph with compiled code instead of ONNX Runtime.
 * Built into libkernel_runner.so; a snapshot only asks for it by name:
 *
 *   <snapshot>/<node>_call/<node>.onnx        <- what ORT would run
 *   <snapshot>/<node>_call/neon_kernel.json   <- which kernel, and its parameters
 *
 * The runtime reads "kernel" out of the sidecar to pick this plugin; the
 * plugin reads "contract" and "params". The parameters include the per-tensor
 * dequantisation scales, which are model specific and cannot be recovered from
 * the tensor descriptors alone, so a missing or unreadable sidecar makes the
 * plugin decline the node rather than guess: a wrong scale would silently
 * shift every box and score instead of failing loudly.
 *
 * A tail whose score threshold has been moved above the head is a different
 * contract -- most of its output is zero -- and is named as one, as is a tail
 * whose two branches were never joined on the NPU and so arrive as two tensors
 * a scale. Every contract this kernel knows is listed below, and a board whose
 * kernel predates one of them does not find it there and so declines a node it
 * would otherwise run with the threshold ignored or the inputs misread. That is
 * what keeps an installed kernel safe against a newer snapshot: the runtime
 * refuses the node instead of returning wrong detections.
 */

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../neon_json.h"
#include "../../kernel_plugin.h"
#include "yolov8_tail.h"

#define MAX_SCALES YOLOV8_MAX_SCALES
/* A scale takes two node inputs when its branches were never joined. */
#define MAX_INPUTS (2 * MAX_SCALES)
/* NMS scratch kept between runs; more runs at once allocate their own. */
#define SCRATCH_POOL 8

/* What the sidecar says about wiring, beyond what the kernel itself takes. */
struct cfg_wiring
{
	int box_idx[MAX_SCALES]; /* node input carrying each scale's box logits */
	int cls_idx[MAX_SCALES]; /* and its class logits; the same one when joined */
	int split;               /* whether those are two tensors or one */
};

struct plugin_ctx
{
	yolov8_tail_ctx_t tail;
	yolov8_scale_t    scales[MAX_SCALES];
	int               nscales;
	size_t            n_in;
	/* Which node input feeds each plane of each scale. The export lists the
	 * node's inputs coarsest-grid-first while the output concatenates anchors
	 * finest-first, so the two orders are reversed and the mapping has to be
	 * explicit. */
	struct cfg_wiring wiring;
	size_t            batch_size;
	size_t            box_bytes[MAX_SCALES]; /* per batch element, indexed by scale */
	size_t            cls_bytes[MAX_SCALES];
	size_t            out_bytes; /* per batch element */
	/* Set from VAISW_NEON_PROFILE at init, so the run path only tests a flag
	 * it has already loaded. Totals are reported when the node is released. */
	int                 profiling;
	yolov8_prof_total_t prof;
	/* The NMS scratch of runs that have finished, for the next ones to take:
	 * the runtime can have several inferences in run() at once. */
	pthread_mutex_t       scratch_lock;
	yolov8_nms_scratch_t* idle[SCRATCH_POOL];
	int                   nidle;
};

/*
 * The contracts this plugin knows. The contract says how the node's inputs
 * and output are to be read; the parameters say with which values. A contract
 * this plugin predates is not in this table, so init declines the node
 * instead of reading it under the wrong one.
 */
static const struct
{
	const char* name;
	int         score_select; /* the head decodes only what a threshold kept */
	int         split;        /* box and class logits arrive as separate tensors */
	int         nms;          /* followed by an NMS keeping at most max_det anchors */
} CONTRACTS[] = {
	{ "yolov8_tail", 0, 0, 0 },       { "yolov8_tail_score_select", 1, 0, 0 },
	{ "yolov8_tail_split", 0, 1, 0 }, { "yolov8_tail_split_score_select", 1, 1, 0 },
	{ "yolov8_tail_nms", 0, 0, 1 },   { "yolov8_tail_split_nms", 0, 1, 1 },
};
#define CONTRACT_COUNT ((int)(sizeof(CONTRACTS) / sizeof(CONTRACTS[0])))

#define SIDECAR_NAME "neon_kernel.json"

/*
 * Reads one detection scale. `split` says which of the two forms it takes:
 *
 *   { "grid_h", "grid_w", "stride", "dequant", "input" }
 *
 * when the two branches reach the CPU joined in one tensor, and
 *
 *   { "grid_h", "grid_w", "stride", "box_dequant", "box_input",
 *                                   "cls_dequant", "cls_input" }
 *
 * when they arrive as a tensor each. The contract picks the form, so a scale
 * written for the other one is missing keys rather than read half right.
 */
static int read_scale(const neon_json_t* js, int split, yolov8_scale_t* sc, int* bi, int* ci)
{
	float bdq, cdq;

	memset(sc, 0, sizeof(*sc));
	if (neon_json_get_int(js, "grid_h", &sc->grid_h) != 0 || neon_json_get_int(js, "grid_w", &sc->grid_w) != 0
	    || neon_json_get_float(js, "stride", &sc->stride) != 0)
		return -1;

	if (split)
	{
		if (neon_json_get_float(js, "box_dequant", &bdq) != 0 || neon_json_get_int(js, "box_input", bi) != 0
		    || neon_json_get_float(js, "cls_dequant", &cdq) != 0
		    || neon_json_get_int(js, "cls_input", ci) != 0)
			return -1;
	}
	else
	{
		if (neon_json_get_float(js, "dequant", &bdq) != 0 || neon_json_get_int(js, "input", bi) != 0)
			return -1;
		cdq = bdq;
		*ci = *bi;
	}

	if (*bi < 0 || *bi >= MAX_INPUTS || *ci < 0 || *ci >= MAX_INPUTS)
		return -1;

	sc->box.in_scale = bdq;
	sc->cls.in_scale = cdq;
	return 0;
}

/*
 * Reads the node's sidecar. Returns 0 on success. Its "params" are nc,
 * reg_max, score_threshold for the contracts that select on one, and
 * "scales": one per detection scale, in anchor order, that is the order the
 * scales are concatenated into the output.
 */
static int read_sidecar(const char*        node_dir,
                        yolov8_tail_cfg_t* cfg,
                        yolov8_scale_t*    scales,
                        struct cfg_wiring* wiring,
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
	const neon_json_t* params   = neon_json_get(root, "params");
	const neon_json_t* arr      = neon_json_get(params, "scales");

	for (int i = 0; name != NULL && i < CONTRACT_COUNT; i++)
		if (strcmp(name, CONTRACTS[i].name) == 0)
			contract = i;
	if (contract < 0 || params == NULL)
		goto out;

	memset(cfg, 0, sizeof(*cfg));
	cfg->box_fmt  = YOLOV8_BOX_XYWH;
	wiring->split = CONTRACTS[contract].split;
	*nscales      = 0;

	err = -3;
	if (neon_json_get_int(params, "nc", &cfg->nc) != 0
	    || neon_json_get_int(params, "reg_max", &cfg->reg_max) != 0 || cfg->nc <= 0 || cfg->reg_max <= 0)
		goto out;

	/* The contract and the parameters have to agree: a selected-on tail run
	 * without its threshold would return every anchor it rejects, and a plain
	 * tail run with one would drop anchors nothing asked it to. */
	err = -4;
	if (CONTRACTS[contract].score_select)
	{
		if (neon_json_get_float(params, "score_threshold", &cfg->score_threshold) != 0)
			goto out;
		cfg->score_select = 1;
	}
	else if (neon_json_get(params, "score_threshold") != NULL)
		goto out;

	/*
	 * "nms": { "iou_threshold", "score_threshold", "agnostic", "max_det" },
	 * the NMS score threshold being on the sigmoid, unlike the one above. The
	 * kernel screens the anchors with it before decoding them; a negative one
	 * would make candidates of every anchor, so it is declined.
	 */
	{
		const neon_json_t* const nms = neon_json_get(params, "nms");

		if (CONTRACTS[contract].nms)
		{
			if (nms == NULL || neon_json_get_float(nms, "iou_threshold", &cfg->nms.iou_threshold) != 0
			    || neon_json_get_float(nms, "score_threshold", &cfg->nms.score_threshold) != 0
			    || neon_json_get_int(nms, "agnostic", &cfg->nms.agnostic) != 0
			    || neon_json_get_int(nms, "max_det", &cfg->nms.max_det) != 0
			    || !(cfg->nms.score_threshold >= 0.0f) || cfg->nms.max_det <= 0)
				goto out;
			cfg->nms.enabled = 1;
		}
		else if (nms != NULL)
			goto out;
	}

	err = -5;
	if (arr == NULL || arr->type != NEON_JSON_ARRAY || arr->count == 0 || arr->count > MAX_SCALES)
		goto out;

	for (size_t s = 0; s < arr->count; s++)
	{
		if (read_scale(
		        neon_json_at(arr, s), wiring->split, &scales[s], &wiring->box_idx[s], &wiring->cls_idx[s])
		    != 0)
			goto out;
	}
	*nscales = (int)arr->count;
	err      = 0;

out:
	neon_json_free(root);
	return err;
}

/*
 * VAISW_NEON_SCORE_THRESHOLD replaces the threshold of a thresholded tail, or
 * the score threshold of its NMS, to try another one without exporting the
 * snapshot again. It is a confidence in (0, 1), the value the class scores are
 * read as and the NMS compares, whereas the sidecar holds what a thresholded
 * graph compares, before the sigmoid; it is converted to that here. A dense
 * tail is left alone: it has no threshold, and its output is every anchor
 * whatever the variable says.
 */
static void override_score_threshold(yolov8_tail_cfg_t* cfg)
{
	const char* const request = getenv("VAISW_NEON_SCORE_THRESHOLD");
	char*             end;

	if (request == NULL || request[0] == '\0')
		return;

	if (!cfg->score_select && !cfg->nms.enabled)
	{
		fprintf(stderr, "[NEON] VAISW_NEON_SCORE_THRESHOLD ignored: this tail has no threshold\n");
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

	if (cfg->nms.enabled)
	{
		fprintf(stderr,
		        "[NEON] VAISW_NEON_SCORE_THRESHOLD=%g: NMS score threshold %g instead of %g\n",
		        conf,
		        conf,
		        cfg->nms.score_threshold);
		cfg->nms.score_threshold = conf;
	}
	if (cfg->score_select)
	{
		const float logit = logf(conf / (1.0f - conf));
		fprintf(stderr,
		        "[NEON] VAISW_NEON_SCORE_THRESHOLD=%g: class logit threshold %g instead of %g\n",
		        conf,
		        logit,
		        cfg->score_threshold);
		cfg->score_threshold = logit;
	}
}

/*
 * `batch` is the images a call carries, which is the leading dimension of every
 * descriptor here. Only the grid and the channels are ever blocked, so each
 * image stays a buffer of its own and the batch stays outermost; that is what
 * lets run() step from one image to the next by a fixed stride.
 */
static int set_storage_layout(yolov8_plane_t*                  p,
                              const struct kernel_tensor_info* tensor,
                              int                              grid_h,
                              int                              grid_w,
                              int64_t                          batch)
{
	const int64_t* d  = tensor->storage_shape;
	const int64_t  c4 = (p->channels + 3) / 4;

	memset(p->storage_shape, 0, sizeof(p->storage_shape));
	p->cblock = 0;

	switch (tensor->storage_layout)
	{
	case KERNEL_LAYOUT_NHWC:
	case KERNEL_LAYOUT_NHWC8:
	case KERNEL_LAYOUT_UNKNOWN:
		if (tensor->storage_size_in_bytes < tensor->size_in_bytes)
			return -1;
		p->input_fmt = YOLOV8_INPUT_NHWC;
		return 0;

	case KERNEL_LAYOUT_NHW16C4WC:
		if (tensor->storage_ndim != 6 || d[0] != batch || d[1] != grid_h || d[2] != (grid_w + 15) / 16
		    || d[3] != c4 || d[4] != 16 || d[5] != 4)
			return -1;
		p->input_fmt = YOLOV8_INPUT_NHW16C4WC;
		break;

	case KERNEL_LAYOUT_NHW16WC4C:
		if (tensor->storage_ndim != 6 || d[0] != batch || d[1] != grid_h || d[2] != (grid_w + 15) / 16
		    || d[3] != 16 || d[4] != c4 || d[5] != 4)
			return -1;
		p->input_fmt = YOLOV8_INPUT_NHW16WC4C;
		break;

	case KERNEL_LAYOUT_NH2HWC4C:
		if (tensor->storage_ndim != 6 || d[0] != batch || d[1] != (grid_h + 1) / 2 || d[2] != 2
		    || d[3] < grid_w || d[4] != c4 || d[5] != 4)
			return -1;
		p->input_fmt = YOLOV8_INPUT_NH2HWC4C;
		break;

	case KERNEL_LAYOUT_NH2C4HWC:
		if (tensor->storage_ndim != 6 || d[0] != batch || d[1] != (grid_h + 1) / 2 || d[2] != c4 || d[3] != 2
		    || d[4] < grid_w || d[5] != 4)
			return -1;
		p->input_fmt = YOLOV8_INPUT_NH2C4HWC;
		break;

	/*
	 * [N,C/c,H,W,c], what runOptimization.ddrShape=N_C_H_W_c produces on
	 * AIE-ML v1c. The block is named by the layout rather than read from the
	 * descriptor, so a shape that does not divide the way the name says is
	 * declined instead of being read with the wrong stride.
	 */
	case KERNEL_LAYOUT_NC4HW4:
	case KERNEL_LAYOUT_NC8HW8:
	{
		const int64_t cb = tensor->storage_layout == KERNEL_LAYOUT_NC4HW4 ? 4 : 8;

		if (tensor->storage_ndim != 5 || d[0] != batch || d[1] != (p->channels + cb - 1) / cb
		    || d[2] != grid_h || d[3] != grid_w || d[4] != cb)
			return -1;
		p->input_fmt = YOLOV8_INPUT_NCHWC;
		p->cblock    = (int)cb;
		break;
	}

	default:
		return -1;
	}

	/* The count skips the batch because the size it is checked against is one
	 * image's, the runtime reporting sizes per image and shapes for the call. */
	size_t storage_elems = 1;
	for (int i = 0; i < tensor->storage_ndim; i++)
	{
		if (d[i] <= 0)
			return -1;
		p->storage_shape[i] = d[i];
		if (i > 0)
			storage_elems *= (size_t)d[i];
	}
	return tensor->storage_size_in_bytes >= storage_elems ? 0 : -1;
}

/*
 * Points a plane at the node input the sidecar says carries it, having checked
 * that input really is the tensor described. `channels` is the width of the
 * input and `base` where the plane's own run of channels starts inside it.
 */
static int bind_plane(yolov8_plane_t*                  p,
                      const struct kernel_tensor_info* in,
                      int                              grid_h,
                      int                              grid_w,
                      int                              channels,
                      int                              base,
                      int64_t                          batch)
{
	if (in->dtype != KERNEL_DT_INT8)
		return -14;

	p->channels = channels;
	p->base     = base;

	if (set_storage_layout(p, in, grid_h, grid_w, batch) != 0)
		return -21;

	if (in->ndim == 4)
	{
		/* Logical NHWC descriptor with either NHWC or blocked physical storage. */
		if (in->shape[0] != batch || in->shape[1] != grid_h || in->shape[2] != grid_w
		    || in->shape[3] < channels)
			return -16;

		/*
		 * The NPU pads the channels of an NHWC tensor to its alignment, and
		 * the graph slices the leading ones back out: 4*reg_max + nc = 66 for
		 * two classes arrives as 72. The plane's runs stay where they are and
		 * only the stride between anchors widens.
		 */
		if (in->shape[3] != channels)
		{
			if (p->input_fmt != YOLOV8_INPUT_NHWC
			    || in->size_in_bytes < (size_t)(grid_h * grid_w) * (size_t)in->shape[3])
				return -16;
			p->channels = (int)in->shape[3];
		}
	}
	else if (in->ndim == 5 || in->ndim == 6)
	{
		/*
		 * Some exports expose the physical shape directly to the CPU kernel node
		 * instead of a logical NHWC one: six dimensions for Ultrascale/AIE1
		 * DDR64, five for v1c's N_C_H_W_c. set_storage_layout() validated its
		 * grid and channel dimensions above; also require the logical and
		 * physical descriptors to identify the same buffer.
		 */
		if (p->input_fmt == YOLOV8_INPUT_NHWC || in->storage_ndim != in->ndim)
			return -15;
		for (int d = 0; d < in->ndim; d++)
			if (in->shape[d] != in->storage_shape[d])
				return -16;
	}
	else
		return -15;

	return 0;
}

/* Takes a node input for a plane, refusing one already spoken for. */
static int claim(int* seen, int idx, size_t n_in)
{
	if (idx < 0 || (size_t)idx >= n_in || seen[idx])
		return -1;
	seen[idx] = 1;
	return 0;
}

/* How far apart one image's copies of a plane sit in the staging buffer. */
static size_t plane_stride(const yolov8_plane_t* p, const struct kernel_tensor_info* in)
{
	return p->input_fmt == YOLOV8_INPUT_NHWC ? in->size_in_bytes : in->storage_size_in_bytes;
}

static int yolov8_tail_plugin_init(const char*                      node_dir,
                                   size_t                           batch_size,
                                   const struct kernel_tensor_info* inputs,
                                   size_t                           n_in,
                                   const struct kernel_tensor_info* outputs,
                                   size_t                           n_out,
                                   void**                           ctx_out)
{
	yolov8_tail_cfg_t cfg;
	yolov8_scale_t    scales[MAX_SCALES];
	struct cfg_wiring wiring;
	int               nscales = 0;

	if (n_out != 1)
		return -10;

	int err = read_sidecar(node_dir, &cfg, scales, &wiring, &nscales);
	if (err != 0)
	{
		if (err == -2)
			return -90; // Make sure to not overlap error code with the ones already in use.
		return -11;
	}
	override_score_threshold(&cfg);

	/* Two tensors per scale when the branches were never joined, one when they
	 * were. */
	if ((size_t)(wiring.split ? 2 * nscales : nscales) != n_in)
		return -12;

	/* Every assumption the kernel makes is checked here, so that a graph this
	 * plugin was not generated for is declined instead of misbehaving. */
	const int nbox_ch          = 4 * cfg.reg_max;
	const int nchan            = nbox_ch + cfg.nc;
	size_t    na               = 0;
	int       seen[MAX_INPUTS] = { 0 };

	/*
	 * The images a call carries, which run() walks one at a time. The runtime
	 * says how many and the descriptors say so again in their leading
	 * dimension; both are required to agree, since a stride taken from one and
	 * a count from the other would read past the buffers if they did not.
	 */
	const int64_t batch = batch_size ? (int64_t)batch_size : 1;

	for (int s = 0; s < nscales; s++)
	{
		yolov8_scale_t* const sc = &scales[s];
		const int             bi = wiring.box_idx[s];
		const int             ci = wiring.cls_idx[s];
		int                   err;

		if (claim(seen, bi, n_in) != 0)
			return -13; /* mapping must be a permutation of the node's inputs */

		if (wiring.split)
		{
			if (claim(seen, ci, n_in) != 0)
				return -13;

			err = bind_plane(&sc->box, &inputs[bi], sc->grid_h, sc->grid_w, nbox_ch, 0, batch);
			if (err == 0)
				err = bind_plane(&sc->cls, &inputs[ci], sc->grid_h, sc->grid_w, cfg.nc, 0, batch);
		}
		else
		{
			err = bind_plane(&sc->box, &inputs[bi], sc->grid_h, sc->grid_w, nchan, 0, batch);
			if (err == 0)
			{
				/* One tensor read twice: same buffer, same layout, the class
				 * logits starting where the box ones end. */
				sc->cls      = sc->box;
				sc->cls.base = nbox_ch;
			}
		}

		if (err != 0)
			return err;

		na += (size_t)sc->grid_h * (size_t)sc->grid_w;
	}

	if (outputs[0].dtype != KERNEL_DT_FLOAT32)
		return -17;
	/* After an NMS the anchor axis holds max_det of them, or all if fewer. */
	const size_t cols = cfg.nms.enabled && (size_t)cfg.nms.max_det < na ? (size_t)cfg.nms.max_det : na;
	if (outputs[0].ndim != 3 || outputs[0].shape[0] != batch || outputs[0].shape[1] != 4 + cfg.nc
	    || (size_t)outputs[0].shape[2] != cols)
		return -18;
	if (outputs[0].size_in_bytes < cols * (size_t)(4 + cfg.nc) * sizeof(float))
		return -18;

	struct plugin_ctx* pc = calloc(1, sizeof(*pc));
	if (pc == NULL)
		return -19;

	if (yolov8_tail_init(&pc->tail, &cfg, scales, nscales) != 0)
	{
		free(pc);
		return -20;
	}

	memcpy(pc->scales, scales, sizeof(scales));
	pc->wiring     = wiring;
	pc->nscales    = nscales;
	pc->n_in       = n_in;
	pc->batch_size = (size_t)batch;
	pc->profiling  = yolov8_prof_enabled();
	pc->out_bytes  = outputs[0].size_in_bytes;
	for (int s = 0; s < nscales; s++)
	{
		pc->box_bytes[s] = plane_stride(&pc->scales[s].box, &inputs[wiring.box_idx[s]]);
		pc->cls_bytes[s] = plane_stride(&pc->scales[s].cls, &inputs[wiring.cls_idx[s]]);
	}
	pthread_mutex_init(&pc->scratch_lock, NULL);

	*ctx_out = pc;
	return 0;
}

static yolov8_nms_scratch_t* take_scratch(struct plugin_ctx* pc)
{
	yolov8_nms_scratch_t* sc = NULL;

	pthread_mutex_lock(&pc->scratch_lock);
	if (pc->nidle > 0)
		sc = pc->idle[--pc->nidle];
	pthread_mutex_unlock(&pc->scratch_lock);

	return sc != NULL ? sc : yolov8_nms_scratch_new(pc->scales, pc->nscales);
}

static void give_scratch(struct plugin_ctx* pc, yolov8_nms_scratch_t* sc)
{
	pthread_mutex_lock(&pc->scratch_lock);
	if (pc->nidle < SCRATCH_POOL)
	{
		pc->idle[pc->nidle++] = sc;
		sc                    = NULL;
	}
	pthread_mutex_unlock(&pc->scratch_lock);

	yolov8_nms_scratch_free(sc);
}

/* The images of a call through the NMS tail, as one job. Profiled only as a
 * whole, its time being in the suppression rather than in the phases a tile
 * reports. */
static int run_nms(struct plugin_ctx* pc, const yolov8_scale_t* scales, int nimg, float* const* image)
{
	yolov8_nms_scratch_t* sc[YOLOV8_MAX_BATCH];
	int                   err = 0;
	int                   got = 0;

	for (; got < nimg; got++)
		if ((sc[got] = take_scratch(pc)) == NULL)
		{
			err = -2;
			break;
		}

	if (err == 0)
	{
		const uint64_t t0 = pc->profiling ? yolov8_prof_now_ns() : 0;

		err = yolov8_tail_nms(&pc->tail, scales, pc->nscales, nimg, sc, image) != 0 ? -3 : 0;

		if (pc->profiling)
		{
			yolov8_prof_t frame;

			memset(&frame, 0, sizeof(frame));
			yolov8_prof_merge(&pc->prof, &frame, yolov8_prof_now_ns() - t0);
		}
	}

	while (got > 0)
		give_scratch(pc, sc[--got]);
	return err;
}

/* Image b of a tensor: its own buffer when the images are apart, else the
 * b-th one along the contiguous batch. */
static inline void* image_at(const struct kernel_tensor_info* t, size_t b, size_t stride)
{
	return t->images != NULL ? t->images[b] : (uint8_t*)t->data + b * stride;
}

static int yolov8_tail_plugin_run(void*                            ctx,
                                  size_t                           batch_size,
                                  const struct kernel_tensor_info* inputs,
                                  size_t                           n_in,
                                  const struct kernel_tensor_info* outputs,
                                  size_t                           n_out)
{
	struct plugin_ctx* pc = (struct plugin_ctx*)ctx;

	if (n_in != pc->n_in || n_out != 1)
		return -1;
	/* An incomplete batch walks only the images it carries; never more than
	 * the strides and scratch were set up for. */
	if (batch_size > pc->batch_size || batch_size > YOLOV8_MAX_BATCH)
		return -2;
	if (batch_size == 0)
		return 0;

	/* Every image's scales, image after image; a local copy keeps this
	 * re-entrant across the pool. */
	yolov8_scale_t scales[YOLOV8_MAX_BATCH * MAX_SCALES];
	float*         image[YOLOV8_MAX_BATCH];

	for (size_t b = 0; b < batch_size; b++)
	{
		yolov8_scale_t* const sb = scales + b * (size_t)pc->nscales;

		memcpy(sb, pc->scales, (size_t)pc->nscales * sizeof(*sb));
		for (int s = 0; s < pc->nscales; s++)
		{
			const struct kernel_tensor_info* const bi = &inputs[pc->wiring.box_idx[s]];
			const struct kernel_tensor_info* const ci = &inputs[pc->wiring.cls_idx[s]];

			sb[s].box.data      = (const int8_t*)image_at(bi, b, pc->box_bytes[s]);
			sb[s].cls.data      = (const int8_t*)image_at(ci, b, pc->cls_bytes[s]);
			sb[s].box.is_xrt_bo = bi->xrt_bo;
			sb[s].cls.is_xrt_bo = bi->xrt_bo;
		}
		image[b] = (float*)image_at(&outputs[0], b, pc->out_bytes);
	}

	if (pc->tail.cfg.nms.enabled)
		return run_nms(pc, scales, (int)batch_size, image);

	if (!pc->profiling)
		return yolov8_tail_neon_batch(&pc->tail, scales, pc->nscales, (int)batch_size, image) != 0 ? -3 : 0;

	/* Profiled image by image: one image's tally, on this thread's stack
	 * because several can be in here at once, folded into the node's totals. */
	for (size_t b = 0; b < batch_size; b++)
	{
		yolov8_prof_t  frame;
		const uint64_t t0 = yolov8_prof_now_ns();

		yolov8_tail_neon(&pc->tail, scales + b * (size_t)pc->nscales, pc->nscales, image[b], &frame);

		yolov8_prof_merge(&pc->prof, &frame, yolov8_prof_now_ns() - t0);
	}

	return 0;
}

static void yolov8_tail_plugin_release(void* ctx)
{
	struct plugin_ctx* pc = (struct plugin_ctx*)ctx;

	if (pc->profiling)
		yolov8_prof_report(&pc->prof, "yolov8-tail-neon", pc->tail.cfg.score_select);

	for (int i = 0; i < pc->nidle; i++)
		yolov8_nms_scratch_free(pc->idle[i]);
	pthread_mutex_destroy(&pc->scratch_lock);
	free(pc);
}

/* The tail reads XRT_BO inputs itself, several lines in flight (neon.c), so
 * they are read in place rather than staged; it writes its output
 * sequentially, so it goes straight to the output tensor; and it takes a
 * batch of separate image buffers in one call, to share the images out between
 * its threads as one job. */
REGISTER_KERNEL(yolov8_tail,
                yolov8_tail_plugin_init,
                yolov8_tail_plugin_run,
                yolov8_tail_plugin_release,
                KERNEL_FLAG_XRT_INPUTS_IN_PLACE | KERNEL_FLAG_OUTPUTS_IN_PLACE | KERNEL_FLAG_IMAGES_APART);
