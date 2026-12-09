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
 * The NEON code of the YOLOX tail, every intrinsic and asm block of the kernel
 * in one place; decode.c and nms.c only orchestrate. Each primitive has a
 * scalar fallback producing bit-identical results, which is what the kernel
 * runs off aarch64 and what the NEON paths are validated against:
 *
 *   yolox_device_copy   uncached NPU memory -> cache, 4 x 64-byte ld1 in flight
 *   yolox_screen_rows   integer gate on the objectness code, then vmaxv/vminv
 *                       over the class codes of the few anchors it lets through
 *   yolox_dequant_row   int8 -> float, 16 codes a step (vmovl, vcvtq, vmulq)
 *   yolox_class_ties    4-wide products compared with vceqq into a class mask
 *   yolox_iou_any       onnxruntime's IoU test against 4 selected boxes at a time
 *
 * Exactness: the conversions (vcvtq_f32_s32 of an int8) are exact and every
 * float operation is a single IEEE multiply, as in the scalar code and in the
 * graph; nothing here is fused or reassociated.
 */

#pragma GCC optimize("fp-contract=off")

#include "yolox_tail.h"

#include <string.h>

/* -DYOLOX_TAIL_SCALAR builds the scalar paths on aarch64 too: the reference the
 * NEON paths are tested against. */
#if defined(__aarch64__) && !defined(YOLOX_TAIL_SCALAR)
#include <arm_neon.h>
#define HAVE_NEON 1
#else
#define HAVE_NEON 0
#endif

/*
 * On boards where NPU buffers are Device memory each load is its own bus
 * transaction whatever its width, and unaligned vector accesses fault. Bytes go
 * one by one up to a 16-byte boundary of src, then in the shape the core reads
 * best (yolox_device_loads_set):
 *   lines: an A72 keeps up to four independent 64-byte ld1 in flight (about
 *          1 GB/s per core against 0.35 GB/s one at a time), so lines go four at
 *          a time into v16-v31 and are stored once all are issued;
 *   pairs: an A53 splits an ld1 of four registers into 16-byte accesses issued
 *          one after the other; 32-byte ldp q pairs read 0.27 GB/s against 0.07.
 */
static int device_pairs;

void yolox_device_loads_set(int pairs) { __atomic_store_n(&device_pairs, pairs ? 1 : 0, __ATOMIC_RELAXED); }

void yolox_device_copy(int8_t* dst, const int8_t* src, size_t len)
{
	size_t i = 0;
#if HAVE_NEON
	for (; i < len && (((uintptr_t)(src + i)) & 15u) != 0; i++)
		dst[i] = src[i];
	if (__atomic_load_n(&device_pairs, __ATOMIC_RELAXED))
	{
		for (; i + 32 <= len; i += 32)
		{
			int8x16_t v0, v1;
			__asm__ volatile("ldp %q0, %q1, [%2]" : "=w"(v0), "=w"(v1) : "r"(src + i) : "memory");
			vst1q_s8(dst + i, v0);
			vst1q_s8(dst + i + 16, v1);
		}
	}
	else
	{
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
			register int8x16_t v0 __asm__("v16");
			register int8x16_t v1 __asm__("v17");
			register int8x16_t v2 __asm__("v18");
			register int8x16_t v3 __asm__("v19");
			__asm__ volatile("ld1 {v16.16b, v17.16b, v18.16b, v19.16b}, [%4]"
			                 : "=w"(v0), "=w"(v1), "=w"(v2), "=w"(v3)
			                 : "r"(src + i)
			                 : "memory");
			vst1q_s8(dst + i + 0, v0);
			vst1q_s8(dst + i + 16, v1);
			vst1q_s8(dst + i + 32, v2);
			vst1q_s8(dst + i + 48, v3);
		}
	}
	for (; i + 16 <= len; i += 16)
		vst1q_s8(dst + i, vld1q_s8(src + i));
#endif
	for (; i < len; i++)
		dst[i] = src[i];
}

/* Largest of n >= 1 codes. NEON: 16 a load, the remainder as one overlapping
 * load (a maximum does not mind seeing a code twice), one vmaxv. */
static inline int class_max(const int8_t* pc, int n)
{
#if HAVE_NEON
	if (n >= 16)
	{
		int8x16_t m = vld1q_s8(pc);
		int       j = 16;

		for (; j + 16 <= n; j += 16)
			m = vmaxq_s8(m, vld1q_s8(pc + j));
		if (j < n)
			m = vmaxq_s8(m, vld1q_s8(pc + n - 16));
		return vmaxvq_s8(m);
	}
#endif
	int m = pc[0];
	for (int j = 1; j < n; j++)
		m = pc[j] > m ? pc[j] : m;
	return m;
}

