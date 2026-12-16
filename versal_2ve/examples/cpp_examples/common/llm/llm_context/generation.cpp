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
#include "generation.hpp"

#include <cmath>
#include <regex>

std::string ValidateGenerationOptions(const GenerationOptions& options) {
  if (!std::isfinite(options.temperature) || options.temperature < 0.0f) {
    return "temperature must be a finite value >= 0";
  }
  if (!std::isfinite(options.top_p) || options.top_p <= 0.0f || options.top_p > 1.0f) {
    return "top_p must be in (0, 1]";
  }
  if (options.top_k < 0) return "top_k must be >= 0";
  if (!std::isfinite(options.repetition_penalty) || options.repetition_penalty <= 0.0f) {
    return "repetition_penalty must be finite and > 0";
  }
  if (options.no_repeat_ngram < 0) return "no_repeat_ngram must be >= 0";
  if (options.top_logprobs < 0) return "top_logprobs must be >= 0";
  return {};
}

const char* FinishReasonName(GenerationFinishReason reason) {
  switch (reason) {
    case GenerationFinishReason::Eos: return "stop";
    case GenerationFinishReason::StopSequence: return "stop";
    case GenerationFinishReason::MaxTokens: return "length";
    case GenerationFinishReason::ContextLimit: return "length";
    case GenerationFinishReason::Cancelled: return "cancelled";
    case GenerationFinishReason::Error: return "error";
    case GenerationFinishReason::None: return "none";
  }
  return "none";
}

std::string CleanForCli(const std::string& text) {
  static const char* const kWhitespace = " \t\n\r\f\v";
  std::string result = std::regex_replace(text, std::regex(R"(<\|[^|]*\|>)"), "");
  const size_t first = result.find_first_not_of(kWhitespace);
  if (first == std::string::npos) return {};
  const size_t last = result.find_last_not_of(kWhitespace);
  return result.substr(first, last - first + 1);
}
