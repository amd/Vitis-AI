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
 * Where the tail spends its time, printed once per node when the model is
 * released. Off unless VAISW_NEON_PROFILE is set, and off means absent: the
 * tile functions are instantiated twice, once with a null accumulator, and
 * every clock read below folds out of that copy at compile time. The default
 * path runs the same instructions it did before this existed.
 *
 * Timing something this small is not free even when asked for. The dense pass
 * reads the clock twice per group of four anchors and the thresholded pass
 * twice per anchor it decodes, which is a few percent of a frame -- enough to
 * shift the totals slightly, not enough to change which phase dominates.
 */

#ifndef YOLOV8_PROFILE_H
#define YOLOV8_PROFILE_H

#include <stddef.h>
#include <stdint.h>

/* Matches the pool's participant limit. */
#define YOLOV8_PROF_MAX_PARTS 16

/*
 * One participant's tally. Padded to a cache line: these are written from the
 * hot loop by every thread at once, and sharing a line between two of them
 * would be measuring the profiler.
 */
typedef struct
{
	uint64_t total_ns __attribute__((aligned(64))); /* everything the participant spent in tiles */
	uint64_t clear_ns;                              /* zeroing the columns a tile owns */
	uint64_t screen_ns;                             /* the blocked class scan, when the layout has one */
	uint64_t decode_ns;                             /* DFL softmax and the box corners */
	uint64_t classes_ns;                            /* class sigmoids and the staged stores */
	uint64_t flush_ns;                              /* staged tile to the channel-major output */
	uint64_t tiles;
	uint64_t anchors;         /* anchors the participant looked at */
	uint64_t anchors_decoded; /* of those, the ones a threshold kept */
} yolov8_prof_part_t;

/* One frame's tally, on the caller's stack, merged into the totals after. */
typedef struct
{
	int                nparts;
	yolov8_prof_part_t part[YOLOV8_PROF_MAX_PARTS];
} yolov8_prof_t;

/* What one node accumulates over a run. */
typedef struct
{
	yolov8_prof_part_t part[YOLOV8_PROF_MAX_PARTS];
	int                nparts;
	uint64_t           wall_ns; /* wall time inside the kernel, summed over frames */
	uint64_t           frames;
} yolov8_prof_total_t;

/* Whether VAISW_NEON_PROFILE asks for this. Read once, at init. */
int yolov8_prof_enabled(void);

uint64_t yolov8_prof_now_ns(void);

/* Folds a frame into the totals. Safe against frames running concurrently. */
void yolov8_prof_merge(yolov8_prof_total_t* total, const yolov8_prof_t* frame, uint64_t wall_ns);

void yolov8_prof_report(const yolov8_prof_total_t* total, const char* name, int score_select);

#endif /* YOLOV8_PROFILE_H */