static inline int class_min(const int8_t* pc, int n)
{
#if HAVE_NEON
	if (n >= 16)
	{
		int8x16_t m = vld1q_s8(pc);
		int       j = 16;

		for (; j + 16 <= n; j += 16)
			m = vminq_s8(m, vld1q_s8(pc + j));
		if (j < n)
			m = vminq_s8(m, vld1q_s8(pc + n - 16));
		return vminvq_s8(m);
	}
#endif
	int m = pc[0];
	for (int j = 1; j < n; j++)
		m = pc[j] < m ? pc[j] : m;
	return m;
}

/*
 * The screen. The objectness code alone decides most anchors: through the
 * gate table it gives the class code the anchor would need, and when no code
 * can reach it (obj too small, which is nearly every anchor of a frame) the
 * class codes are not even read. Otherwise one vmaxv (vminv for a negative
 * obj) settles it in integers, and only a passing anchor computes its score:
 * dq(obj) * dq(best code), the product the graph's ReduceMax returns.
 */
int yolox_screen_rows(const yolox_tail_ctx_t* ctx,
                      int                     s,
                      const int8_t*           row0,
                      size_t                  stride,
                      int                     n,
                      int16_t*                hit,
                      float*                  best)
{
	const int16_t* const gate = ctx->gate[s];
	const float* const   dq   = ctx->dq_lut[s];
	const int            nc   = ctx->cfg.nc;
	const int8_t*        r    = row0;
	int                  k    = 0;

	for (int i = 0; i < n; i++, r += stride)
	{
		const int o = r[4];
		const int g = gate[o + 128];
		int       c;

		if (o > 0)
		{
			if (g > 127 || (c = class_max(r + 5, nc)) < g)
				continue;
		}
		else if (o < 0)
		{
			if (g < -128 || (c = class_min(r + 5, nc)) > g)
				continue;
		}
		else
			continue;

		hit[k]  = (int16_t)i;
		best[k] = dq[o + 128] * dq[c + 128];
		k++;
	}
	return k;
}

void yolox_dequant_row(const int8_t* q, int n, float dequant, float* out)
{
	int i = 0;
#if HAVE_NEON
	const float32x4_t d = vdupq_n_f32(dequant);

	for (; i + 16 <= n; i += 16)
	{
		const int8x16_t v  = vld1q_s8(q + i);
		const int16x8_t lo = vmovl_s8(vget_low_s8(v));
		const int16x8_t hi = vmovl_high_s8(v);

		vst1q_f32(out + i + 0, vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(lo))), d));
		vst1q_f32(out + i + 4, vmulq_f32(vcvtq_f32_s32(vmovl_high_s16(lo)), d));
		vst1q_f32(out + i + 8, vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(hi))), d));
		vst1q_f32(out + i + 12, vmulq_f32(vcvtq_f32_s32(vmovl_high_s16(hi)), d));
	}
#endif
	for (; i < n; i++)
		out[i] = (float)q[i] * dequant;
}

#if HAVE_NEON
/* Four lanes of obj * dq(code) == best, as the low 4 bits of the result. */
static inline unsigned tie_bits4(int32x4_t q, float32x4_t d, float32x4_t obj, float32x4_t best)
{
	static const uint32_t lane_bit[4] = { 1, 2, 4, 8 };

	const float32x4_t p = vmulq_f32(obj, vmulq_f32(vcvtq_f32_s32(q), d));
	return vaddvq_u32(vandq_u32(vceqq_f32(p, best), vld1q_u32(lane_bit)));
}
#endif

