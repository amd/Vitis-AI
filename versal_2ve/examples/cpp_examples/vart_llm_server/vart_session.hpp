/*
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software
 * is furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY
 * KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO
 * EVENT SHALL AMD BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT
 * OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE. Except as contained in this notice, the name of the AMD shall
 * not be used in advertising or otherwise to promote the sale, use or other
 * dealings in this Software without prior written authorization from AMD.
 */

/**
 * @file vart_session.hpp
 * @brief One loaded VartLlmContext behind the OpenAI routes.
 *
 * The session uses the public VartLlmContext API from common/llm/llm_context
 * (the same JSON config, tokenizer, sampler settings, and generation loop as
 * the vart_llm example). It does not modify vart-ml.
 *
 * Generate() takes the new user text and appends it to the runner KV cache.
 * ClearKVCache() starts a new conversation. OpenAI clients resend the whole
 * transcript. This layer keeps the turns already in that cache. A request
 * that extends them calls Generate() with only the new user text. Any other
 * request calls ClearKVCache() and Generate() with the last user text.
 * Generate() cannot replay earlier assistant turns.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace llm_tokenizer {
class Tokenizer;
}

#include "common/app_logger.hpp"
#include "generation.hpp"

class VartLlmContext;

/**
 * @brief One OpenAI chat message with a string role and string content.
 */
struct VartChatMessage {
  std::string role;
  std::string content;
};

using VartTokenCallback = std::function<bool(const GeneratedToken& token)>;
using VartCancelCallback = std::function<bool()>;

/**
 * @brief Text and token counts from one generation.
 */
struct VartCompletion {
  bool ok;
  std::string text;
  std::string error;
  std::string finish_reason;
  int prompt_tokens;
  /* Tokens already in the KV cache at the start of this call. 0 on a miss. */
  int cached_tokens;
  int completion_tokens;
  /* True when the prompt alone does not fit. n_prompt_tokens is that prompt,
   * n_ctx is the compiled window. */
  bool exceed_context;
  int n_prompt_tokens;
  int n_ctx;
  std::vector<GeneratedToken> tokens;

  VartCompletion()
      : ok(false),
        finish_reason("stop"),
        prompt_tokens(0),
        cached_tokens(0),
        completion_tokens(0),
        exceed_context(false),
        n_prompt_tokens(0),
        n_ctx(0) {}
};

/**
 * @brief Sampling values taken from one HTTP request.
 *
 * A negative temperature, top_p or top_k means "keep the model config".
 * seed is applied only when has_seed is set, because 0 is a real seed.
 */
struct VartRequestOptions {
  int max_tokens = -1;
  float temperature = -1.0f;
  float top_p = -1.0f;
  int top_k = -1;
  bool has_seed = false;
  uint32_t seed = 0;
  std::vector<std::string> stop;
  bool logprobs = false;
  int top_logprobs = 0;
};

/**
 * @brief Separates <think>...</think> reasoning from the answer of a reply.
 *
 * OpenAI returns only the answer in message.content. vLLM returns
 * the reasoning in message.reasoning_content. A reply is a reasoning reply
 * when its first non-space text is <think>. A reasoning model may leave that
 * tag out, so its reply is reasoning up to </think> either way. Any other
 * reply is all answer.
 */
class ReasoningSplit {
 public:
  explicit ReasoningSplit(bool reasoning_model = false) : reasoning_model_(reasoning_model) {}

  /**
   * @brief Add one streamed piece and append the text that is now final.
   *        Text that may still be part of a tag is held until the next piece or finish().
   */
  void add(const std::string& piece, std::string& reasoning, std::string& content);

  /** @brief Release the held text at the end of the reply. */
  void finish(std::string& reasoning, std::string& content);

  /** @brief True when the reply has a reasoning part. */
  bool has_reasoning() const { return opened_; }

  /** @brief Pieces up to and including </think>, counted per added piece. */
  int reasoning_tokens() const { return reasoning_tokens_; }

 private:
  enum class State { Start, Reasoning, Answer };

  void drain(std::string& reasoning, std::string& content, bool final);

  bool reasoning_model_;
  State state_ = State::Start;
  bool opened_ = false;
  /* The blank lines after </think> are not part of the answer. */
  bool trim_answer_ = false;
  std::string held_;
  int start_pieces_ = 0;
  int reasoning_tokens_ = 0;
};

