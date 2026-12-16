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

/**
 * @brief Phi-3.5-vision-instruct with one still image.
 *
 * The vision graph must hold the CLIP ViT-L/14 tower, the HD feature transform (2x2 pooling, the
 * sub_GN and glb_GN separators), and the two-layer image projector. It takes the global crop and the
 * local crops, and returns every image row the decoder reads, in the order the Phi-3.5 model builds
 * them (hd_transform_order is sub_glb): the local rows, the glb_GN row, then the global image rows.
 * The rows are as wide as the decoder, and they are copied in the order the graph returns them.
 *
 * The compiled graph has a fixed number of crops, so the HD transform of the reference processor,
 * which picks a crop grid for each image, becomes one fixed grid. The grid comes from
 * preprocess-config.crop-grid, and the image is scaled to fit it and padded with white.
 */
class Phi3Vision : public VlmModel {
 public:
  /**
   * @brief Check the crop grid, the image row count, and the chat token ids.
   * Assumes model-type is phi3.5-vision and prompt-format is phi3.
   * Mean, std, and the crop grid come from preprocess-config. The crop count comes from the
   * vision graph's pixel_values shape and must equal rows * cols + 1.
   */
  explicit Phi3Vision(const VlmConfig& config);

 protected:
  /**
   * @brief Phi vision step. Builds the global and local crops, writes pixel_values,
   * runs the vision graph, and returns image-features.
   */
  const vart::NpuTensor& PreprocessAndRunVision(const cv::Mat& rgb) override;
  /**
   * @brief Phi prefill step. Builds the Phi-3 turn, tokenizes it in two parts, puts one placeholder
   * id per image row between them, and copies the image rows over those placeholders.
   * A null features pointer is a text turn.
   */
  LlmInput BuildPrefillInputs(const vart::NpuTensor* features, const std::string& question) override;
  /** @brief Phi decode step. One embedding row. */
  LlmInput BuildDecodeInputs(int32_t token) override;

 private:
  struct Spec {
    /* CLIP normalization, as in the Phi-3 image processor. */
    float mean[3] = {0.48145466f, 0.4578275f, 0.40821073f};
    float stdev[3] = {0.26862954f, 0.26130258f, 0.27577711f};
    /* Local crop grid. The canvas is gridRows * 336 high and gridCols * 336 wide. */
    int gridRows = 2;
    int gridCols = 2;
  };

  /** @brief Scale the image to fit the canvas, keep its aspect ratio, and pad with white around it. */
  cv::Mat FitToCanvas(const cv::Mat& rgb) const;
  /** @brief Pack the normalized global crop and local crops in the vision input order. */
  std::vector<float> PackCrops(const cv::Mat& global, const cv::Mat& canvas) const;
  /** @brief Write one 336x336 crop at crop index @p index, as NCHW or NHWC. */
  void PackCrop(const cv::Mat& crop, size_t index, std::vector<float>& packed) const;

  Spec spec_;
  std::string pixelName_;
  /* Image rows the decoder reads for one image, from the grid. It must equal the vision output rows. */
  int imageRows_ = 0;
  /* Crops the vision graph takes: the global crop plus one for each grid cell. */
  int crops_ = 0;
  llm_tokenizer::TokenId bosToken_ = -1;
  /* Vocab id written at image positions before the image rows replace them. */
  llm_tokenizer::TokenId placeholderToken_ = -1;
  bool channelsLast_ = false;
};
