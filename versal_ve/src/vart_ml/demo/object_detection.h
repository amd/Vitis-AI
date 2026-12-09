/**
 * @file object_detection.h
 *
 * @copyright Copyright 2026 Advanced Micro Devices Inc.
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

#pragma once

#include <memory>
#include <vector>

#include <vart_ml_runner/vart_runner_factory.hpp>

struct options;

/**
 * @brief Timing and counts accumulated by postprocess_yolo_outputs().
 */
struct PostprocessStats
{
	std::vector<double> times_ms; // one per image
	size_t              nbDetections = 0;
	size_t              nc           = 0;
	bool                objectness   = false;
};

/**
 * @brief Validate the detection output shape, expected class count, and data type before inference.
 *
 * Expects [N, C, anchors] or [N, anchors, C], with exactly one of the last two dimensions matching
 * C, which is 4 + nc for a YOLOv8 head, or 5 + nc for a YOLOv5/YOLOX head with an objectness. The
 * class count defaults to 80; --classes specifies a COCO subset.
 */
int validate_yolo_output(const struct options& options, const std::vector<vart::NpuTensorInfo>& output_infos);

/**
 * @brief Print the postprocess time per image.
 *
 * @param options Program options
 * @param stats Statistics accumulated by postprocess_yolo_outputs()
 */
void print_postprocess_summary(const struct options& options, const PostprocessStats& stats);

/**
 * @brief Postprocess all retained output batches and optionally export COCO results after inference.
 *
 * Outputs contain center-xywh boxes in network input pixels, an objectness for YOLOv5/YOLOX heads,
 * then per-class scores. Applies score filtering and NMS, and records processing time per image.
 * The output of an NMS postprocess transform, best detections first then zeros, goes through as is.
 */
int postprocess_yolo_outputs(PostprocessStats&                                             stats,
                             const struct options&                                         options,
                             std::shared_ptr<vart::Runner>                                 runner,
                             const vart::NpuTensorInfo&                                    input_info,
                             const std::vector<vart::NpuTensorInfo>&                       output_infos,
                             const std::vector<std::vector<std::vector<vart::NpuTensor>>>& output_tensors);
