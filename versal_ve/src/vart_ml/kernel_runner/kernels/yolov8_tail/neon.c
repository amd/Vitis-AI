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
 * Tiled NEON implementation of the YOLOv8 detection tail.
 *
 * Structural differences from the ONNX Runtime path, none of which the ORT
 * graph interpreter can do:
 *
 *   1. Reads NHWC or blocked DDR64 natively. ORT's layout operations otherwise
 *      convert/materialise all 1.2 MB of input before any real work.
 *   2. No transcendentals. The input is INT8, so exp() and sigmoid() are
 *      functions of 256 values and come from tables built at load time. Tables
 *      are per input tensor because the dequant scales differ between scales.
 *   3. One fused pass. ORT materialises an intermediate between every one of
 *      its 31 nodes; this writes nothing but the final result.
 *
 * The input is anchor-contiguous but the output is channel-major, so the
 * traversal has to transpose somewhere. It happens inside a tile of anchors
 * small enough to stay in L1, rather than over a 2.8 MB tensor in DRAM.
 *
 * A tile is also the unit of work handed to the pool in parallel.h. Tiles
 * partition the anchors and each one owns the columns it writes in every
 * output channel, so they need no ordering and no synchronisation between
 * them.
 */

#include "yolov8_tail.h"

#include "parallel.h"
#include "profile.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#define TAIL_HAVE_NEON 1
#else
#define TAIL_HAVE_NEON 0
#endif

/*
 * 64 anchors per tile keeps the staging buffer at 84*64*4 = 21.5 KB, inside the
 * Cortex-A72's 32 KB L1D alongside the 6 KB of lookup tables, while making each
 * flushed row a 256-byte contiguous store.
 */
#define TILE_ANCHORS 64

/*
 * The NMS path's tiles are wider: it writes no staging tile, so nothing bounds
 * them to L1 but the copy of their rows (128 * 144 bytes for 80 classes), and
 * a tile has a fixed cost -- its scheduling, its setup, and the memory idling
 * while its codes are screened -- that fewer tiles pay less often. A row of 80
 * is then one tile instead of 64 + 16.
 */
#define CAND_TILE_ANCHORS 128

#define MAX_OUT_CH YOLOV8_MAX_OUT_CH

/*
 * Charges the time since `since` to one phase and moves `since` on.
 *
 * The tile bodies below are written once and instantiated twice, with `prof`
 * null in the copy the default path calls. Being a parameter of an
 * always_inline function, it is a compile-time constant in each copy, so this
 * leaves no clock read, no add and no branch in that one.
 */
#define PROF_CHARGE(phase, since)                                                                            \
	do                                                                                                       \
	{                                                                                                        \
		if (prof != NULL)                                                                                    \
		{                                                                                                    \
			const uint64_t now_ = yolov8_prof_now_ns();                                                      \
			prof->phase += now_ - (since);                                                                   \
			(since) = now_;                                                                                  \
		}                                                                                                    \
	} while (0)

#define PROF_NOW() (prof != NULL ? yolov8_prof_now_ns() : 0)

/* Moves the mark on without charging what went before to anything. */
#define PROF_MARK(since)                                                                                     \
	do                                                                                                       \
	{                                                                                                        \
		if (prof != NULL)                                                                                    \
			(since) = yolov8_prof_now_ns();                                                                  \
	} while (0)

/* Softmax over reg_max bins followed by sum(i * p_i). Normalisation cancels the
 * max subtraction the reference performs, so the table holds raw exp values. */
static inline float dfl_expectation(const float* e, int reg_max)
{
#if TAIL_HAVE_NEON
	if (reg_max == 16)
	{
		const float32x4_t e0 = vld1q_f32(e + 0);
		const float32x4_t e1 = vld1q_f32(e + 4);
		const float32x4_t e2 = vld1q_f32(e + 8);
		const float32x4_t e3 = vld1q_f32(e + 12);

		const float32x4_t w0 = { 0.0f, 1.0f, 2.0f, 3.0f };
		const float32x4_t w1 = { 4.0f, 5.0f, 6.0f, 7.0f };
		const float32x4_t w2 = { 8.0f, 9.0f, 10.0f, 11.0f };
		const float32x4_t w3 = { 12.0f, 13.0f, 14.0f, 15.0f };

		const float32x4_t sum_v = vaddq_f32(vaddq_f32(e0, e1), vaddq_f32(e2, e3));

		float32x4_t acc_v = vmulq_f32(e0, w0);
		acc_v             = vfmaq_f32(acc_v, e1, w1);
		acc_v             = vfmaq_f32(acc_v, e2, w2);
		acc_v             = vfmaq_f32(acc_v, e3, w3);

		return vaddvq_f32(acc_v) / vaddvq_f32(sum_v);
	}
#endif
	float sum = 0.0f;
	float acc = 0.0f;
	for (int i = 0; i < reg_max; i++)
	{
		sum += e[i];
		acc += e[i] * (float)i;
	}
	return acc / sum;
}

/* Room for the longest run of channels either plane can ask to have gathered:
 * nc for the classes, 4 * reg_max for the box, neither above the output width. */
#define ROW_SCRATCH MAX_OUT_CH

/*
 * An anchor's run of channels laid out back to back: the plane's own pointer
 * where the layout already leaves them that way, otherwise copied into
 * `scratch`. NULL when it is neither, and the caller indexes channel by
 * channel as before.
 *
 * The layouts that put the channel group outside the width -- NCHWc,
 * NHW16C4WC and NH2C4HWC -- are worth copying rather than indexing because
 * their channels arrive a block at a time, a fixed stride apart: eight bytes
 * in one load on v1c, four on DDR64, against a byte and a full index
 * calculation each. Everything the tile then does with the run is written for
 * a contiguous one: the vectorised class scan, the DFL read, the four-lane
 * class emit.
 */
static inline const int8_t*
fetch_row(const yolov8_plane_t* p, int grid_w, int y, int x, int nch, int8_t* scratch)
{
	const int8_t* const row = yolov8_plane_row(p, grid_w, y, x);

	if (row != NULL)
		return row;

	int           cb;
	size_t        stride;
	const int8_t* src;

	switch (p->input_fmt)
	{
	case YOLOV8_INPUT_NHW16C4WC:
	{
		/* [N,H,W/16,C/4,16,4]: the anchor's four channels of a group sit at
		 * its place in the 64-byte group, and the next group follows */
		const size_t blk = (size_t)y * (size_t)p->storage_shape[2] + (size_t)x / 16;

		cb     = 4;
		stride = 64;
		src =
		    p->data + (blk * (size_t)p->storage_shape[3] + (size_t)(p->base / 4)) * 64 + (size_t)(x % 16) * 4;
		break;
	}
	case YOLOV8_INPUT_NH2C4HWC:
	{
		/* [N,H/2,C/4,2,W,4]: a group is two rows of the padded width */
		const size_t ws = (size_t)p->storage_shape[4];
		const size_t plane =
		    ((size_t)y / 2 * (size_t)p->storage_shape[2] + (size_t)(p->base / 4)) * 2 + (size_t)y % 2;

		cb     = 4;
		stride = 8 * ws;
		src    = p->data + (plane * ws + (size_t)x) * 4;
		break;
	}
	case YOLOV8_INPUT_NCHWC:
	{
		const size_t hw = (size_t)p->storage_shape[2] * (size_t)p->storage_shape[3];

		cb     = p->cblock;
		stride = hw * (size_t)cb;
		src    = p->data
		      + ((size_t)(p->base / cb) * hw + (size_t)y * (size_t)p->storage_shape[3] + (size_t)x)
		            * (size_t)cb;
		break;
	}
	default:
		return NULL;
	}

	/* A base off a group boundary would start the run inside a group. */
	if (p->base % cb != 0)
		return NULL;

	int i = 0;
	if (cb == 4)
		/* a constant size, so one 32-bit load and store rather than a call */
		for (; i + 4 <= nch; i += 4, src += stride)
			memcpy(scratch + i, src, 4);
	else
		for (; i + cb <= nch; i += cb, src += stride)
			memcpy(scratch + i, src, (size_t)cb);
	/* The run can end inside a block. What follows it there is padding whose
	 * value nothing promises, so only what belongs to the run is copied. */
	if (i < nch)
		memcpy(scratch + i, src, (size_t)(nch - i));

	return scratch;
}

