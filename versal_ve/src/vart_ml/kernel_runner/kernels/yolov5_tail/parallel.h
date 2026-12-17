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
 * A worker pool private to this kernel.
 *
 * The runtime runs a CPU kernel node as one call on one thread, so without this the
 * kernel holds a single core while onnxruntime spreads the same tail over all
 * of them. Costing a third as much per core is then not enough to win: on a
 * board whose NPU is fast enough for the tail to be the critical path, four
 * cores of a slower implementation finish first.
 *
 * Items are handed out one at a time from a shared cursor rather than split up
 * front. With a score threshold the cost of a tile depends on how many
 * detections fall inside it, which is not known before the frame.
 */

#ifndef YOLOV5_PARALLEL_H
#define YOLOV5_PARALLEL_H

#include <stddef.h>

/*
 * `part` is the participant running the item, not the share the item came
 * from: after stealing those differ, and what a caller wants to key per-thread
 * state on is who is executing.
 */
/* Participants a job can have: `part` is always below this. */
#define YOLOV5_PARALLEL_MAX_PARTS 16

typedef void (*yolov5_parallel_fn)(void* arg, size_t item, int part);

/*
 * Calls fn(arg, i) for every i below nitems and returns once they have all
 * run. The submitting thread is one of the participants, so a pool that could
 * not start, or that is already busy with another frame, degrades to running
 * the whole thing here rather than failing or waiting.
 *
 * The pool starts on first use and is sized to the online cores, or to
 * VAISW_NEON_THREADS when that is set, which is how the split can be measured
 * against onnxruntime on a given board.
 *
 * Returns how many participants ran it, which is one when the pool declined.
 */
int yolov5_parallel_for(size_t nitems, yolov5_parallel_fn fn, void* arg);

#endif /* YOLOV5_PARALLEL_H */
