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

#include <string>

/** @brief ChatML prompt. An empty image string omits the vision placeholder. */
class PromptBuilder {
 public:
  /**
   * @brief Qwen2.5-VL ChatML turn. prompt-format is "chatml".
   * <|im_start|>system
   * {system}<|im_end|>
   * <|im_start|>user
   * {image}{user}<|im_end|>
   * <|im_start|>assistant
   * An empty system omits the system turn. An empty image omits the vision placeholder.
   */
  static std::string ChatMl(const std::string& system, const std::string& image,
                            const std::string& user);
  /**
   * @brief Gemma 3 turn. prompt-format is "gemma".
   * Layout, one piece per line:
   *   <bos><start_of_turn>user\n
   *   {system}\n\n                 (omitted when the system prompt is empty)
   *   \n\n<start_of_image>         (the image block is omitted for a text-only turn)
   *   <image_soft_token> x 256
   *   <end_of_image>\n\n
   *   {user}<end_of_turn>\n
   *   <start_of_turn>model\n
   * The user text is trimmed, as in the chat template. The string ends at the model marker so the decoder
   * continues it.
   */
  static std::string Gemma(const std::string& system, const std::string& image, const std::string& user);

  /** @brief Phi-3 turn split at the image position. beforeImage ends where the image rows go. */
  struct Phi3Chat {
    std::string beforeImage;
    std::string afterImage;
  };
  /**
   * @brief Phi-3.5-vision turn. prompt-format is "phi3".
   * With an image, beforeImage holds the system and user opening, and afterImage holds the question
   * and the assistant marker. Without one, beforeImage holds the whole turn and afterImage is empty.
   * An empty system omits the system turn.
   */
  static Phi3Chat Phi3(const std::string& system, bool hasImage, const std::string& user);
};