/*
 * Per-tile staging of the row layouts, for inputs read in place from XRT_BO.
 *
 * On boards where the NPU's buffers are mapped as Device memory (uncached),
 * every load instruction is its own bus transaction and costs a DRAM round
 * trip whatever its width. The row layouts (NHWC, NHW16WC4C, NH2HWC4C) hand
 * out a direct pointer into that memory, and the walks then read an anchor's
 * codes a byte or 16 bytes at a time: 144 loads an anchor in the dense pass.
 * In those layouts the anchors of one row sit back to back, a fixed stride
 * apart, and tiles never cross a row (tile_span), so a tile's anchors are one
 * contiguous span: copied into cached memory 64 bytes per load, they are then
 * read from L1.
 */
#define STAGE_MAX_STRIDE 256

typedef struct
{
	const int8_t* box; /* the tile's first anchor, box plane base applied; NULL: not staged */
	const int8_t* cls; /* same for the class plane */
	size_t        box_stride;
	size_t        cls_stride;
} tile_rows_t;

/* Bytes from one anchor to the next in a row layout, 0 for any other layout. */
static inline size_t row_stride(const yolov8_plane_t* p)
{
	switch (p->input_fmt)
	{
	case YOLOV8_INPUT_NHWC:
		return (size_t)p->channels;
	case YOLOV8_INPUT_NHW16WC4C:
	case YOLOV8_INPUT_NH2HWC4C:
		return (size_t)p->storage_shape[4] * 4;
	default:
		return 0;
	}
}

/*
 * How a 64-byte line of Device memory is best read depends on the core. An
 * out-of-order Cortex-A72 reads one ld1 {4 registers} as one transaction and
 * keeps several in flight; an in-order Cortex-A53 splits that ld1 into 16-byte
 * accesses, one after the other, and reads a line four times faster as two
 * 32-byte ldp q (ZCU104, measured: 0.27 against 0.07 GB/s per core, 0.89
 * against 0.22 on four). So the in-order cores take pairs and the others lines.
 * VAISW_NEON_DEVICE_LOADS=pairs|lines overrides the choice.
 */
static int device_pairs;

__attribute__((constructor)) static void pick_device_loads(void)
{
	const char* const forced = getenv("VAISW_NEON_DEVICE_LOADS");

	if (forced != NULL && (strcmp(forced, "pairs") == 0 || strcmp(forced, "lines") == 0))
	{
		device_pairs = strcmp(forced, "pairs") == 0;
		return;
	}

	/* MIDR_EL1 part number: Cortex-A53 0xd03, A35 0xd04, A55 0xd05 are the in-order ones. */
	FILE* const f = fopen("/sys/devices/system/cpu/cpu0/regs/identification/midr_el1", "r");
	if (f == NULL)
		return;

	unsigned long long midr = 0;
	if (fscanf(f, "%llx", &midr) == 1)
	{
		const unsigned part = (unsigned)(midr >> 4) & 0xfff;

		device_pairs = part == 0xd03 || part == 0xd04 || part == 0xd05;
	}
	fclose(f);
}

#if TAIL_HAVE_NEON && defined(__aarch64__)
/* One 64-byte line of Device memory into four registers, the core's best way. */
static inline void device_load64(const int8_t* p, int8x16_t* a, int8x16_t* b, int8x16_t* c, int8x16_t* d)
{
	if (device_pairs)
	{
		int8x16_t v0, v1, v2, v3;

		__asm__ volatile("ldp %q0, %q1, [%4]\n\t"
		                 "ldp %q2, %q3, [%4, #32]"
		                 : "=w"(v0), "=w"(v1), "=w"(v2), "=w"(v3)
		                 : "r"(p)
		                 : "memory");
		*a = v0, *b = v1, *c = v2, *d = v3;
		return;
	}

	/* GCC lowers vld1q_s8_x4 to four ldr q, so the ld1 is issued by hand on
	 * fixed consecutive registers (ld1 multiple needs them). */
	register int8x16_t v0 __asm__("v16");
	register int8x16_t v1 __asm__("v17");
	register int8x16_t v2 __asm__("v18");
	register int8x16_t v3 __asm__("v19");
	__asm__ volatile("ld1 {v16.16b, v17.16b, v18.16b, v19.16b}, [%4]"
	                 : "=w"(v0), "=w"(v1), "=w"(v2), "=w"(v3)
	                 : "r"(p)
	                 : "memory");
	*a = v0, *b = v1, *c = v2, *d = v3;
}
#endif

/*
 * Copies len bytes of Device memory with as few transactions as possible: one
 * 64-byte ld1 per line, then 16-byte loads, then bytes.
 *
 * A core keeps several Device loads in flight as long as they write different
 * registers: four independent ld1 per round read about 1 GB/s per A72 where
 * one at a time, always into the same four registers, reads 0.35 GB/s (VEK280,
 * measured; six in flight is slower again). So lines go four at a time into
 * v16-v31, and are stored only once all four have been issued.
 */
static inline void device_copy(int8_t* dst, const int8_t* src, size_t len)
{
	size_t i = 0;
#if TAIL_HAVE_NEON && defined(__aarch64__)
	if (device_pairs)
	{
		/* In order: the pairs go one after the other whatever the grouping. */
		for (; i + 64 <= len; i += 64)
		{
			int8x16_t v0, v1, v2, v3;

			device_load64(src + i, &v0, &v1, &v2, &v3);
			vst1q_s8(dst + i + 0, v0);
			vst1q_s8(dst + i + 16, v1);
			vst1q_s8(dst + i + 32, v2);
			vst1q_s8(dst + i + 48, v3);
		}
	}
	for (; i + 256 <= len; i += 256)
	{
		const int8_t* s = src + i;
		int8_t*       d = dst + i;

		__asm__ volatile("ld1 {v16.16b-v19.16b}, [%[s]], #64\n\t"
		                 "ld1 {v20.16b-v23.16b}, [%[s]], #64\n\t"
		                 "ld1 {v24.16b-v27.16b}, [%[s]], #64\n\t"
		                 "ld1 {v28.16b-v31.16b}, [%[s]]\n\t"
		                 "st1 {v16.16b-v19.16b}, [%[d]], #64\n\t"
		                 "st1 {v20.16b-v23.16b}, [%[d]], #64\n\t"
		                 "st1 {v24.16b-v27.16b}, [%[d]], #64\n\t"
		                 "st1 {v28.16b-v31.16b}, [%[d]]"
		                 : [s] "+r"(s), [d] "+r"(d)
		                 :
		                 : "v16",
		                   "v17",
		                   "v18",
		                   "v19",
		                   "v20",
		                   "v21",
		                   "v22",
		                   "v23",
		                   "v24",
		                   "v25",
		                   "v26",
		                   "v27",
		                   "v28",
		                   "v29",
		                   "v30",
		                   "v31",
		                   "memory");
	}
	for (; i + 64 <= len; i += 64)
	{
		int8x16_t v0, v1, v2, v3;

		device_load64(src + i, &v0, &v1, &v2, &v3);
		vst1q_s8(dst + i + 0, v0);
		vst1q_s8(dst + i + 16, v1);
		vst1q_s8(dst + i + 32, v2);
		vst1q_s8(dst + i + 48, v3);
	}
	for (; i + 16 <= len; i += 16)
		vst1q_s8(dst + i, vld1q_s8(src + i));
#endif
	for (; i < len; i++)
		dst[i] = src[i];
}

/* Stages one plane's span of the tile into buf; returns the staged first
 * anchor (plane base applied) or NULL when the plane is not staged. */
static inline const int8_t*
stage_plane(const yolov8_plane_t* p, int W, int y, int x0, int n, int8_t* buf, size_t* stride)
{
	*stride = row_stride(p);
	if (!p->is_xrt_bo || *stride == 0 || *stride > STAGE_MAX_STRIDE)
		return NULL;

	const int8_t* const first = yolov8_plane_row(p, W, y, x0);
	if (first == NULL)
		return NULL;

	device_copy(buf, first - p->base, (size_t)n * *stride);
	return buf + p->base;
}

