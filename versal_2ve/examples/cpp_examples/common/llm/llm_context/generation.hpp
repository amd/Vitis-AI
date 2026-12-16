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
#include <functional>
#include <optional>
#include <string>
#include <vector>

/** @brief Why a generation request stopped. */
enum class GenerationFinishReason {
  None = 0,      ///< Not finished, or no generation ran.
  Eos,           ///< The model sampled an end-of-sequence token.
  StopSequence,  ///< A stop string matched.
  MaxTokens,     ///< max_tokens tokens were generated.
  ContextLimit,  ///< The context window is full.
  Cancelled,     ///< The cancel callback returned true.
  Error          ///< Prefill or decode failed; see GenerationResult::error.
};

/** @brief Per-request generation settings, as in an OpenAI completion request. */
struct GenerationOptions {
  /* Reply cap. -1 decodes until the context window is full. */
  int max_tokens = -1;
  /* 0 selects greedy decoding. */
  float temperature = 0.0f;
  /* Nucleus threshold. 1 disables top-p. */
  float top_p = 1.0f;
  /* Keep the k most likely tokens. 0 disables top-k. */
  int top_k = 0;
  /* Fixed RNG seed. Unset keeps the sampler's current RNG state. */
  std::optional<uint32_t> seed;
  /* Divides positive and multiplies negative logits of generated tokens. 1 disables it. */
  float repetition_penalty = 1.0f;
  /* Bans a repeat of any n-gram of this size. Values below 2 disable it. */
  int no_repeat_ngram = 0;
  /* Truncates the returned text only; the stop tokens stay in the KV cache (see VartLlmContext::Generate). */
  std::vector<std::string> stop;
  /* Number of most likely alternatives reported per token. */
  int top_logprobs = 0;
  /* Report the chosen token's logprob. */
  bool logprobs = false;
};

/** @brief One streamed piece of the reply. */
struct GeneratedToken {
  /* Id of the sampled token. Text released at the end carries the newest id. */
  int32_t id = 0;
  /* Visible UTF-8 text, after stop handling. */
  std::string text;
  /* Byte offset of text in GenerationResult::text. */
  size_t text_offset = 0;
  /* Natural-log probability from the raw logits; 0 unless logprobs were requested. */
  float logprob = 0.0f;
};

/**
 * @brief Performance statistics for a generation run.
 */
struct GenerationStats {
  /* Time spent in the prefill phase, in milliseconds */
  double prefillTimeMs = 0.0;
  /* Number of prompt tokens ingested during prefill (OpenAI usage.prompt_tokens) */
  int    prefillTokens = 0;
  /* Time spent in the decode loop, in milliseconds */
  double decodeTimeMs  = 0.0;
  /* Number of tokens sampled into the KV cache (OpenAI usage.completion_tokens) */
  int    decodeTokens  = 0;

  /** @brief Prefill throughput in tokens/second (0 when not timed). */
  double GetPrefillTokensPerSecond() const {
    return prefillTimeMs <= 0 ? 0.0 : (prefillTokens * 1000.0) / prefillTimeMs;
  }
  /** @brief Decode throughput in tokens/second (0 when not timed). */
  double GetDecodeTokensPerSecond() const {
    return decodeTimeMs <= 0 ? 0.0 : (decodeTokens * 1000.0) / decodeTimeMs;
  }
};

/** @brief Outcome of one Generate() call. */
struct GenerationResult {
  /* false on an error or when the prompt does not fit the context window. */
  bool ok = false;
  /* The reply, equal to the concatenated tokens[].text. */
  std::string text;
  /* The pieces passed to the token callback, in order. */
  std::vector<GeneratedToken> tokens;
  GenerationFinishReason finish_reason = GenerationFinishReason::None;
  /* Reason when ok is false. */
  std::string error;
  /* Token counts and timings for this call. */
  GenerationStats stats;
};

/** @brief Called for each visible piece as it is generated. */
using TokenCallback = std::function<void(const GeneratedToken& token)>;
/** @brief Polled before each decode step; returning true stops generation. */
using CancelCallback = std::function<bool()>;

/** @brief Empty when @p options can be used. Otherwise a reason to reject them. */
std::string ValidateGenerationOptions(const GenerationOptions& options);

/** @brief OpenAI finish_reason string for @p reason: "stop" (EOS or a stop sequence),
 *         "length" (max tokens or context limit), "cancelled", "error" or "none". */
const char* FinishReasonName(GenerationFinishReason reason);

/**
 * @brief Drop chat-template markers and surrounding whitespace for the CLI.
 *
 * Removes every <|...|> marker, then trims leading and trailing whitespace.
 * Example: "\n Hello!<|im_end|>\n" -> "Hello!"
 */
std::string CleanForCli(const std::string& text);
