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
 * The NEON code of the YOLOv5 tail: every intrinsic and asm block of the kernel
 * is here; decode.c and nms.c only orchestrate. Each primitive has a scalar path
 * producing bit-identical results, which is what the kernel runs off aarch64 and
 * what the NEON paths are validated against:
 *
 *   yolov5_device_copy   NPU memory -> cache, 64-byte ld1, 16-byte aligned
 *   yolov5_lut_row       table lookups, 4 per vst1q_f32
 *   yolov5_class_scores  obj * cls, 4 products per vmulq_f32, vmaxq/vmaxvq for the best
 *   yolov5_class_ties    vceqq_f32 against the best, as bits of a mask
 *   yolov5_scale_row     keep * row, vmulq_f32
 *   yolov5_screen        integer gate on the objectness code, then vmaxvq_s8 over
 *                        the class codes of the boxes it lets through
 *   yolov5_iou_any       ORT's IoU test against 4 selected boxes at a time
 *
 * Exactness: each lane does the scalar IEEE operation (one multiply, or a
 * max/compare of values that are never NaN), nothing is fused or reassociated.
 */

#pragma GCC optimize("fp-contract=off")

#include "yolov5_tail.h"

#include <string.h>

/* -DYOLOV5_TAIL_SCALAR builds the scalar paths on aarch64 too: the reference the
 * NEON paths are tested against. */
#if defined(__aarch64__) && !defined(YOLOV5_TAIL_SCALAR)
#include <arm_neon.h>
#define HAVE_NEON 1
#else
#define HAVE_NEON 0
#endif

/*
 * How device memory is read (layer 3, measured on yolov8_tail):
 *   lines: out-of-order cores (A72) keep several Device loads in flight when they
 *          write different registers: four independent 64-byte ld1 per round read
 *          ~1.0 GB/s per core against 0.35 one at a time (VEK280).
 *   pairs: in-order cores (A53) split a 64-byte ld1 into 16-byte accesses issued
 *          one after the other; 32-byte ldp q pairs read ~0.27 GB/s against 0.07
 *          (ZCU104).
 * Chosen once by yolov5_device_loads_init(); both copy the same bytes.
 */
static int device_pairs; /* 0: lines, 1: pairs */

void yolov5_device_loads_set(int pairs) { __atomic_store_n(&device_pairs, pairs ? 1 : 0, __ATOMIC_RELAXED); }

/*
 * Device memory faults on unaligned vector accesses: bytes up to a 16-byte
 * boundary of src, then the chosen load shape, 16-byte loads, bytes.
 */
void yolov5_device_copy(int8_t* dst, const int8_t* src, size_t len)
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

/* Largest of n >= 1 codes; 16 a load, the remainder as one overlapping load
 * (a max does not mind seeing a code twice). */
static inline int max_code(const int8_t* q, int n)
{
#if HAVE_NEON
	if (n >= 16)
	{
		int8x16_t m = vld1q_s8(q);
		int       i = 16;
		for (; i + 16 <= n; i += 16)
			m = vmaxq_s8(m, vld1q_s8(q + i));
		if (i < n)
			m = vmaxq_s8(m, vld1q_s8(q + n - 16));
		return vmaxvq_s8(m);
	}
#endif
	int m = q[0];
	for (int i = 1; i < n; i++)
		if (q[i] > m)
			m = q[i];
	return m;
}

int yolov5_screen(const int8_t* codes, int nbox, int nch, int nc, const int16_t* gate, int32_t* hit)
{
	int n = 0;
	for (int i = 0; i < nbox; i++)
	{
		const int8_t* const q = codes + (size_t)i * (size_t)nch;
		const int           g = gate[(int)q[4] + 128];

		if (g > 127)
			continue; /* this objectness passes with no class code */
		if (max_code(q + 5, nc) >= g)
			hit[n++] = i;
	}
	return n;
}

int yolov5_line_lane_max(const int8_t* src, int lane, int8_t* out16)
{
#if HAVE_NEON
	int8x16x4_t v;
	if (__atomic_load_n(&device_pairs, __ATOMIC_RELAXED))
	{
		int8x16_t v0, v1, v2, v3;
		__asm__ volatile("ldp %q0, %q1, [%4]\n\t"
		                 "ldp %q2, %q3, [%4, #32]"
		                 : "=w"(v0), "=w"(v1), "=w"(v2), "=w"(v3)
		                 : "r"(src)
		                 : "memory");
		v.val[0] = v0, v.val[1] = v1, v.val[2] = v2, v.val[3] = v3;
	}
	else
	{
		register int8x16_t v0 __asm__("v16");
		register int8x16_t v1 __asm__("v17");
		register int8x16_t v2 __asm__("v18");
		register int8x16_t v3 __asm__("v19");
		__asm__ volatile("ld1 {v16.16b, v17.16b, v18.16b, v19.16b}, [%4]"
		                 : "=w"(v0), "=w"(v1), "=w"(v2), "=w"(v3)
		                 : "r"(src)
		                 : "memory");
		v.val[0] = v0, v.val[1] = v1, v.val[2] = v2, v.val[3] = v3;
	}
	/* bytes lane, lane + 4, ..., lane + 60 of the 64 */
	static const uint8_t step4[16] = { 0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60 };
	const int8x16_t      codes     = vqtbl4q_s8(v, vaddq_u8(vld1q_u8(step4), vdupq_n_u8((uint8_t)lane)));
	vst1q_s8(out16, codes);
	return vmaxvq_s8(codes);
#else
	int m = src[lane];
	for (int i = 0; i < 16; i++)
	{
		out16[i] = src[i * 4 + lane];
		if (out16[i] > m)
			m = out16[i];
	}
	return m;
#endif
}