/* Fills tr for the tile [pos0, pos0 + n), which lies in one row. */
static inline void stage_tile_rows(const yolov8_scale_t* sc, size_t pos0, int n, tile_rows_t* tr)
{
	static _Thread_local int8_t buf[2][CAND_TILE_ANCHORS * STAGE_MAX_STRIDE];

	const int W  = sc->grid_w;
	const int y  = (int)(pos0 / (size_t)W);
	const int x0 = (int)(pos0 - (size_t)y * (size_t)W);

	/*
	 * A joined NHW16C4WC tensor, [N,H,W/16,C/4,16,4]: the tile is whole 16-wide
	 * blocks (tiles start on one), and a block's C/4 groups of 64 bytes follow
	 * each other, as do the blocks of a row. So the tile is one contiguous span
	 * of Device memory: copied whole, a line per load, and then regrouped into
	 * per-anchor rows in cache, it costs a load per 32 or 64 bytes where
	 * gathering each anchor's channels costs a load per 4 (fetch_row).
	 */
	if (sc->box.input_fmt == YOLOV8_INPUT_NHW16C4WC && sc->box.is_xrt_bo && sc->cls.data == sc->box.data
	    && sc->cls.input_fmt == sc->box.input_fmt && x0 % 16 == 0 && sc->box.base % 4 == 0
	    && sc->cls.base % 4 == 0)
	{
		const size_t c4     = (size_t)sc->box.storage_shape[3];
		const size_t stride = c4 * 4; /* bytes per anchor once regrouped */
		const size_t blocks = ((size_t)n + 15) / 16;

		if (stride <= STAGE_MAX_STRIDE && (size_t)n <= CAND_TILE_ANCHORS)
		{
			const int8_t* const span =
			    sc->box.data + ((size_t)y * (size_t)sc->box.storage_shape[2] + (size_t)x0 / 16) * c4 * 64;
			int8_t* const raw  = buf[1];
			int8_t* const rows = buf[0];

			device_copy(raw, span, blocks * c4 * 64);

			for (int i = 0; i < n; i++)
			{
				const int8_t* const lane = raw + (size_t)(i / 16) * c4 * 64 + (size_t)(i % 16) * 4;
				int8_t* const       row  = rows + (size_t)i * stride;

				for (size_t g = 0; g < c4; g++)
					memcpy(row + g * 4, lane + g * 64, 4);
			}

			tr->box        = rows + sc->box.base;
			tr->cls        = rows + sc->cls.base;
			tr->box_stride = tr->cls_stride = stride;
			return;
		}
	}

	tr->box = stage_plane(&sc->box, W, y, x0, n, buf[0], &tr->box_stride);

	/* A joined tensor: both planes are the same rows, staged once. */
	if (tr->box != NULL && sc->cls.data == sc->box.data && sc->cls.input_fmt == sc->box.input_fmt)
	{
		tr->cls        = tr->box - sc->box.base + sc->cls.base;
		tr->cls_stride = tr->box_stride;
	}
	else
		tr->cls = stage_plane(&sc->cls, W, y, x0, n, buf[1], &tr->cls_stride);
}

/* Anchor i of the tile's run of one plane: staged copy when there is one,
 * else what fetch_row() gives. */
static inline const int8_t* tile_row(const int8_t*         staged,
                                     size_t                stride,
                                     const yolov8_plane_t* p,
                                     int                   W,
                                     int                   gy,
                                     int                   gx,
                                     int                   i,
                                     int                   nch,
                                     int8_t*               scratch)
{
	return staged != NULL ? staged + (size_t)i * stride : fetch_row(p, W, gy, gx, nch, scratch);
}

/*
 * One anchor's box: the four DFL distances, turned into corners around the
 * centre of the grid cell and put in output units. `pb` is the anchor's run of
 * box logits when they lie back to back, NULL when each has to be indexed.
 */
static inline void decode_box(const yolov8_scale_t* sc,
                              const float*          exp_lut,
                              const int8_t*         pb,
                              int                   gy,
                              int                   gx,
                              int                   reg_max,
                              int                   xywh,
                              float*                box)
{
	float d[4];
#if TAIL_HAVE_NEON && defined(__aarch64__)
	if (pb != NULL && reg_max == 16)
	{
		/*
		 * The four sides at once, with the arithmetic of dfl_expectation kept
		 * operation for operation: the same lane-wise sums and multiply-adds
		 * per side, then pairwise adds that group exactly as vaddvq does
		 * ((l0 + l1) + (l2 + l3)) and an IEEE division per side. The table
		 * values go straight into vector lanes rather than through an array
		 * stored and read back, which stalls an in-order core.
		 */
		const float32x4_t w0 = { 0.0f, 1.0f, 2.0f, 3.0f };
		const float32x4_t w1 = { 4.0f, 5.0f, 6.0f, 7.0f };
		const float32x4_t w2 = { 8.0f, 9.0f, 10.0f, 11.0f };
		const float32x4_t w3 = { 12.0f, 13.0f, 14.0f, 15.0f };

		float32x4_t sums[4], accs[4];

		for (int k = 0; k < 4; k++)
		{
			const int8_t* const q = pb + k * 16;
			float32x4_t         e[4];

			for (int v = 0; v < 4; v++)
			{
				float32x4_t x = vdupq_n_f32(0.0f);
				x             = vld1q_lane_f32(exp_lut + (int)q[v * 4 + 0] + 128, x, 0);
				x             = vld1q_lane_f32(exp_lut + (int)q[v * 4 + 1] + 128, x, 1);
				x             = vld1q_lane_f32(exp_lut + (int)q[v * 4 + 2] + 128, x, 2);
				x             = vld1q_lane_f32(exp_lut + (int)q[v * 4 + 3] + 128, x, 3);
				e[v]          = x;
			}

			sums[k] = vaddq_f32(vaddq_f32(e[0], e[1]), vaddq_f32(e[2], e[3]));

			float32x4_t acc = vmulq_f32(e[0], w0);
			acc             = vfmaq_f32(acc, e[1], w1);
			acc             = vfmaq_f32(acc, e[2], w2);
			accs[k]         = vfmaq_f32(acc, e[3], w3);
		}

		const float32x4_t sum4 = vpaddq_f32(vpaddq_f32(sums[0], sums[1]), vpaddq_f32(sums[2], sums[3]));
		const float32x4_t acc4 = vpaddq_f32(vpaddq_f32(accs[0], accs[1]), vpaddq_f32(accs[2], accs[3]));

		vst1q_f32(d, vdivq_f32(acc4, sum4));
	}
	else
#endif
		for (int k = 0; k < 4; k++)
		{
			float     e[16];
			const int base = k * reg_max;
			for (int i = 0; i < reg_max; i++)
			{
				const int8_t q =
				    pb != NULL ? pb[base + i] : yolov8_plane_get(&sc->box, sc->grid_w, gy, gx, base + i);
				e[i] = exp_lut[(int)q + 128];
			}
			d[k] = dfl_expectation(e, reg_max);
		}

	const float st = sc->stride;
	const float x1 = (float)gx + 0.5f - d[0];
	const float y1 = (float)gy + 0.5f - d[1];
	const float x2 = (float)gx + 0.5f + d[2];
	const float y2 = (float)gy + 0.5f + d[3];

	if (xywh)
	{
		box[0] = (x1 + x2) * 0.5f * st;
		box[1] = (y1 + y2) * 0.5f * st;
		box[2] = (x2 - x1) * st;
		box[3] = (y2 - y1) * st;
	}
	else
	{
		box[0] = x1 * st;
		box[1] = y1 * st;
		box[2] = x2 * st;
		box[3] = y2 * st;
	}
}

/*
 * The largest class code of one anchor, which is what a score threshold reads.
 * Comparing codes rather than scores is exact: the dequantisation and the
 * sigmoid behind them are both increasing, so they keep the order.
 */