/** @brief The answer of a whole reply, without the <think> block. */
std::string reply_answer(const std::string& text, bool reasoning_model);

/**
 * @brief Loads one model and runs chat completions on the vart_llm runner.
 *
 * complete() is called from the single chat worker. load() runs on that worker
 * when the requested model is not the one already resident. One runner is
 * loaded at a time.
 */
class VartSession {
 public:
  VartSession();
  ~VartSession();

  /**
   * @brief Load the runner from a vart_llm JSON config.
   * @param config_path Path to the JSON config used by vart_llm --app-config.
   * @param log_level Application log level.
   * @param model_name OpenAI model id. Empty selects the id from the prompt format.
   * @return false when the config, tokenizer, runner, or sampler settings cannot be created.
   */
  bool load(const std::string& config_path, AppLogLevel log_level, const std::string& model_name);
  void unload();

  /** @brief OpenAI model id of the runner currently loaded. Empty when none is loaded. */
  const std::string& model_id() const { return model_id_; }

  /** @brief True after a successful load(). */
  bool loaded() const { return loaded_; }
  /** @brief tokenizer-config.reasoning-model of the loaded config. */
  bool reasoning_model() const { return reasoning_model_; }
  /** @brief Usable context length. Main's context does not expose it, so this is 0. */
  int context_window() const;

  /**
   * @brief Format @p messages with the configured vart_llm template and generate.
   *
   * Session layer. Called by the API layer (ApiParser chat, responses,
   * messages, completions) through VartWorker::run. Those handlers are
   * registered in main.cpp on POST /v1/chat/completions, /v1/responses,
   * /v1/messages, and /v1/completions (and the same paths without /v1).
   * @param messages Chat turns from the OpenAI request.
   * @return The assistant text and token counts. ok is false when generation fails.
   */
  VartCompletion complete(const std::vector<VartChatMessage>& messages);

  /**
   * @brief Same as complete(), with request sampling and streaming callbacks.
   *        Called from the same API handlers, including the streaming path.
   */
  VartCompletion complete(
      const std::vector<VartChatMessage>& messages,
      const VartRequestOptions& request,
      const VartTokenCallback& on_token,
      const VartCancelCallback& cancelled);

  /** @brief Generate from a plain prompt, formatted as one user turn. */
  VartCompletion complete_prompt(const std::string& prompt);

  /**
   * @brief Continue @p prompt as plain text, with no chat template.
   *
   * Used by POST /v1/completions. The KV cache is cleared before and after, so
   * the next chat request starts clean.
   */
  VartCompletion complete_raw(
      const std::string& prompt,
      const VartRequestOptions& request,
      const VartTokenCallback& on_token,
      const VartCancelCallback& cancelled);

  /**
   * @brief Count the tokens a cache-miss complete() of @p messages would prefill.
   *
   * Includes the chat template, BOS and the system prompt (the request's, else the config's).
   * Leaves the KV cache and the stored conversation as they are.
   */
  bool count_tokens(const std::vector<VartChatMessage>& messages, int& tokens) const;

  /** @brief Count tokens in a plain text. */
  bool count_text_tokens(const std::string& text, int& tokens) const;

  /** @brief Turn token ids into text with the model tokenizer. */
  bool decode_tokens(const std::vector<int64_t>& ids, std::string& text) const;

 private:
  VartSession(const VartSession&) = delete;
  VartSession& operator=(const VartSession&) = delete;

  /* Drop the running prompt total. Paired with every resident_ clear. */
  void reset_prompt_account();

  std::unique_ptr<VartLlmContext> ctx_;
  AppLogLevel log_level_;
  bool loaded_;
  std::string model_id_;
  std::string prompt_format_;
  bool reasoning_model_ = false;
  /* tokenizer-config.system-prompt, used when a request has no system message. */
  std::string config_system_prompt_;
  /* Turns already held in the runner KV cache, including assistant replies. */
  std::vector<VartChatMessage> resident_;
  /* System prompt those turns were prefilled with. */
  std::string resident_system_;
  /* Previous reply's total_tokens. A cache hit adds this to prompt_tokens. */
  int saved_total_ = 0;
  /* That reply's last token is also the first token of the next prefill. EOS carries none. */
  bool carried_token_ = false;
  /* Second tokenizer, used by count_text_tokens() and decode_tokens(). */
  std::unique_ptr<llm_tokenizer::Tokenizer> counter_;
};
