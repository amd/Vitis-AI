/******************************************************************************
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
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
 ******************************************************************************/
#pragma once

#include <cstdint>
#include <string>

#include "opencv_includes.hpp"

#include "vlm_model.hpp"

/**
 * @brief Gemma 3 with a still image, including Gemma 3 4B.
 *
 * The vision graph must include the SigLIP tower and the multimodal projector.
 * It returns 256 image rows whose width matches the decoder. The vision graph
 * and the token embedder run through GraphRunner (VART). The decoder runs
 * through VartLlmContext.
 */
class Gemma3 : public VlmModel {
 public:
  /**
   * @brief Check the Gemma canvas, the 256 image rows, and the chat token ids.
   * Assumes model-type is gemma3 and prompt-format is gemma.
   * Mean and std come from preprocess-config. The canvas comes from the vision graph's pixel_values shape.
   */
  explicit Gemma3(const VlmConfig& config);

 protected:
  /**
   * @brief Gemma vision step. Resizes to the canvas, writes pixel_values,
   * runs the vision graph, and returns image-features.
   */
  const vart::NpuTensor& PreprocessAndRunVision(const cv::Mat& rgb) override;
  /**
   * @brief Gemma prefill step. Builds the Gemma turn and embeds the ids.
   * A non-null features pointer also inserts 256 <image_soft_token> placeholders and copies
   * those rows over them. A null pointer is a text turn.
   */
  LlmInput BuildPrefillInputs(const vart::NpuTensor* features, const std::string& question) override;
  /** @brief Gemma decode step. One embedding row. */
  LlmInput BuildDecodeInputs(int32_t token) override;

 private:
  struct Spec {
    float mean[3] = {0.5f, 0.5f, 0.5f};
    float stdev[3] = {0.5f, 0.5f, 0.5f};
    int height = 0;
    int width = 0;
  };

  /** @brief Pack a normalized RGB image as NCHW or NHWC, matching the vision input shape. */
  std::vector<float> PackImage(const cv::Mat& image) const;
  Spec spec_;
  std::string pixelName_;
  llm_tokenizer::TokenId imageToken_ = -1;
  bool channelsLast_ = false;
};