static inline int class_max(const yolov8_scale_t* sc, const int8_t* pc, int gy, int gx, int nc)
{
#if TAIL_HAVE_NEON
	if (pc != NULL && nc >= 16)
	{
		/* the class codes of an anchor are contiguous, so this is 5 loads for
		 * the 80 classes of a COCO model and no dequantisation at all */
		int8x16_t m = vld1q_s8(pc);
		int       j = 16;
		for (; j + 16 <= nc; j += 16)
			m = vmaxq_s8(m, vld1q_s8(pc + j));

		int best = vmaxvq_s8(m);
		for (; j < nc; j++)
			if ((int)pc[j] > best)
				best = (int)pc[j];
		return best;
	}
#endif
	int best = -128;
	for (int j = 0; j < nc; j++)
	{
		const int8_t q = pc != NULL ? pc[j] : yolov8_plane_get(&sc->cls, sc->grid_w, gy, gx, j);
		if ((int)q > best)
			best = (int)q;
	}
	return best;
}

/*
 * Anchors per run of the blocked screen below. Sixteen is what NHW16C4WC's
 * width blocking fixes it at, and it makes one group exactly the 64 bytes of
 * four NEON registers, so both layouts use it.
 */
#define QUAD_RUN 16

/*
 * The layouts yolov8_plane_row() declines, which are the ones that put the
 * channel group outside the grid: NHW16C4WC as [N,H,W/16,C/4,16,4], NH2C4HWC
 * as [N,H/2,C/4,2,W,4] and NCHWc as [N,C/c,H,W,c]. In all three a group holds
 * the same few channels of each of a run of consecutive anchors, and the next
 * group sits a fixed stride away.
 *
 * An anchor's channels are therefore scattered, which is what makes reading
 * one anchor expensive. But a score threshold does not want one anchor: it
 * wants the same channels of every anchor, and those are contiguous. Screening
 * a run at a time reads the class groups sequentially and turns the eighty
 * indexed byte loads an anchor used to cost into about ten instructions.
 */
static inline const int8_t* quad_run_base(const yolov8_plane_t* p, int cg0, int y, int x0)
{
	if (p->input_fmt == YOLOV8_INPUT_NHW16C4WC)
	{
		/* x0 is a multiple of 16, so it picks the block and adds nothing inside it */
		const size_t blk = (size_t)y * (size_t)p->storage_shape[2] + (size_t)x0 / 16;

		return p->data + (blk * (size_t)p->storage_shape[3] + (size_t)cg0) * 64;
	}

	/* NH2C4HWC */
	const size_t plane = ((size_t)y / 2 * (size_t)p->storage_shape[2] + (size_t)cg0) * 2 + (size_t)y % 2;

	return p->data + (plane * (size_t)p->storage_shape[4] + (size_t)x0) * 4;
}

/*
 * The same for NCHWc, whose channel block is the outermost axis: one block
 * holds every anchor of the grid, a row of them contiguous, so a run of 16 is
 * 16 * cblock bytes and the next block is a whole grid away.
 */
static inline const int8_t* block_run_base(const yolov8_plane_t* p, int cb0, int y, int x0)
{
	const size_t row = (size_t)cb0 * (size_t)p->storage_shape[2] + (size_t)y;

	return p->data + (row * (size_t)p->storage_shape[3] + (size_t)x0) * (size_t)p->cblock;
}

/*
 * The largest of `blocks` * `cb` channel codes for each of QUAD_RUN
 * consecutive anchors, for a plane whose channel block is `cb`.
 *
 * A run is cb registers wide, each holding 16/cb anchors. Maxing across the
 * blocks first keeps that shape, and the lanes of an anchor only have to be
 * folded together once at the end: log2(cb) rounds of pairwise max, which
 * halve the lanes per anchor and double the anchors per register while leaving
 * both in order.
 */
static inline void block_screen_run(const int8_t* p, size_t stride, int blocks, int cb, int run, int8_t* best)
{
#if TAIL_HAVE_NEON && defined(__aarch64__)
	if (run == QUAD_RUN)
	{
		int8x16_t m[8];
		int       nreg = cb;

		for (int i = 0; i < nreg; i++)
			m[i] = vdupq_n_s8(-128);

		for (int b = 0; b < blocks; b++, p += stride)
			for (int i = 0; i < nreg; i++)
				m[i] = vmaxq_s8(m[i], vld1q_s8(p + i * 16));

		while (nreg > 1)
		{
			for (int i = 0; i < nreg / 2; i++)
				m[i] = vpmaxq_s8(m[2 * i], m[2 * i + 1]);
			nreg /= 2;
		}

		vst1q_s8(best, m[0]);
		return;
	}
#endif
	for (int i = 0; i < run; i++)
		best[i] = -128;

	for (int b = 0; b < blocks; b++, p += stride)
		for (int i = 0; i < run; i++)
			for (int c = 0; c < cb; c++)
				if (p[i * cb + c] > best[i])
					best[i] = p[i * cb + c];
}

/* The largest of `groups` * 4 channel codes for each of `run` consecutive anchors. */
/* `keep`, when not NULL, receives each group's 64 bytes back to back
 * (groups * 64 bytes), so the caller can read candidates' channels from L1
 * instead of going back to Device memory. Only honoured for a full run. */
static inline void
quad_screen_run(const int8_t* p, size_t stride, int groups, int run, int8_t* best, int8_t* keep)
{
#if TAIL_HAVE_NEON && defined(__aarch64__)
	if (run == QUAD_RUN)
	{
		int8x16_t m0 = vdupq_n_s8(-128);
		int8x16_t m1 = m0;
		int8x16_t m2 = m0;
		int8x16_t m3 = m0;

		for (int g = 0; g < groups; g++, p += stride)
		{
			/* The input lives in UIO-mapped Device memory: every load
			 * instruction is one bus transaction and the core waits a full
			 * DRAM round trip for each, so throughput is set by the number of
			 * load instructions, not bytes. One 64-byte ld1 {v0-v3} per group
			 * instead of four 16-byte loads. (Prefetch hints are no-ops on
			 * Device memory.) */
			int8x16_t v0, v1, v2, v3;

			device_load64(p, &v0, &v1, &v2, &v3);
			m0 = vmaxq_s8(m0, v0);
			m1 = vmaxq_s8(m1, v1);
			m2 = vmaxq_s8(m2, v2);
			m3 = vmaxq_s8(m3, v3);
			if (keep != NULL)
			{
				vst1q_s8(keep + g * 64 + 0, v0);
				vst1q_s8(keep + g * 64 + 16, v1);
				vst1q_s8(keep + g * 64 + 32, v2);
				vst1q_s8(keep + g * 64 + 48, v3);
			}
		}

		/* An anchor's four channels are four adjacent lanes, so two rounds of
		 * pairwise max leave one byte per anchor, still in anchor order. */
		vst1q_s8(best, vpmaxq_s8(vpmaxq_s8(m0, m1), vpmaxq_s8(m2, m3)));
		return;
	}
#endif
	for (int i = 0; i < run; i++)
		best[i] = -128;

	for (int g = 0; g < groups; g++, p += stride)
	{
		if (keep != NULL && run == QUAD_RUN)
			memcpy(keep + g * 64, p, 64);
		for (int i = 0; i < run; i++)
			for (int c = 0; c < 4; c++)
				if (p[i * 4 + c] > best[i])
					best[i] = p[i * 4 + c];
	}
}

/*
 * quad_screen_run for a block of which only the first nq * 4 lanes are
 * wanted. Only used for nq == 1 (a 20-wide row's last block): a single 16-byte
 * load is slightly cheaper than a 64-byte one, but two or more are not.
 */
static inline void
quad_screen_part(const int8_t* p, size_t stride, int groups, int nq, int8_t* best16, int8_t* keep)
{
#if TAIL_HAVE_NEON && defined(__aarch64__)
	int8x16_t m[4];

	for (int q = 0; q < 4; q++)
		m[q] = vdupq_n_s8(-128);

	for (int g = 0; g < groups; g++, p += stride)
		for (int q = 0; q < nq; q++)
		{
			const int8x16_t v = vld1q_s8(p + q * 16);

			m[q] = vmaxq_s8(m[q], v);
			if (keep != NULL)
				vst1q_s8(keep + g * 64 + q * 16, v);
		}

	vst1q_s8(best16, vpmaxq_s8(vpmaxq_s8(m[0], m[1]), vpmaxq_s8(m[2], m[3])));
#else
	for (int i = 0; i < QUAD_RUN; i++)
		best16[i] = -128;
	for (int g = 0; g < groups; g++, p += stride)
	{
		if (keep != NULL)
			memcpy(keep + g * 64, p, (size_t)nq * 16);
		for (int i = 0; i < nq * 4; i++)
			for (int c = 0; c < 4; c++)
				if (p[i * 4 + c] > best16[i])
					best16[i] = p[i * 4 + c];
	}
#endif
}