int yolox_class_ties(const int8_t* cls,
                     int           nc,
                     float         dequant,
                     float         obj,
                     float         best,
                     uint64_t      mask[2],
                     int*          first)
{
	int c = 0;

	mask[0] = mask[1] = 0;

#if HAVE_NEON
	const float32x4_t d = vdupq_n_f32(dequant);
	const float32x4_t o = vdupq_n_f32(obj);
	const float32x4_t b = vdupq_n_f32(best);

	/* 16 classes a step; c stays a multiple of 16, so a step never straddles
	 * the two words of the mask. */
	for (; c + 16 <= nc; c += 16)
	{
		const int8x16_t v  = vld1q_s8(cls + c);
		const int16x8_t lo = vmovl_s8(vget_low_s8(v));
		const int16x8_t hi = vmovl_high_s8(v);

		const uint64_t bits = (uint64_t)tie_bits4(vmovl_s16(vget_low_s16(lo)), d, o, b)
		                      | (uint64_t)tie_bits4(vmovl_high_s16(lo), d, o, b) << 4
		                      | (uint64_t)tie_bits4(vmovl_s16(vget_low_s16(hi)), d, o, b) << 8
		                      | (uint64_t)tie_bits4(vmovl_high_s16(hi), d, o, b) << 12;

		mask[c >> 6] |= bits << (c & 63);
	}
#endif
	for (; c < nc; c++)
		if (obj * ((float)cls[c] * dequant) == best)
			mask[c >> 6] |= 1ull << (c & 63);

	*first = mask[0] ? __builtin_ctzll(mask[0]) : mask[1] ? 64 + __builtin_ctzll(mask[1]) : -1;
	return __builtin_popcountll(mask[0]) + __builtin_popcountll(mask[1]);
}

/*
 * onnxruntime's SuppressByIOU against selected boxes j < n, 4 at a time. Each
 * lane does the scalar arithmetic in the scalar order; the early returns become
 * masks: boxes are finite, so `!(a <= b)` is `a > b`, and where vmaxq/vminq may
 * pick the other zero than std::max/min the difference is zero and the test
 * fails either way. A candidate with area <= 0 is never suppressed.
 */
int yolox_iou_any(const yolox_box_t* c, const yolox_boxes_t* sel, size_t n, float iou_threshold)
{
	size_t j = 0;

	if (!(c->area > 0.0f))
		return 0;
#if HAVE_NEON
	const float32x4_t cx0 = vdupq_n_f32(c->x_min), cx1 = vdupq_n_f32(c->x_max);
	const float32x4_t cy0 = vdupq_n_f32(c->y_min), cy1 = vdupq_n_f32(c->y_max);
	const float32x4_t ca = vdupq_n_f32(c->area), thr = vdupq_n_f32(iou_threshold), zero = vdupq_n_f32(0.0f);

	for (; j + 4 <= n; j += 4)
	{
		const float32x4_t ix0 = vmaxq_f32(cx0, vld1q_f32(sel->x_min + j));
		const float32x4_t ix1 = vminq_f32(cx1, vld1q_f32(sel->x_max + j));
		const float32x4_t iy0 = vmaxq_f32(cy0, vld1q_f32(sel->y_min + j));
		const float32x4_t iy1 = vminq_f32(cy1, vld1q_f32(sel->y_max + j));
		const float32x4_t sa  = vld1q_f32(sel->area + j);
		const float32x4_t in  = vmulq_f32(vsubq_f32(ix1, ix0), vsubq_f32(iy1, iy0));
		const float32x4_t un  = vsubq_f32(vaddq_f32(ca, sa), in);
		uint32x4_t        m   = vandq_u32(vcgtq_f32(ix1, ix0), vcgtq_f32(iy1, iy0));
		m                     = vandq_u32(m, vandq_u32(vcgtq_f32(in, zero), vcgtq_f32(sa, zero)));
		m                     = vandq_u32(m, vcgtq_f32(un, zero));
		m                     = vandq_u32(m, vcgtq_f32(vdivq_f32(in, un), thr));
		if (vmaxvq_u32(m) != 0)
			return 1;
	}
#endif
	for (; j < n; j++)
	{
		const float ix0 = c->x_min < sel->x_min[j] ? sel->x_min[j] : c->x_min; /* std::max */
		const float ix1 = sel->x_max[j] < c->x_max ? sel->x_max[j] : c->x_max; /* std::min */
		if (ix1 <= ix0)
			continue;
		const float iy0 = c->y_min < sel->y_min[j] ? sel->y_min[j] : c->y_min;
		const float iy1 = sel->y_max[j] < c->y_max ? sel->y_max[j] : c->y_max;
		if (iy1 <= iy0)
			continue;
		const float in = (ix1 - ix0) * (iy1 - iy0);
		if (in <= 0.0f)
			continue;
		const float un = c->area + sel->area[j] - in;
		if (sel->area[j] <= 0.0f || un <= 0.0f)
			continue;
		if (in / un > iou_threshold)
			return 1;
	}
	return 0;
}
