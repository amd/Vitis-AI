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
#include "prompt_builder.hpp"

/**
 * @brief Qwen2.5-VL ChatML string. prompt-format is "chatml".
 * <|im_start|>system
 * {system}<|im_end|>
 * <|im_start|>user
 * {image}{user}<|im_end|>
 * <|im_start|>assistant
 * A non-empty image already contains the <|image_pad|> run. An empty image omits the
 * vision placeholder. An empty system prompt omits the system turn. The string ends at
 * the assistant marker so the model continues it.
 */
std::string PromptBuilder::ChatMl(const std::string& system, const std::string& image,
                                  const std::string& user) {
  /* prompt-format "chatml": system turn, then the user turn (image placeholder plus question), then the assistant marker. */
  std::string prompt;
  if (!system.empty()) {
    prompt += "<|im_start|>system\n" + system + "<|im_end|>\n";
  }
  prompt += "<|im_start|>user\n" + image + user + "<|im_end|>\n<|im_start|>assistant\n";
  return prompt;
}

/**
 * @brief Gemma 3 user turn. prompt-format is "gemma".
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
std::string PromptBuilder::Gemma(const std::string& system, const std::string& image, const std::string& user) {
  /* prompt-format "gemma": bos, user turn (optional system prefix, image placeholder, question), then the model marker. */
  std::string prompt = "<bos><start_of_turn>user\n";
  if (!system.empty()) prompt += system + "\n\n";
  /* Gemma3Processor puts blank lines on both sides of the image block. */
  if (!image.empty()) prompt += "\n\n" + image + "\n\n";
  /* The chat template trims the user text (not the system prefix), so leading and trailing whitespace goes. */
  const size_t first = user.find_first_not_of(" \t\r\n");
  const size_t last = user.find_last_not_of(" \t\r\n");
  if (first != std::string::npos) prompt += user.substr(first, last - first + 1);
  prompt += "<end_of_turn>\n<start_of_turn>model\n";
  return prompt;
}

/**
 * @brief Phi-3.5-vision turn. prompt-format is "phi3".
 * With an image the turn is cut where the image rows go:
 *   <|system|>\n{system}<|end|>\n     (omitted when the system prompt is empty)
 *   <|user|>\n
 *   [image rows]
 *   \n{user}<|end|>\n<|assistant|>\n
 * A text-only turn has no image rows and no leading newline, so beforeImage is the whole turn.
 */
PromptBuilder::Phi3Chat PromptBuilder::Phi3(const std::string& system, bool hasImage, const std::string& user) {
  /* prompt-format "phi3": optional system turn, then the user opening, then the question and the assistant marker. */
  std::string head;
  if (!system.empty()) head += "<|system|>\n" + system + "<|end|>\n";
  head += "<|user|>\n";
  const std::string tail = user + "<|end|>\n<|assistant|>\n";
  Phi3Chat chat;
  if (hasImage) {
    chat.beforeImage = head;
    chat.afterImage = "\n" + tail;
  } else {
    chat.beforeImage = head + tail;
  }
  return chat;
}