/*
 * The best class code of every anchor of a tile. Returns 0 when the plane is
 * not one of the two blocked layouts above, or when the grid or the channel
 * base does not divide the way the walk needs, and the caller screens anchor
 * by anchor instead.
 */
/* Most block runs a 64-anchor tile spans: rows of >= 20 anchors cut into
 * 16-wide blocks. Runs past this many are screened without being kept. */
#define KEEP_RUNS   8
#define KEEP_STRIDE ((YOLOV8_MAX_OUT_CH / 4) * 64)

/*
 * keep_buf (KEEP_RUNS * KEEP_STRIDE bytes) is optional: when given, the
 * blocked NHW16C4WC screen leaves each run's class lines in it, run after run.
 * Tiles are row-aligned and start on a block, so the anchor i of the tile is
 * lane i % 16 of run i / 16.
 */
static int screen_tile(const yolov8_scale_t* sc, size_t pos0, int n, int nc, int8_t* best, int8_t* keep_buf)
{
	const yolov8_plane_t* const p = &sc->cls;
	const int                   W = sc->grid_w;

	/* Channels per group: fixed at four by the DDR64 layouts, the plane's own
	 * block for NCHWc. */
	int    group = 4;
	int    nchwc = 0;
	int    blk16 = 0;
	size_t stride;

	switch (p->input_fmt)
	{
	case YOLOV8_INPUT_NHW16C4WC:
		/* Runs are cut at 16-wide block boundaries below, and the storage
		 * pads every row to whole blocks, so any width works: a run that
		 * starts or ends inside a block still reads that block's full 64-byte
		 * lines and keeps only its own lanes. */
		stride = 64;
		blk16  = 1;
		break;
	case YOLOV8_INPUT_NH2C4HWC:
		stride = 8 * (size_t)p->storage_shape[4];
		break;
	case YOLOV8_INPUT_NCHWC:
		/* The reduction below folds lanes in halves, and a run is one register
		 * per channel of a block, so a block has to be a power of two and no
		 * wider than eight. Both values v1c produces are. */
		if (p->cblock != 4 && p->cblock != 8)
			return 0;
		group = p->cblock;
		nchwc = 1;
		/* A group is a whole grid away from the next, this layout blocking
		 * nothing but the channels. */
		stride = (size_t)p->storage_shape[2] * (size_t)p->storage_shape[3] * (size_t)group;
		break;
	default:
		return 0;
	}

	/* The walk moves in whole groups of channels. A base of 4 * reg_max or of
	 * 0 always starts on one of four; the last classes when nc is not a
	 * multiple of the group are picked up separately below, because the rest
	 * of the group they share is padding whose value nothing promises. */
	if (p->base % group != 0)
		return 0;

	const int cg0    = p->base / group;
	const int groups = nc / group;

	int done  = 0;
	int nruns = 0;

	while (done < n)
	{
		const size_t pos = pos0 + (size_t)done;
		const int    y   = (int)(pos / (size_t)W);
		const int    x0  = (int)(pos - (size_t)y * (size_t)W);

		int run = n - done;

		if (run > QUAD_RUN)
			run = QUAD_RUN;
		if (run > W - x0)
			run = W - x0; /* a run never crosses a row */

		if (blk16)
		{
			/* Keep the run inside one 16-wide block, screen the whole block
			 * (one 64-byte load per channel group), keep this run's lanes. */
			const int xr = x0 % QUAD_RUN;

			if (run > QUAD_RUN - xr)
				run = QUAD_RUN - xr;

			int8_t* keep = NULL;

			if (keep_buf != NULL && nruns < KEEP_RUNS)
				keep = keep_buf + (size_t)(nruns++) * KEEP_STRIDE;

			/* 16-byte quarters of the line holding this run's lanes. */
			const int nq = (xr + run + 3) / 4;

			if (xr == 0 && run == QUAD_RUN)
				quad_screen_run(quad_run_base(p, cg0, y, x0), stride, groups, QUAD_RUN, best + done, keep);
			else
			{
				int8_t blk[QUAD_RUN];

				/* On Device memory a transaction costs about the same
				 * whatever its size, so a full 64-byte line (one ld1) beats
				 * two or three 16-byte loads; only a lone quarter is read
				 * on its own. */
				if (nq >= 2)
					quad_screen_run(quad_run_base(p, cg0, y, x0), stride, groups, QUAD_RUN, blk, keep);
				else
					quad_screen_part(quad_run_base(p, cg0, y, x0), stride, groups, nq, blk, keep);
				memcpy(best + done, blk + xr, (size_t)run);
			}
		}
		else if (nchwc)
			block_screen_run(block_run_base(p, cg0, y, x0), stride, groups, group, run, best + done);
		else
			quad_screen_run(quad_run_base(p, cg0, y, x0), stride, groups, run, best + done, NULL);

#if TAIL_HAVE_NEON && defined(__aarch64__)
		if (blk16 && groups * group < nc)
		{
			/* The last classes share their group with padding: read that
			 * group's line once for the 16 anchors of the block, as the
			 * groups above, and keep only the lanes of real classes. One
			 * line instead of a load per anchor and class -- the whole screen
			 * for a two-class model. */
			int8_t    line[64];
			int8x16_t v0, v1, v2, v3;

			device_load64(quad_run_base(p, cg0 + groups, y, x0), &v0, &v1, &v2, &v3);
			vst1q_s8(line + 0, v0);
			vst1q_s8(line + 16, v1);
			vst1q_s8(line + 32, v2);
			vst1q_s8(line + 48, v3);

			const int xr = x0 % QUAD_RUN;

			for (int i = 0; i < run; i++)
				for (int c = 0; c < nc - groups * group; c++)
				{
					const int8_t q = line[(xr + i) * 4 + c];

					if (q > best[done + i])
						best[done + i] = q;
				}
		}
		else
#endif
			for (int j = groups * group; j < nc; j++)
				for (int i = 0; i < run; i++)
				{
					const int8_t q = yolov8_plane_get(p, W, y, x0 + i, j);

					if (q > best[done + i])
						best[done + i] = q;
				}

		done += run;
	}

	return 1;
}

/*
 * The tail of a graph whose score threshold sits above the head, so that only
 * the candidates it keeps are decoded.
 *
 * Every anchor is read, but an anchor whose best class code does not pass the
 * threshold is left at the zero the output is cleared to, which is what the
 * graph's scatter into a tensor of zeroes leaves behind for it. Deciding that
 * costs a handful of int8 loads against the 64 table lookups and the four
 * softmaxes a decode costs, and on a frame with a few dozen detections out of
 * 8400 anchors almost every anchor is decided and dropped.
 *
 * The result is stored straight into the output, strided by the anchor count,
 * rather than transposed through a staging tile as the dense pass does: the
 * anchors that survive a threshold are scattered, so a tile of them would be
 * holes.
 */
