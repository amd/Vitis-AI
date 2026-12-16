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
#include <memory>
#include <string>
#include <vector>

#include "common/app_logger.hpp"
#include "generation.hpp"

class VlmModel;

namespace vart {

/**
 * @brief One turn: an optional image and the question.
 * Each Generate() call is a single turn and starts a new KV cache.
 */
struct VlmPrompt {
  /**
   * @brief Still-image path OpenCV imread can decode, or empty for a text-only turn.
   * A video path is rejected. An empty path skips the vision encoder.
   */
  std::string imagePath;
  /** @brief Question. With an empty imagePath this is a text prompt. */
  std::string question;
};

/**
 * @brief One compiled vision-language model.
 * The public methods forward to the model selected by the config. Callers do not
 * see the vision graph, the decoder, or the per-model hooks.
 */
class VlmEngine {
 public:
  /**
   * @brief Load the config and the model named by model-type.
   * @param config_path JSON config. model-type selects the model.
   * @throws std::runtime_error on a bad config, before a graph runs.
   */
  explicit VlmEngine(const std::string& config_path);
  /** @brief Release the model. Defined out of line so callers need not see VlmModel. */
  ~VlmEngine();
  /** @brief Move the model. The source engine is left empty. */
  VlmEngine(VlmEngine&&) noexcept;
  /** @brief Move-assign the model. */
  VlmEngine& operator=(VlmEngine&&) noexcept;
  VlmEngine(const VlmEngine&) = delete;
  VlmEngine& operator=(const VlmEngine&) = delete;

  /**
   * @brief Log level for this engine and its decoder.
   * Applied after construction. Load warnings already used WARNING.
   * @param level ERROR, WARNING, INFO, or DEBUG.
   */
  void SetLogLevel(AppLogLevel level);
  /**
   * @brief Answer one turn.
   *
   * An empty imagePath skips the vision encoder and the vision placeholder. A non-empty
   * imagePath is one still image. Each call starts a new KV cache.
   *
   * @p on_token and @p cancel are the same callbacks as VartLlmContext::Generate().
   * @p on_token, when set, receives each visible GeneratedToken as it is decoded.
   * Those pieces are GenerationResult::tokens and join to GenerationResult::text.
   * @p cancel is polled before each decode step. Returning true stops the reply with
   * GenerationFinishReason::Cancelled and keeps the text produced so far. The caller
   * decides what makes @p cancel return true. This function leaves Ctrl+C to that callback.
   *
   * @param prompt Image path and question. An empty imagePath is a text turn. A non-empty
   *        imagePath must be a still image OpenCV can read.
   * @param on_token Streaming callback. Empty disables streaming.
   * @param cancel Polled before each decode step. Empty never cancels. Return true to stop.
   * @return GenerationResult for this run, the same type VartLlmContext::Generate() returns.
   *         ok is true. text is the reply, tokens are the streamed pieces, finish_reason
   *         is why it ended, and stats are the prefill and decode timings.
   * @throws std::runtime_error when a non-empty path is not a still image, the file cannot
   *         be read, the prompt does not fit one prefill execute, or a graph execute fails.
   *         A decoder failure throws with GenerationResult::error in the message.
   */
  GenerationResult Generate(const VlmPrompt& prompt, TokenCallback on_token = {}, CancelCallback cancel = {});
 private:
  std::unique_ptr<VlmModel> model_;
};

}  // namespace vart
