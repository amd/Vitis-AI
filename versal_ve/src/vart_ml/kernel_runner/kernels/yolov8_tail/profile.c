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

#include "profile.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int yolov8_prof_enabled(void)
{
	const char* on = getenv("VAISW_NEON_PROFILE");

	return on != NULL && on[0] != '\0' && on[0] != '0';
}

uint64_t yolov8_prof_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void yolov8_prof_merge(yolov8_prof_total_t* total, const yolov8_prof_t* frame, uint64_t wall_ns)
{
	/* The runtime pipelines inferences, so two frames can be in here at once
	 * and land on the same slots. Relaxed is enough: nothing reads these until
	 * the node is released. */
#define MERGE(field) __atomic_fetch_add(&total->part[p].field, frame->part[p].field, __ATOMIC_RELAXED)

	for (int p = 0; p < frame->nparts; p++)
	{
		MERGE(total_ns);
		MERGE(clear_ns);
		MERGE(screen_ns);
		MERGE(decode_ns);
		MERGE(classes_ns);
		MERGE(flush_ns);
		MERGE(tiles);
		MERGE(anchors);
		MERGE(anchors_decoded);
	}
#undef MERGE

	if (frame->nparts > total->nparts)
		total->nparts = frame->nparts;

	__atomic_fetch_add(&total->wall_ns, wall_ns, __ATOMIC_RELAXED);
	__atomic_fetch_add(&total->frames, 1, __ATOMIC_RELAXED);
}

static void line(const char* what, uint64_t ns, uint64_t frames, uint64_t of)
{
	const double us    = frames ? (double)ns / 1000.0 / (double)frames : 0.0;
	const double share = of ? 100.0 * (double)ns / (double)of : 0.0;

	fprintf(stderr, "[NEON PROF]   %-22s %10.1f us/frame  %5.1f%%\n", what, us, share);
}

void yolov8_prof_report(const yolov8_prof_total_t* total, const char* name, int score_select)
{
	yolov8_prof_part_t sum     = { 0 };
	uint64_t           busiest = 0;

	if (total->frames == 0)
		return;

	for (int p = 0; p < total->nparts; p++)
	{
		const yolov8_prof_part_t* const q = &total->part[p];

		sum.total_ns += q->total_ns;
		sum.clear_ns += q->clear_ns;
		sum.screen_ns += q->screen_ns;
		sum.decode_ns += q->decode_ns;
		sum.classes_ns += q->classes_ns;
		sum.flush_ns += q->flush_ns;
		sum.tiles += q->tiles;
		sum.anchors += q->anchors;
		sum.anchors_decoded += q->anchors_decoded;

		if (q->total_ns > busiest)
			busiest = q->total_ns;
	}

	fprintf(stderr,
	        "[NEON PROF] %s (%s): %llu frames on %d threads\n",
	        name,
	        score_select ? "thresholded" : "dense",
	        (unsigned long long)total->frames,
	        total->nparts);

	/* Shares are of the CPU time the tiles took, which is more than the wall
	 * time by however many threads were working. */
	const uint64_t claimed = sum.clear_ns + sum.screen_ns + sum.decode_ns + sum.classes_ns + sum.flush_ns;
	/*
	 * Whatever a tile did that no phase claimed: stepping the anchors, and on
	 * a layout with no blocked screen the per-anchor class scan as well, which
	 * is too cheap per anchor to time without timing the clock instead.
	 */
	const uint64_t other = sum.total_ns > claimed ? sum.total_ns - claimed : 0;

	line("clear", sum.clear_ns, total->frames, sum.total_ns);
	if (score_select)
		line("screen (reject)", sum.screen_ns, total->frames, sum.total_ns);
	line("decode (DFL)", sum.decode_ns, total->frames, sum.total_ns);
	line("classes (sigmoid)", sum.classes_ns, total->frames, sum.total_ns);
	line("flush (transpose out)", sum.flush_ns, total->frames, sum.total_ns);
	line("other (anchor walk)", other, total->frames, sum.total_ns);
	line("all tiles, CPU time", sum.total_ns, total->frames, sum.total_ns);

	fprintf(stderr,
	        "[NEON PROF]   %-22s %10.1f us/frame\n",
	        "wall in the kernel",
	        (double)total->wall_ns / 1000.0 / (double)total->frames);

	if (total->nparts > 1 && busiest > 0)
		fprintf(stderr,
		        "[NEON PROF]   %-22s %9.1f%%  (slowest thread holds %.1f%% of the work)\n",
		        "thread balance",
		        100.0 * (double)sum.total_ns / (double)(busiest * (uint64_t)total->nparts),
		        100.0 * (double)busiest / (double)sum.total_ns);

	if (sum.anchors)
		fprintf(stderr,
		        "[NEON PROF]   %-22s %llu of %llu per frame (%.2f%%)\n",
		        "anchors decoded",
		        (unsigned long long)(sum.anchors_decoded / total->frames),
		        (unsigned long long)(sum.anchors / total->frames),
		        100.0 * (double)sum.anchors_decoded / (double)sum.anchors);

	fprintf(stderr, "[NEON PROF]   note: timing itself costs a few percent of the figures above\n");
}