static inline __attribute__((always_inline)) void selected_tile_impl(const yolov8_tail_ctx_t* ctx,
                                                                     const yolov8_scale_t*    sc,
                                                                     int                      s,
                                                                     size_t                   pos0,
                                                                     int                      n,
                                                                     size_t                   anchor,
                                                                     size_t                   na,
                                                                     float*                   out,
                                                                     yolov8_prof_part_t*      prof)
{
	const int nc      = ctx->cfg.nc;
	const int reg_max = ctx->cfg.reg_max;
	const int outch   = 4 + nc;
	const int xywh    = (ctx->cfg.box_fmt == YOLOV8_BOX_XYWH);
	const int W       = sc->grid_w;

	const float* const exp_lut   = ctx->exp_lut[s];
	const float* const sig_lut   = ctx->sigmoid_lut[s];
	const int          keep_from = ctx->keep_from[s];

	uint64_t       mark  = PROF_NOW();
	const uint64_t start = mark;

	/* Clearing the columns this tile owns, rather than the whole tensor in one
	 * pass beforehand, spreads those 2.8 MB of stores over the cores and
	 * leaves them warm for the rows about to be written over them. */
	for (int c = 0; c < outch; c++)
		memset(out + (size_t)c * na + anchor, 0, (size_t)n * sizeof(float));

	PROF_CHARGE(clear_ns, mark);

	/* The best class code of every anchor of the tile, when the layout is one
	 * screen_tile() can walk a run at a time. When it is not, the scan happens
	 * per anchor below, which is what a contiguous tensor wants anyway. */
	int8_t    best[TILE_ANCHORS];
	const int screened = screen_tile(sc, pos0, n, nc, best, NULL);

	/* Layouts the blocked screen does not walk are read per anchor: from a
	 * cached copy of the tile's rows when the input is Device memory. */
	tile_rows_t tr;
	if (!screened)
		stage_tile_rows(sc, pos0, n, &tr);
	else
		tr.box = tr.cls = NULL, tr.box_stride = tr.cls_stride = 0;

	PROF_CHARGE(screen_ns, mark);

	/* Stepped rather than divided out of the position: with the screening no
	 * longer dominating, one 64-bit division per rejected anchor would be a
	 * visible share of what is left. */
	int gy = (int)(pos0 / (size_t)W);
	int gx = (int)(pos0 - (size_t)gy * (size_t)W);

	int8_t box_scratch[ROW_SCRATCH];
	int8_t cls_scratch[ROW_SCRATCH];

	for (int i = 0; i < n; i++)
	{
		const int cmax =
		    screened ? (int)best[i]
		             : class_max(sc,
		                         tile_row(tr.cls, tr.cls_stride, &sc->cls, W, gy, gx, i, nc, cls_scratch),
		                         gy,
		                         gx,
		                         nc);

		if (__builtin_expect(cmax >= keep_from, 0))
		{
			/* Only the anchors that survive are timed one by one: a few dozen
			 * of them against 8400 rejects, so the clock is read rarely enough
			 * to be worth reading. */
			PROF_MARK(mark);

			float box[4];
			decode_box(sc,
			           exp_lut,
			           tile_row(tr.box, tr.box_stride, &sc->box, W, gy, gx, i, 4 * reg_max, box_scratch),
			           gy,
			           gx,
			           reg_max,
			           xywh,
			           box);

			PROF_CHARGE(decode_ns, mark);

			const size_t        a  = anchor + (size_t)i;
			const int8_t* const pc = tile_row(tr.cls, tr.cls_stride, &sc->cls, W, gy, gx, i, nc, cls_scratch);

			for (int c = 0; c < 4; c++)
				out[(size_t)c * na + a] = box[c];
			for (int j = 0; j < nc; j++)
			{
				const int8_t q                = pc != NULL ? pc[j] : yolov8_plane_get(&sc->cls, W, gy, gx, j);
				out[(size_t)(4 + j) * na + a] = sig_lut[(int)q + 128];
			}

			PROF_CHARGE(classes_ns, mark);

			if (prof != NULL)
				prof->anchors_decoded++;
		}

		if (++gx == W)
		{
			gx = 0;
			gy++;
		}
	}

	if (prof != NULL)
	{
		/* Read afresh rather than reusing the mark: a tile that kept nothing
		 * has not moved it since the screen, and what the walk over the
		 * rejects costs is the part of this path worth seeing. */
		prof->total_ns += yolov8_prof_now_ns() - start;
		prof->anchors += (uint64_t)n;
		prof->tiles++;
	}
}

/*
 * The NMS candidates of one tile, decoded into the tile's own slots so tiles
 * still share nothing. Nothing is written to the output: what the NMS keeps is
 * a handful of these, written once it has chosen.
 */
static int candidate_tile(const yolov8_tail_ctx_t* ctx,
                          const yolov8_scale_t*    sc,
                          int                      s,
                          size_t                   pos0,
                          int                      n,
                          size_t                   anchor,
                          yolov8_cand_t*           slots)
{
	const int nc      = ctx->cfg.nc;
	const int reg_max = ctx->cfg.reg_max;
	const int xywh    = (ctx->cfg.box_fmt == YOLOV8_BOX_XYWH);
	const int W       = sc->grid_w;

	const float* const exp_lut = ctx->exp_lut[s];
	const float* const sig_lut = ctx->sigmoid_lut[s];
	const int          from    = ctx->candidate_from[s];

	int8_t best[CAND_TILE_ANCHORS];
	int8_t keep_buf[KEEP_RUNS * KEEP_STRIDE];
	/* The kept lines cover whole groups of four classes, of the blocked
	 * layout whose runs line up with the tile (see screen_tile). */
	const int keepable = (nc % 4 == 0) && sc->cls.input_fmt == YOLOV8_INPUT_NHW16C4WC;
	const int screened = screen_tile(sc, pos0, n, nc, best, keepable ? keep_buf : NULL);
	const int kept     = screened && keepable;

	/* Layouts the blocked screen does not walk are read per anchor: from a
	 * cached copy of the tile's rows when the input is Device memory. */
	tile_rows_t tr;
	if (!screened)
		stage_tile_rows(sc, pos0, n, &tr);
	else
		tr.box = tr.cls = NULL, tr.box_stride = tr.cls_stride = 0;

	/* Tiles are row-aligned (tile_span): one row, anchors x0 .. x0 + n - 1. */
	const int gy = (int)(pos0 / (size_t)W);
	const int x0 = (int)(pos0 - (size_t)gy * (size_t)W);

	/* A threshold code clamped into int8 for the vector filter below; the
	 * filter only skips, the exact test is still the scalar one. */
#if TAIL_HAVE_NEON
	const int8x16_t from_v = vdupq_n_s8((int8_t)(from > 127 ? 127 : (from < -128 ? -128 : from)));
#endif

	int8_t box_scratch[ROW_SCRATCH];
	int8_t cls_scratch[ROW_SCRATCH];
	int    found = 0;

	for (int i0 = 0; i0 < n; i0 += QUAD_RUN)
	{
		const int m = n - i0 < QUAD_RUN ? n - i0 : QUAD_RUN;

		/* Nearly every run of 16 has no candidate: one compare skips it. */
#if TAIL_HAVE_NEON
		if (screened && m == QUAD_RUN && vmaxvq_u8(vcgeq_s8(vld1q_s8(best + i0), from_v)) == 0)
			continue;
#endif

		for (int i = i0; i < i0 + m; i++)
		{
			const int gx = x0 + i;
			const int cmax =
			    screened ? (int)best[i]
			             : class_max(sc,
			                         tile_row(tr.cls, tr.cls_stride, &sc->cls, W, gy, gx, i, nc, cls_scratch),
			                         gy,
			                         gx,
			                         nc);

			if (__builtin_expect(cmax < from, 1))
				continue;

			yolov8_cand_t* const c = &slots[found++];

			decode_box(sc,
			           exp_lut,
			           tile_row(tr.box, tr.box_stride, &sc->box, W, gy, gx, i, 4 * reg_max, box_scratch),
			           gy,
			           gx,
			           reg_max,
			           xywh,
			           c->box);

			c->score  = sig_lut[cmax + 128];
			c->anchor = (int32_t)(anchor + (size_t)i);
			c->scale  = (int8_t)s;
			c->cls    = -1;
			c->ties   = 0;

			const int8_t* pc;

			if (kept && i / QUAD_RUN < KEEP_RUNS)
			{
				/* From the lines the screen kept in L1, not Device memory. */
				const int8_t* const kb   = keep_buf + (size_t)(i / QUAD_RUN) * KEEP_STRIDE;
				const int           lane = i % QUAD_RUN;

				for (int g = 0; g < nc / 4; g++)
					memcpy(cls_scratch + g * 4, kb + g * 64 + lane * 4, 4);
				pc = cls_scratch;
			}
			else if (tr.cls != NULL)
				pc = tr.cls + (size_t)i * tr.cls_stride;
			else
				pc = yolov8_tail_class_row(sc, nc, gy, gx, cls_scratch);

			/* Kept for the output fill, so it never re-reads Device memory. */
			memcpy(c->cls_codes, pc, (size_t)nc);

			/* Codes, not scores: dequant and sigmoid are increasing, so the
			 * anchor's best classes are exactly the codes equal to cmax. */
			for (int j = 0; j < nc; j++)
				if ((int)pc[j] == cmax)
				{
					if (c->cls < 0)
						c->cls = (int16_t)j;
					else
						c->ties++;
				}
		}
	}

	return found;
}