#define LUT(q) lut[(int)(q) + 128]

void yolov5_lut_row(const int8_t* q, int n, const float* lut, float* out)
{
	int i = 0;
#if HAVE_NEON
	for (; i + 4 <= n; i += 4)
	{
		const float32x4_t v = { LUT(q[i + 0]), LUT(q[i + 1]), LUT(q[i + 2]), LUT(q[i + 3]) };
		vst1q_f32(out + i, v);
	}
#endif
	for (; i < n; i++)
		out[i] = LUT(q[i]);
}

float yolov5_class_scores(const int8_t* q, int nc, const float* lut, float obj, float* S)
{
	int i = 0;
#if HAVE_NEON
	if (nc >= 4)
	{
		const float32x4_t o     = vdupq_n_f32(obj);
		float32x4_t       m     = vdupq_n_f32(0.0f);
		int               first = 1;

		for (; i + 4 <= nc; i += 4)
		{
			const float32x4_t c = { LUT(q[i + 0]), LUT(q[i + 1]), LUT(q[i + 2]), LUT(q[i + 3]) };
			const float32x4_t p = vmulq_f32(o, c); /* obj * cls, Mul(obj, cls) */
			vst1q_f32(S + i, p);
			m     = first ? p : vmaxq_f32(m, p);
			first = 0;
		}
		float best = vmaxvq_f32(m);
		for (; i < nc; i++)
		{
			S[i] = obj * LUT(q[i]);
			if (S[i] > best)
				best = S[i];
		}
		return best;
	}
#endif
	float best = S[0] = obj * LUT(q[0]);
	for (i = 1; i < nc; i++)
	{
		S[i] = obj * LUT(q[i]);
		if (S[i] > best)
			best = S[i];
	}
	return best;
}

int yolov5_class_ties(const float* S, int nc, float best, uint64_t* mask)
{
	const int words = (nc + 63) / 64;
	int       n     = 0;
	int       i     = 0;

	memset(mask, 0, (size_t)words * sizeof(*mask));
#if HAVE_NEON
	const float32x4_t b    = vdupq_n_f32(best);
	const uint32x4_t  bits = { 1u, 2u, 4u, 8u };
	for (; i + 4 <= nc; i += 4)
	{
		const uint32x4_t eq = vceqq_f32(vld1q_f32(S + i), b);
		const uint64_t   m  = vaddvq_u32(vandq_u32(eq, bits));
		if (m != 0)
		{
			mask[i / 64] |= m << (i % 64);
			n += __builtin_popcountll(m);
		}
	}
#endif
	for (; i < nc; i++)
		if (S[i] == best)
		{
			mask[i / 64] |= 1ull << (i % 64);
			n++;
		}
	return n;
}

void yolov5_scale_row(const float* in, int n, float k, float* out)
{
	int i = 0;
#if HAVE_NEON
	const float32x4_t kv = vdupq_n_f32(k);
	for (; i + 4 <= n; i += 4)
		vst1q_f32(out + i, vmulq_f32(kv, vld1q_f32(in + i)));
#endif
	for (; i < n; i++)
		out[i] = k * in[i];
}

/*
 * ORT's SuppressByIOU against selected boxes j < n, 4 at a time. Each lane does
 * the scalar arithmetic in the scalar order; the early returns become masks:
 * with finite boxes `!(a <= b)` is `a > b`, and where vmaxq/vminq could pick a
 * zero of the other sign than std::max/min, the difference is zero and the
 * test fails either way.
 */
int yolov5_iou_any(const yolov5_box_t* c, const yolov5_boxes_t* sel, int n, float iou_threshold)
{
	int j = 0;
#if HAVE_NEON
	const float32x4_t cx0 = vdupq_n_f32(c->x_min), cx1 = vdupq_n_f32(c->x_max);
	const float32x4_t cy0 = vdupq_n_f32(c->y_min), cy1 = vdupq_n_f32(c->y_max);
	const float32x4_t ca = vdupq_n_f32(c->area), thr = vdupq_n_f32(iou_threshold), zero = vdupq_n_f32(0.0f);
	const int         ca_ok = c->area > 0.0f;

	for (; ca_ok && j + 4 <= n; j += 4)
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
	if (!ca_ok)
		return 0; /* area1 <= 0: ORT never suppresses this candidate */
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
		if (c->area <= 0.0f || sel->area[j] <= 0.0f || un <= 0.0f)
			continue;
		if (in / un > iou_threshold)
			return 1;
	}
	return 0;
}
