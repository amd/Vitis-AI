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
#include <vector>

#include "opencv_includes.hpp"

#include "vlm_model.hpp"

/** @brief Qwen2.5-VL. The constructor checks model-type and the compiled graphs. */
class QwenVl : public VlmModel {
 public:
  /**
   * @brief Check the compiled vision patch count, derive the square canvas, and check token ids.
   * Assumes model-type is qwen2.5-vl or qwen3-vl and prompt-format is chatml.
   * Patch, merge, and temporal sizes are fixed per model. Mean and std come from preprocess-config, with defaults.
   * The compiled pixel_values width must equal 3 * temporal * patch * patch.
   */
  explicit QwenVl(const VlmConfig& config);

 protected:
  /**
   * @brief Qwen vision step. Stretches to the canvas, packs pixel_values,
   * runs the vision graph, and returns image-features.
   */
  const vart::NpuTensor& PreprocessAndRunVision(const cv::Mat& rgb) override;
  /**
   * @brief Qwen prefill step. Builds ChatML, embeds the ids, and writes M-RoPE position ids.
   * A non-null features pointer also inserts the vision placeholder and copies those rows
   * over <|image_pad|>. A null pointer is a text turn.
   */
  LlmInput BuildPrefillInputs(const vart::NpuTensor* features, const std::string& question) override;
  /** @brief Qwen decode step. One embedding row and the next M-RoPE position on all three planes. */
  LlmInput BuildDecodeInputs(int32_t token) override;

 private:
  struct Spec {
    int patch = 0;
    float mean[3] = {0.f, 0.f, 0.f};
    float stdev[3] = {1.f, 1.f, 1.f};
    int merge = 0;
    int temporal = 0;
    int height = 224;
    int width = 224;
  };

  /** @brief Merge-block rows. Expects a float RGB image already resized to the canvas. A still is repeated temporal frames. */
  std::vector<float> PackPatches(const cv::Mat& image) const;
  /**
   * @brief Fill the three M-RoPE planes.
   * Expects ids to contain exactly @p expectedPads copies of <|image_pad|>.
   * A text turn passes 0. Returns the position of the next text token.
   */
  int BuildMropePositions(const std::vector<llm_tokenizer::TokenId>& ids, std::vector<int64_t>& time,
                std::vector<int64_t>& height, std::vector<int64_t>& width, int expectedPads) const;
  /** @brief Copy the three planes into a [3, 1, seq] position-ids tensor. Unused positions stay zero. */
  void WriteMropePositions(vart::NpuTensor& dst, const std::vector<int64_t>& time, const std::vector<int64_t>& height,
                           const std::vector<int64_t>& width) const;

  Spec spec_;
  std::string pixelName_;
  std::string positionName_;
  llm_tokenizer::TokenId imagePad_ = -1;
  int mergedWidth_ = 0;
  int imageTokens_ = 0;
  vart::NpuTensor prefillPosition_;
  vart::NpuTensor decodePosition_;
  int nextPosition_ = 0;
  /* DeepStack wiring, read from JSON. Empty when the model has no DeepStack. */
  std::vector<std::string> deepstackOutputs_;
  std::vector<std::string> deepstackInputs_;
  /** @brief Write each DeepStack level's vision rows into its zeroed overlay at the image-pad rows. */
  void WriteDeepstackRows(const std::vector<llm_tokenizer::TokenId>& ids);
  /** @brief Zero the DeepStack overlays for one phase. */
  void ZeroDeepstackInputs(bool isPrefill);
};