static inline __attribute__((always_inline)) void dense_tile_impl(const yolov8_tail_ctx_t* ctx,
                                                                  const yolov8_scale_t*    sc,
                                                                  int                      s,
                                                                  size_t                   pos0,
                                                                  int                      n,
                                                                  size_t                   anchor,
                                                                  size_t                   na,
                                                                  float*                   out,
                                                                  yolov8_prof_part_t*      prof)
{
	const int nc      = ctx->cfg.nc;
	const int reg_max = ctx->cfg.reg_max;
	const int outch   = 4 + nc;
	const int xywh    = (ctx->cfg.box_fmt == YOLOV8_BOX_XYWH);
	const int W       = sc->grid_w;

	const float* const exp_lut = ctx->exp_lut[s];
	const float* const sig_lut = ctx->sigmoid_lut[s];

	/* [out_channel][anchor_in_tile], so a flush is one contiguous run per
	 * channel. Per thread, because tiles run concurrently. */
	static _Thread_local float stage[MAX_OUT_CH][TILE_ANCHORS];

	uint64_t       mark  = PROF_NOW();
	const uint64_t start = mark;

	tile_rows_t tr;
	stage_tile_rows(sc, pos0, n, &tr);

	int t = 0;
	for (; t < n; t += 4)
	{
		const int m = (n - t < 4) ? (n - t) : 4;

		const int8_t* pc[4];
		int           py[4];
		int           pxi[4];
		float         bx[4][4]; /* [coord][lane] */

		/* The four lanes' class runs are read again below, after all four have
		 * been decoded, so a gathered one needs a buffer of its own per lane. */
		int8_t cls_scratch[4][ROW_SCRATCH];
		int8_t box_scratch[ROW_SCRATCH];

		for (int a = 0; a < m; a++)
		{
			const size_t pos = pos0 + (size_t)(t + a);

			const int gy = (int)(pos / (size_t)W);
			const int gx = (int)(pos - (size_t)gy * (size_t)W);
			py[a]        = gy;
			pxi[a]       = gx;
			pc[a]        = tile_row(tr.cls, tr.cls_stride, &sc->cls, W, gy, gx, t + a, nc, cls_scratch[a]);

			float box[4];
			decode_box(sc,
			           exp_lut,
			           tile_row(tr.box, tr.box_stride, &sc->box, W, gy, gx, t + a, 4 * reg_max, box_scratch),
			           gy,
			           gx,
			           reg_max,
			           xywh,
			           box);
			for (int c = 0; c < 4; c++)
				bx[c][a] = box[c];
		}

		/* Once per group of four rather than per anchor: the clock costs about
		 * what one of these decodes does. */
		PROF_CHARGE(decode_ns, mark);

		if (m == 4)
		{
			for (int c = 0; c < 4; c++)
			{
#if TAIL_HAVE_NEON
				vst1q_f32(&stage[c][t], vld1q_f32(bx[c]));
#else
				memcpy(&stage[c][t], bx[c], 4 * sizeof(float));
#endif
			}

			/* Four anchors at a time makes the staging store contiguous, which
			 * is the only way to vectorise around a table lookup on a core with
			 * no gather instruction. */
			for (int j = 0; j < nc; j++)
			{
				const int8_t q0 = pc[0] != NULL ? pc[0][j] : yolov8_plane_get(&sc->cls, W, py[0], pxi[0], j);
				const int8_t q1 = pc[1] != NULL ? pc[1][j] : yolov8_plane_get(&sc->cls, W, py[1], pxi[1], j);
				const int8_t q2 = pc[2] != NULL ? pc[2][j] : yolov8_plane_get(&sc->cls, W, py[2], pxi[2], j);
				const int8_t q3 = pc[3] != NULL ? pc[3][j] : yolov8_plane_get(&sc->cls, W, py[3], pxi[3], j);
#if TAIL_HAVE_NEON
				/* Build via stack array + vld1q_f32: avoids four scalar
				 * vsetq_lane insertions and lets the CPU reorder the LUT
				 * lookups freely before the vector store. */
				const float tmp[4] = {
					sig_lut[(int)q0 + 128],
					sig_lut[(int)q1 + 128],
					sig_lut[(int)q2 + 128],
					sig_lut[(int)q3 + 128],
				};
				vst1q_f32(&stage[4 + j][t], vld1q_f32(tmp));
#else
				stage[4 + j][t + 0] = sig_lut[(int)q0 + 128];
				stage[4 + j][t + 1] = sig_lut[(int)q1 + 128];
				stage[4 + j][t + 2] = sig_lut[(int)q2 + 128];
				stage[4 + j][t + 3] = sig_lut[(int)q3 + 128];
#endif
			}
		}
		else
		{
			for (int a = 0; a < m; a++)
			{
				for (int c = 0; c < 4; c++)
					stage[c][t + a] = bx[c][a];
				for (int j = 0; j < nc; j++)
				{
					const int8_t q =
					    pc[a] != NULL ? pc[a][j] : yolov8_plane_get(&sc->cls, W, py[a], pxi[a], j);
					stage[4 + j][t + a] = sig_lut[(int)q + 128];
				}
			}
		}

		PROF_CHARGE(classes_ns, mark);
	}

	/* Flush the tile: one contiguous run per output channel. */
	for (int c = 0; c < outch; c++)
		memcpy(out + (size_t)c * na + anchor, stage[c], (size_t)n * sizeof(float));

	PROF_CHARGE(flush_ns, mark);

	if (prof != NULL)
	{
		prof->total_ns += mark - start;
		prof->anchors += (uint64_t)n;
		prof->anchors_decoded += (uint64_t)n;
		prof->tiles++;
	}
}

/*
 * The two instantiations of each tile. The plain one is what the default path
 * runs and carries none of the machinery above; the profiled one is reached
 * only when VAISW_NEON_PROFILE asked for it.
 */
static void dense_tile(const yolov8_tail_ctx_t* ctx,
                       const yolov8_scale_t*    sc,
                       int                      s,
                       size_t                   pos0,
                       int                      n,
                       size_t                   anchor,
                       size_t                   na,
                       float*                   out)
{
	dense_tile_impl(ctx, sc, s, pos0, n, anchor, na, out, NULL);
}

static void dense_tile_prof(const yolov8_tail_ctx_t* ctx,
                            const yolov8_scale_t*    sc,
                            int                      s,
                            size_t                   pos0,
                            int                      n,
                            size_t                   anchor,
                            size_t                   na,
                            float*                   out,
                            yolov8_prof_part_t*      prof)
{
	dense_tile_impl(ctx, sc, s, pos0, n, anchor, na, out, prof);
}

static void selected_tile(const yolov8_tail_ctx_t* ctx,
                          const yolov8_scale_t*    sc,
                          int                      s,
                          size_t                   pos0,
                          int                      n,
                          size_t                   anchor,
                          size_t                   na,
                          float*                   out)
{
	selected_tile_impl(ctx, sc, s, pos0, n, anchor, na, out, NULL);
}

static void selected_tile_prof(const yolov8_tail_ctx_t* ctx,
                               const yolov8_scale_t*    sc,
                               int                      s,
                               size_t                   pos0,
                               int                      n,
                               size_t                   anchor,
                               size_t                   na,
                               float*                   out,
                               yolov8_prof_part_t*      prof)
{
	selected_tile_impl(ctx, sc, s, pos0, n, anchor, na, out, prof);
}

/*
 * What a worker needs to turn a tile index into a tile. The cumulative counts
 * are what makes a tile addressable on its own: the scales have different
 * grids, so there is no closed form from index to position, but there are at
 * most YOLOV8_MAX_SCALES of them to walk.
 */
typedef struct
{
	const yolov8_tail_ctx_t* ctx;
	const yolov8_scale_t*    scales;
	int                      nscales;
	float*                   out;
	size_t                   na;
	size_t                   tiles_before[YOLOV8_MAX_SCALES];
	size_t                   anchors_before[YOLOV8_MAX_SCALES];
	yolov8_prof_t*           prof; /* NULL unless VAISW_NEON_PROFILE is set */
	yolov8_cand_t*           cand; /* collecting NMS candidates rather than writing out */
	int*                     count;
	int                      tw; /* anchors per tile: CAND_TILE_ANCHORS collecting, else TILE_ANCHORS */
} tail_work_t;

/*
 * Tiles are cut along rows: a row of W anchors is ceil(W / TILE_ANCHORS)
 * tiles. TILE_ANCHORS being a multiple of 16, no tile starts inside a 16-wide
 * block of the blocked layouts, so no block's lines are read by two tiles,
 * and no run has to start mid-block.
 */
static inline size_t tiles_per_row(int W, int tw) { return ((size_t)W + (size_t)tw - 1) / (size_t)tw; }

static inline size_t scale_tiles(const yolov8_scale_t* sc, int tw)
{
	return (size_t)sc->grid_h * tiles_per_row(sc->grid_w, tw);
}

static inline void tile_span(const yolov8_scale_t* sc, int tw, size_t t, size_t* pos0, int* n)
{
	const size_t tpr  = tiles_per_row(sc->grid_w, tw);
	const size_t y    = t / tpr;
	const size_t x0   = (t % tpr) * (size_t)tw;
	const size_t left = (size_t)sc->grid_w - x0;

	*pos0 = y * (size_t)sc->grid_w + x0;
	*n    = (int)(left < (size_t)tw ? left : (size_t)tw);
}

static void tail_tile(void* arg, size_t idx, int part)
{
	const tail_work_t* const w = (const tail_work_t*)arg;

	int s = 0;
	while (s + 1 < w->nscales && idx >= w->tiles_before[s + 1])
		s++;

	const yolov8_scale_t* const sc = &w->scales[s];
	size_t                      pos0;
	int                         n;

	tile_span(sc, w->tw, idx - w->tiles_before[s], &pos0, &n);

	const size_t anchor = w->anchors_before[s] + pos0;

	yolov8_prof_part_t* const prof = w->prof != NULL ? &w->prof->part[part] : NULL;

	if (w->cand != NULL)
		w->count[idx] = candidate_tile(w->ctx, sc, s, pos0, n, anchor, w->cand + anchor);
	else if (w->ctx->cfg.score_select)
	{
		if (prof != NULL)
			selected_tile_prof(w->ctx, sc, s, pos0, n, anchor, w->na, w->out, prof);
		else
			selected_tile(w->ctx, sc, s, pos0, n, anchor, w->na, w->out);
	}
	else
	{
		if (prof != NULL)
			dense_tile_prof(w->ctx, sc, s, pos0, n, anchor, w->na, w->out, prof);
		else
			dense_tile(w->ctx, sc, s, pos0, n, anchor, w->na, w->out);
	}
}

static size_t plan_tiles(tail_work_t* work, const yolov8_scale_t* scales, int nscales, int tw)
{
	size_t tiles   = 0;
	size_t anchors = 0;

	for (int s = 0; s < nscales; s++)
	{
		const size_t hw = (size_t)scales[s].grid_h * (size_t)scales[s].grid_w;

		if (work != NULL)
		{
			work->tiles_before[s]   = tiles;
			work->anchors_before[s] = anchors;
		}

		tiles += scale_tiles(&scales[s], tw);
		anchors += hw;
	}
	if (work != NULL)
	{
		work->na = anchors;
		work->tw = tw;
	}

	return tiles;
}

size_t yolov8_tail_num_tiles(const yolov8_scale_t* scales, int nscales)
{
	/* An upper bound for both paths: the narrower tiles are the more. */
	return plan_tiles(NULL, scales, nscales, TILE_ANCHORS);
}

/*
 * Several images as one job: item idx is tile idx % tiles of image
 * idx / tiles. The images of a batch are cut the same way, so one tile count
 * serves them all, and one fork and one join serve the whole batch rather than
 * one per image, the cores moving straight on to the next image instead of
 * waiting for each other at the end of each.
 */
typedef struct
{
	tail_work_t w[YOLOV8_MAX_BATCH];
	size_t      tiles;
} batch_work_t;

static void batch_tile(void* arg, size_t idx, int part)
{
	const batch_work_t* const b = (const batch_work_t*)arg;

	tail_tile((void*)&b->w[idx / b->tiles], idx % b->tiles, part);
}

/* Tile by tile in anchor order, each run moving down onto the space the
 * anchors before it did not fill, so the result is in anchor order. */
static size_t compact_candidates(const tail_work_t* work, const yolov8_scale_t* scales, int nscales)
{
	size_t n = 0;

	for (int s = 0; s < nscales; s++)
	{
		const size_t ntiles = scale_tiles(&scales[s], work->tw);

		for (size_t t = 0; t < ntiles; t++)
		{
			size_t pos0;
			int    tn;

			tile_span(&scales[s], work->tw, t, &pos0, &tn);

			const size_t first = work->anchors_before[s] + pos0;
			const size_t found = (size_t)work->count[work->tiles_before[s] + t];

			if (found != 0 && first != n)
				memmove(work->cand + n, work->cand + first, found * sizeof(*work->cand));
			n += found;
		}
	}

	return n;
}

int yolov8_tail_candidates(const yolov8_tail_ctx_t* ctx,
                           const yolov8_scale_t*    scales,
                           int                      nscales,
                           int                      nimg,
                           yolov8_cand_t* const*    cand,
                           int* const*              count,
                           size_t*                  ncand)
{
	batch_work_t  batch;
	batch_work_t* work = &batch;

	if (nimg <= 0 || nimg > YOLOV8_MAX_BATCH)
		return -1;

	for (int b = 0; b < nimg; b++)
	{
		tail_work_t* const w = &work->w[b];

		memset(w, 0, sizeof(*w));
		w->ctx      = ctx;
		w->scales   = scales + (size_t)b * (size_t)nscales;
		w->nscales  = nscales;
		w->cand     = cand[b];
		w->count    = count[b];
		work->tiles = plan_tiles(w, w->scales, nscales, CAND_TILE_ANCHORS);
	}

	yolov8_parallel_for(work->tiles * (size_t)nimg, batch_tile, work);

	for (int b = 0; b < nimg; b++)
		ncand[b] = compact_candidates(&work->w[b], work->w[b].scales, nscales);

	return 0;
}

int yolov8_tail_neon_batch(const yolov8_tail_ctx_t* ctx,
                           const yolov8_scale_t*    scales,
                           int                      nscales,
                           int                      nimg,
                           float* const*            out)
{
	batch_work_t  batch;
	batch_work_t* work = &batch;

	if (nimg <= 0 || nimg > YOLOV8_MAX_BATCH)
		return -1;

	for (int b = 0; b < nimg; b++)
	{
		tail_work_t* const w = &work->w[b];

		memset(w, 0, sizeof(*w));
		w->ctx      = ctx;
		w->scales   = scales + (size_t)b * (size_t)nscales;
		w->nscales  = nscales;
		w->out      = out[b];
		work->tiles = plan_tiles(w, w->scales, nscales, TILE_ANCHORS);
	}

	yolov8_parallel_for(work->tiles * (size_t)nimg, batch_tile, work);

	return 0;
}

const int8_t* yolov8_tail_class_row(const yolov8_scale_t* sc, int nc, int gy, int gx, int8_t* scratch)
{
	const int8_t* const pc = fetch_row(&sc->cls, sc->grid_w, gy, gx, nc, scratch);

	if (pc != NULL)
		return pc;

	for (int j = 0; j < nc; j++)
		scratch[j] = yolov8_plane_get(&sc->cls, sc->grid_w, gy, gx, j);
	return scratch;
}

void yolov8_tail_neon(const yolov8_tail_ctx_t* ctx,
                      const yolov8_scale_t*    scales,
                      int                      nscales,
                      float*                   out,
                      yolov8_prof_t*           prof)
{
	tail_work_t work;

	if (prof != NULL)
		memset(prof, 0, sizeof(*prof));

	memset(&work, 0, sizeof(work));
	work.ctx     = ctx;
	work.scales  = scales;
	work.nscales = nscales;
	work.out     = out;
	work.prof    = prof;

	const size_t tiles = plan_tiles(&work, scales, nscales, TILE_ANCHORS);

	const int nparts = yolov8_parallel_for(tiles, tail_tile, &work);

	if (prof != NULL)
		prof->nparts = nparts;
}
