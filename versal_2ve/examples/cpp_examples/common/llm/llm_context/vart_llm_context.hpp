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

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <vart/vart_llm_runner_factory.hpp>
#include <vart/vart_npu_tensor.hpp>
#include "greedy_sampler.hpp"
#include "llm_sampler.hpp"
#include "common/app_logger.hpp"
#include "llm_tokenizer.hpp"
#include "generation.hpp"
#include "npu_tensor_util.hpp"

using llm_sampler::ISampler;
using llm_sampler::SamplerParams;

/**
 * @brief Embedding inputs for one prefill-phase or decode-phase execute.
 *
 * Run() and Generate() do not use this type. They feed token ids.
 * Rows are read from embeds starting at row 0.
 */
struct LlmInput {
  /**
   * @brief Token-embedding rows.
   * The compiled buffer may be longer than tokenCount. Rows at and after
   * tokenCount are left zero in the decoder input.
   */
  vart::NpuTensor embeds;

  /** @brief Number of real token rows in embeds, starting at row 0. */
  int tokenCount = 0;

  /**
   * @brief Other decoder inputs for this execute.
   * The key is the unprefixed compiled tensor name, the same string
   * as the compiledInputNames entry. Example: "position_ids".
   * A logical config key such as "position-ids" does not match.
   */
  std::map<std::string, vart::NpuTensor> extraInputs;
};

/**
 * @brief Builds the decode-phase LlmInput for one sampled token.
 *
 * Called once per sampled token, before that token is fed to the decoder.
 * The prefill step is not built here. It is the separate argument of
 * VartLlmContext::GenerateFromEmbeds().
 *
 * @param token Vocab id just sampled.
 * @param out Decode-phase inputs. Set embeds, tokenCount, and extraInputs.
 */
using PrepareDecodePhaseFn = std::function<void(int32_t token, LlmInput& out)>;

/** @brief Outcome of a Run() or Generate() for the REPL. */
enum class LlmRunStatus {
  Ok,           ///< The turn finished, including an empty reply.
  Failed,       ///< The turn failed and the session should stop.
  ContextFull   ///< Prefill did not fit; the conversation was not changed.
};

/**
 * @brief Multi-turn KV-cache and reply-budget settings.
 *
 * enabled selects llm_multi_turn. When it is true, kvcacheShift, kvNKeep and
 * kvNDiscard are forwarded to create_runner as llm_kvcache_shift, llm_kv_n_keep
 * and llm_kv_n_discard. When it is false, those three options are omitted.
 * maxNewTokens is the maximum number of tokens decoded for one reply.
 */
struct LlmMultiTurnConfig {
  /* Runner multi-turn. Default true keeps text LLMs on multi-turn. */
  bool    enabled      = true;
  /* llama.cpp-style KV-cache shift when the window is full. */
  bool    kvcacheShift = false;
  /* Tokens kept at the start of a shift. -1 keeps the first prompt. */
  int32_t kvNKeep      = -1;
  /* Tokens dropped on a shift. 0 drops half of the remainder. */
  int32_t kvNDiscard   = 0;
  /* Reply cap. -1 decodes until the context window is full; otherwise greater than 0. */
  int     maxNewTokens = -1;
};

/**
 * @brief create_runner options other than the multi-turn KV-cache settings.
 *        Takes effect only when set before CreateLlmRunner().
 */
struct LlmRunnerConfig {
  /**
   * @brief Unprefixed compiled names of the tensors this context reads or writes.
   * attentionMaskName and logitsName are mandatory on both phases.
   * Exactly one of inputIdsName and inputsEmbedsName must be set.
   * A text LLM sets inputIdsName. A VLM sets inputsEmbedsName.
   * Application JSON stores these under in-tensor-names and out-tensor-names.
   */
  std::string      inputIdsName;
  std::string      attentionMaskName   = "attention_mask";
  std::string      logitsName          = "logits";
  /** @brief Embedding input. Empty for a text-only decoder. Callers read its shape with TensorShape(). */
  std::string      inputsEmbedsName;
  /**
   * @brief Other unprefixed compiled input names this graph is expected to expose.
   * A VLM passes names such as "position_ids". A text LLM leaves this empty.
   * CreateLlmRunner() requires each one on both phases. Role names above are
   * checked as well, so they do not need to be repeated here.
   */
  std::vector<std::string> compiledInputNames;
  /**
   * @brief Other unprefixed compiled output names this graph is expected to expose.
   * logitsName is checked on its own. CreateLlmRunner() requires each one on both phases.
   */
  std::vector<std::string> compiledOutputNames;
  /**
   * @brief Optional unprefixed compiled position-id input, such as "position_ids".
   * Empty means the decoder has none. GenerateEmbedsFromManifest() writes the prompt and
   * decode positions into it. CreateLlmRunner() requires it on both phases when set.
   */
  std::string      positionIdsName;
  /* Tensor exchange type (HW = XRT-BO; CPU = runner-side translation). */
  vart::TensorType inputTensorType     = vart::TensorType::CPU;
  vart::TensorType outputTensorType    = vart::TensorType::HW;
  /* AI Engine column sharing */
  bool             aieColumnsSharing   = true;
  /* NPU start column (0 = auto) */
  int              startColumn         = 0;
  /* AI Analyzer profiling */
  bool             aiAnalyzerProfiling = false;
  /* Vitis AI config JSON forwarded to the runner as config_json. Empty skips it. */
  std::string      configJson;
};

/* Prompt embeddings and positions for one turn. */
struct LlmEmbedsManifest {
  /* Prompt embedding rows, row-major fp32 [rows, hidden]. */
  std::vector<float>   embeds;
  /* Number of prompt rows. */
  int                  rows             = 0;
  /* Position ids, row-major int64 [positionSections, rows]. Empty means 0..rows-1. */
  std::vector<int64_t> positionIds;
  /* Number of position planes. */
  int                  positionSections = 1;
  /* First decode position. -1 means max(positionIds) + 1, or rows without positionIds. */
  int64_t              nextPosition     = -1;
  /* Raw fp32 [vocab, hidden] token-embedding file. */
  std::string          embedTablePath;
};

/** @brief Value returned by Run(). text is empty unless status is Ok. */
struct LlmRunResult {
  std::string  text;
  LlmRunStatus status = LlmRunStatus::Failed;
};

/**
 * @brief Prompt template style.
 *
 *   Format   Model / Model family : Template
 *   -------- -------------------- : --------------------------------------
 *   ChatML   Qwen2.5              : <|im_start|>system .. user .. assistant
 *   QA       base LM              : "Q: [{sys}\n\n]{p}\nA:"
 *   DeepSeek R1-Distill           : [{sys}\n\n]<｜User｜>{p}<｜Assistant｜>
 *   Llama3   Instruct             : <|begin_of_text|> + header blocks
 *   Olmo     OLMo SFT             : ["<|system|>\n{sys}\n"]"<|user|>\n{p}\n<|assistant|>\n"
 *   Raw      -                    : no template markers: [{sys}\n\n]{p}
 *   The bracketed system part is on the first turn only, when the system prompt is not empty,
 *   as in llama.cpp's built-in templates. Each earlier reply ends with the format's end-of-turn
 *   id: <|im_end|>, <|eot_id|>, <｜end▁of▁sentence｜>, or EOS for Olmo (then "\n").
 *   QA and Raw have none.
 */
enum class PromptFormat { ChatML, QA, DeepSeek, Llama3, Olmo, Raw };

/** @brief One earlier user message and the reply to it, replayed by GenerateConversation(). */
struct ChatExchange {
  std::string user;
  std::string assistant;
};

/**
 * @brief Application context that drives LLM generation on the vart-ml public
 *        API (vart::LlmRunner).
 *
 * Owns the configuration, the tokenizer, the sampler, and the underlying
 * vart::LlmRunner, and orchestrates the prefill/decode loop and detokenization.
 *
 * Two entry points share that loop. Run() and Generate() take a text prompt,
 * format it, tokenize it, and feed input_ids. GenerateFromEmbeds() takes
 * embedding rows in an LlmInput and does not format or tokenize. A text caller
 * does not build an LlmInput. An embedding caller does not call Run() or Generate().
 */
class VartLlmContext {
 public:
  /** @brief Construct an empty context; call CreateLlmRunner() before Run(). */
  VartLlmContext();
  /** @brief Destroy the context and release the runner and its tensors. */
  ~VartLlmContext();

  /**
   * @brief Load the model bundle from a directory: creates the vart::LlmRunner
   *        via vart::LlmRunnerFactory and reads LLM metadata (vocab size, EOS
   *        ids, context length) from vart::LlmRunner::get_llm_config().
   */
  bool CreateLlmRunner(const std::string& modelPath);

  /** @brief Set the tokenizer */
  bool SetTokenizer(std::unique_ptr<llm_tokenizer::Tokenizer>&& tokenizer);

  /**
   * @brief Set the sampler.
   * When no sampler is set the runner falls back to greedy argmax decoding.
   */
  bool SetSampler(std::unique_ptr<ISampler>&& sampler);

  /** @brief Select the chat prompt template applied to each prompt. */
  void SetPromptFormat(PromptFormat fmt) { m_promptFormat = fmt; }
  /** @brief Set the system prompt used by the chat templates. */
  void SetSystemPrompt(const std::string& sys) { m_systemPrompt = sys; }

  /**
   * @brief Sampler shaping params. temperature, repetitionPenalty and
   *        noRepeatNgram are forwarded on every Sample() call. topK and topP
   *        are fixed when the sampler is created and are not forwarded.
   */
  void SetSamplerParams(const SamplerParams& params) { m_samplerParams = params; }
  const SamplerParams& GetSamplerParams() const { return m_samplerParams; }

  /** @brief create_runner options. Set before CreateLlmRunner(). */
  void SetRunnerConfig(const LlmRunnerConfig& config) { m_runnerConfig = config; }
  const LlmRunnerConfig& GetRunnerConfig() const { return m_runnerConfig; }

  /** @brief Compiled context window in tokens (max_sequence_length). Valid after model load. */
  int GetMaxSeqLen() const { return m_maxSeqLen; }

  /**
   * @brief Set per-tensor exchange-type overrides, keyed by the create_runner
   *        option name ("input_tensor_type.<tensor>" / "output_tensor_type.<tensor>")
   *        with an "HW" | "CPU" value. Only tensors that differ from the global
   *        input/output type need to be listed. Set before CreateLlmRunner().
   */
  void SetTensorTypeOverrides(std::map<std::string, std::string> overrides) {
    m_tensorTypeOverrides = std::move(overrides);
  }

  /**
   * @brief Map a case-insensitive "HW"/"CPU" string to the vart::TensorType
   *        enum, falling back to HW on an unrecognised value.
   */
  static vart::TensorType ToTensorType(const std::string& type);

  /**
   * @brief Set the application log level.
   * When the runner is already loaded, this prints its tensor metadata at DEBUG.
   */
  void SetLogLevel(AppLogLevel level) {
    m_logLevel = level;
    if (m_runner) LogTensorInfo();
  }

  /**
   * @brief Multi-turn settings. enabled and the KV-cache fields reach the runner
   *        only when set before CreateLlmRunner(); maxNewTokens applies at any time.
   */
  void SetMultiTurnConfig(const LlmMultiTurnConfig& config) { m_multiTurn = config; }
  const LlmMultiTurnConfig& GetMultiTurnConfig() const { return m_multiTurn; }

  /**
   * @brief When @p path is non-empty, generation writes each prefill position's raw
   *        logits to that file and returns without decoding. Empty decodes as usual.
   */
  void SetPrefillOnly(const std::string& path) { m_prefillLogitsPath = path; }

  /**
   * @brief Drop the runner KV cache and treat the next prompt as a first turn.
   * @return false when the runner is missing or clear_llm_kvcache() fails.
   */
  bool ClearKVCache();

  /**
   * @brief Run generation for a prompt.
   * @param on_token Called for each visible piece as it is decoded. Empty disables streaming.
   * @param cancel Polled before each decode step. Return true to end the reply. Empty never cancels.
   * @return the cleaned generated text and the turn status. The text is empty
   *         when the status is Failed or ContextFull. A cancelled reply keeps its text.
   */
  LlmRunResult Run(const std::string& prompt, TokenCallback on_token = {}, CancelCallback cancel = {});

  /**
   * @brief Generate a reply to a text prompt with per-request options.
   *
   * Continues the conversation held in the runner KV cache, as Run() does.
   * ClearKVCache() starts a new one. The prompt is formatted and tokenized
   * here. For caller-built embeddings, call GenerateFromEmbeds() instead.
   *
   * On a stop-sequence match only the visible text is truncated. The tokens that
   * formed the stop string stay in the KV cache, and the token that completed it
   * is fed first on the next turn, before the end-of-turn id, so later turns see
   * text the client never got.
   * A client that needs the cache to match the text it saw must ClearKVCache()
   * and resend the history.
   *
   * @param prompt Raw user text. FormatPrompt() wraps it in the chat template.
   * @param options Per-request sampling, stop strings, and the reply budget.
   * @param on_token Called for each visible GeneratedToken. Empty disables streaming.
   * @param cancel Polled before each decode step. Empty never cancels. Return true to stop.
   * @return The reply, finish reason, and stats. ok is false when prefill or decode fails.
   */
  GenerationResult Generate(const std::string& prompt, const GenerationOptions& options,
                            TokenCallback on_token = {}, CancelCallback cancel = {});

  /**
   * @brief Start a new conversation from earlier exchanges, then reply to @p prompt.
   *
   * Prefills the same tokens that one Generate() call per turn would leave in the
   * KV cache:
   *   - the first user message in the first-turn template, with BOS and the system prompt;
   *   - each earlier reply as plain text, followed by TurnEndId(), which the next
   *     Generate() call puts back because generation stops on EOS without decoding it;
   *   - each later user message, and @p prompt, in the later-turn template.
   * The reply is then decoded as in Generate(). Later Generate() calls continue
   * this conversation.
   *
   * @param history Earlier exchanges, oldest first. May be empty.
   * @param prompt The new user text.
   * @return As Generate(). Fails when the KV cache holds a conversation; call ClearKVCache() first.
   */
  GenerationResult GenerateConversation(const std::vector<ChatExchange>& history, const std::string& prompt,
                                        const GenerationOptions& options, TokenCallback on_token = {},
                                        CancelCallback cancel = {});

  /**
   * @brief Number of tokens a first-turn Generate(@p prompt) would prefill
   *        (OpenAI usage.prompt_tokens), without running the model. Always encodes
   *        with special tokens and does not count a carried-over token.
   * @return The token count, or -1 when no tokenizer is set.
   */
  int CountPromptTokens(const std::string& prompt) const;

  /**
   * @brief Number of tokens GenerateConversation() would prefill.
   * @return The token count, or -1 when no tokenizer is set.
   */
  int CountConversationTokens(const std::vector<ChatExchange>& history, const std::string& prompt) const;

  /**
   * @brief CountConversationTokens() with @p system in place of the configured system prompt.
   *        Reads no conversation state, so the KV cache and the system prompt are left as they are.
   */
  int CountConversationTokens(const std::string& system, const std::vector<ChatExchange>& history,
                              const std::string& prompt) const;

  /**
   * @brief Prefill caller-supplied embedding rows, then decode with the same loop as Generate().
   *
   * Does not format or tokenize. Clears the runner KV cache first, so each call is a
   * new conversation and does not continue a Run() or Generate() turn.
   * After prefill, @p prepareDecodePhase fills one decode-phase LlmInput per sampled token.
   * Decode writes an empty attention mask. The runner keeps the KV cache.
   * Sampling and the reply budget come from the installed sampler, sampler params,
   * and multi-turn config, as for Run().
   *
   * @param prefill Prompt embeddings, tokenCount, and extra decoder inputs.
   * @param prepareDecodePhase Builds the decode-phase LlmInput for the token just sampled. Required.
   * @param on_token Called for each visible GeneratedToken. Empty disables streaming.
   *        The pieces join to GenerationResult::text.
   * @param cancel Polled before each decode step. Empty never cancels. Return true to stop.
   * @return The reply, finish reason, and stats. ok is false when a decode execute fails.
   *         A full window, or no room for a reply after prefill, returns ok with
   *         GenerationFinishReason::ContextLimit and leaves the prompt in the runner cache.
   * @throws std::runtime_error when the tokenizer or runner is missing, the sampler
   *         settings are invalid, the cache cannot be cleared, @p prepareDecodePhase is
   *         empty, the embeddings are empty, the prompt does not fit one prefill execute,
   *         or prefill fails.
   */
  GenerationResult GenerateFromEmbeds(const LlmInput& prefill, PrepareDecodePhaseFn prepareDecodePhase,
                                      TokenCallback on_token = {}, CancelCallback cancel = {});

  /** @brief True when the decoder takes inputs_embeds (LlmRunnerConfig::inputsEmbedsName is set). */
  bool UsesEmbeds() const { return !m_runnerConfig.inputsEmbedsName.empty(); }

  /** @brief Generate a reply from host-computed prompt embeddings. */
  GenerationResult GenerateEmbedsFromManifest(const LlmEmbedsManifest& request, TokenCallback on_token = {},
                                             CancelCallback cancel = {});

  /**
   * @brief Append stop ids to the EOS list that IsEos() checks.
   *
   * Use this for a chat end marker, such as <|im_end|>, that the runner does
   * not list as EOS. Each call appends ids that are not already present.
   * CreateLlmRunner() replaces the list from the runner config.
   *
   * @param ids Vocab ids. An empty vector adds nothing.
   */
  void AddStopIds(const std::vector<int64_t>& ids);

  /**
   * @brief Encode text with the tokenizer owned by this context.
   * @param text Chat text. When @p addSpecialTokens is false the caller already inserted markers.
   * @param addSpecialTokens Forwarded to Tokenizer::Encode. Default true.
   * @return Token ids.
   * @throws std::runtime_error when SetTokenizer() has not been called.
   */
  std::vector<llm_tokenizer::TokenId> Encode(const std::string& text, bool addSpecialTokens = true);

  /**
   * @brief Vocab id of one token string.
   * Forwards to Tokenizer::TokenToId. A missing piece follows that method: a negative id,
   * or an exception, depending on the tokenizer.
   * @param token Token text, such as a chat end marker.
   * @return That vocab id.
   * @throws std::runtime_error when SetTokenizer() has not been called.
   */
  llm_tokenizer::TokenId TokenToId(const std::string& token);

  /**
   * @brief Compiled shape of one tensor.
   *
   * The name is matched after the prefill_ or decode_ prefix is removed.
   * The caller decides what the dimensions mean. For an embedding input of
   * shape [batch, rows, hidden], the last dimension is the row width and the
   * product of the earlier dimensions is the row count.
   *
   * @param baseName Unprefixed compiled name. Unique within the phase, such as
   *        "inputs_embeds", "position_ids", or "logits".
   * @param isPrefill true selects the prefill graph. false selects the decode graph.
   * @return The shape. Empty when the runner is not loaded or @p baseName is not on that phase.
   */
  std::vector<uint32_t> TensorShape(const std::string& baseName, bool isPrefill) const;

  /** @brief Compiled input batch slots. execute() submits every slot. */
  size_t InputBatch() const { return m_inputBatchSize; }

  /** @brief Compiled output batch slots. execute() submits every slot. */
  size_t OutputBatch() const { return m_outputBatchSize; }

  /**
   * @brief Decoder input already allocated for execute().
   *
   * The name is matched after the prefill_ or decode_ prefix is removed.
   * Use the same string as the compiledInputNames entry and as an LlmInput::extraInputs key.
   * isPrefill selects the graph. batch selects the slot and defaults to 0.
   * Every call for the same name, phase, and slot returns that tensor.
   * The context owns the buffer.
   *
   * @param baseName Unprefixed compiled name, such as "position_ids".
   * @param isPrefill true selects the prefill graph. false selects the decode graph.
   * @param batch Slot index. The default is 0.
   * @return That input. Writing it writes the tensor execute() submits.
   * @throws std::runtime_error when the runner is not loaded, @p batch is outside
   *         InputBatch(), or @p baseName is not an input of that phase.
   */
  vart::NpuTensor& InputTensor(const std::string& baseName, bool isPrefill, size_t batch = 0);
  /** @copydoc InputTensor(const std::string&, bool, size_t) */
  const vart::NpuTensor& InputTensor(const std::string& baseName, bool isPrefill, size_t batch = 0) const;

  /**
   * @brief Decoder output already allocated for execute().
   * Same name, phase, and batch rules as InputTensor().
   *
   * @param baseName Unprefixed compiled name, such as "logits".
   * @param isPrefill true selects the prefill graph. false selects the decode graph.
   * @param batch Slot index. The default is 0.
   * @return That output. The context owns the buffer.
   * @throws std::runtime_error when the runner is not loaded, @p batch is outside
   *         OutputBatch(), or @p baseName is not an output of that phase.
   */
  vart::NpuTensor& OutputTensor(const std::string& baseName, bool isPrefill, size_t batch = 0);
  /** @copydoc OutputTensor(const std::string&, bool, size_t) */
  const vart::NpuTensor& OutputTensor(const std::string& baseName, bool isPrefill, size_t batch = 0) const;

  /** @brief Performance statistics from the most recent Run()/Generate(). */
  const GenerationStats& GetLastStats() const { return m_lastStats; }

 private:
  /**
   * @brief Token ids prefilled for @p formatted: BOS only on a first turn, and a
   *        continuation starts with the last sampled id not yet in the KV cache,
   *        then TurnEndId().
   */
  std::vector<int32_t> EncodePrompt(const std::string& formatted, bool continuation) const;

  /**
   * @brief Id that closes an assistant reply in the template, or -1 when the format has none.
   *        Generation stops on EOS without decoding it, so the next turn starts with this id.
   */
  int32_t TurnEndId() const;

  /**
   * @brief Tokenize the formatted prompt, run prefill + the decode loop, and
   *        return the raw generated text. @p on_token streams each visible piece.
   *        @p cancel is polled before each decode step.
   */
  std::string GenerateText(const std::string& prompt, TokenCallback on_token = {}, CancelCallback cancel = {});

  /** @brief Options implied by the sampler installed for the CLI. */
  GenerationOptions OptionsFromSampler() const;

  /**
   * @brief Prefill @p formatted and decode, calling BatchPrefill and Decode.
   *        @p continuation selects the multi-turn encode path used by Run().
   */
  GenerationResult GenerateWithOptions(const std::string& formatted, const GenerationOptions& options,
                                       bool continuation, TokenCallback on_token, CancelCallback cancel);

  /** @brief Prefill @p promptTokens and decode. Shared by GenerateWithOptions() and GenerateConversation(). */
  GenerationResult GenerateFromTokens(std::vector<int32_t> promptTokens, const GenerationOptions& options,
                                      bool continuation, TokenCallback on_token, CancelCallback cancel);

  /** @brief Token ids GenerateConversation() prefills, with @p system as the system prompt. */
  std::vector<int32_t> EncodeConversation(const std::string& system, const std::vector<ChatExchange>& history,
                                          const std::string& prompt) const;

  /**
   * @brief One decode execute for the token just sampled.
   * @param token Vocab id to feed.
   * @param logitsOut Logits produced by that execute.
   * @return false when the execute fails or the context window is full.
   */
  using DecodeStepFn = std::function<bool(int32_t token, std::vector<float>& logitsOut)>;

  /**
   * @brief Decode loop shared by GenerateWithOptions() and GenerateFromEmbeds().
   *
   * Starts from the prefill logits in @p logitsOut and samples up to @p maxNewTokens
   * tokens. A budget of 0 or less ends the turn with ContextLimit. @p decodeStep is the
   * only difference between the text path and the embedding path: the text path runs
   * Decode(), and the embedding path runs PrepareDecodePhaseFn plus RunEmbedStep().
   * This loop handles stop strings, cancel, streaming detokenization, the finish
   * reason, and the multi-turn state for the next turn.
   *
   * @param logitsOut Prefill logits on entry. Each decode step overwrites them.
   * @param options Sampling, stop strings, and logprob settings. max_tokens is not read here.
   * @param maxNewTokens Reply budget already clamped by the caller. 0 or less ends immediately.
   * @param decodeStep Feeds one sampled token and writes the next logits.
   * @param on_token Streaming callback. Empty disables streaming.
   * @param cancel Polled before each decode step. Empty never cancels.
   * @return The reply, finish reason, and stats collected so far.
   */
  GenerationResult DecodeLoop(std::vector<float>& logitsOut, const GenerationOptions& options,
                              int maxNewTokens, const DecodeStepFn& decodeStep,
                              const TokenCallback& on_token, const CancelCallback& cancel);

  /**
   * @brief Wrap the raw prompt in the configured template. The first turn adds
   *        the system prompt; a later turn adds only the user/assistant markers.
   */
  std::string FormatPrompt(const std::string& prompt) const;
  /** @brief FormatPrompt() with the first-turn form chosen by @p firstTurn. */
  std::string FormatPrompt(const std::string& prompt, bool firstTurn) const;
  /** @brief FormatPrompt() with @p system in place of the configured system prompt. */
  std::string FormatPrompt(const std::string& prompt, bool firstTurn, const std::string& system) const;

  /** @brief True when llm-kvcache-shift was present in the JSON config. */
  bool KvcacheShiftEnabled() const { return m_multiTurn.kvcacheShift; }

  /**
   * @brief Tokens still free in the window after prefill. capacity - n_past,
   *        never negative.
   */
  int EstimateRemainingCapacity() const;
  int EstimateEmbedRemainingCapacity(int validTokens) const;

  /** @brief The configured sampler, or m_defaultSampler when none is set. */
  ISampler& ActiveSampler();

  /**
   * @brief Draw the next token with ISampler::Draw. A missing sampler is greedy.
   */
  llm_sampler::SampleResult SampleNextToken(const std::vector<float>& logits,
                                            const SamplerParams& params,
                                            const std::vector<int32_t>& generatedTokens);

  /** @brief True when the token is in the EOS list. AddStopIds() appends to that list. */
  bool        IsEos(int32_t token) const;

  /**
   * @brief Run one text execute on the prefill or decode graph.
   *
   * Writes input_ids and the attention mask. Does not read an LlmInput.
   *
   * @param inputIds Token ids for this execute.
   * @param attentionMask Leading-ones mask for prefill. Decode passes an empty mask.
   * @param logitsOut Logits of the last valid position.
   * @param isPrefill true selects the prefill graph. false selects the decode graph.
   * @return false when the window is full or execute() fails.
   */
  bool RunStep(const std::vector<int64_t>& inputIds, const std::vector<int64_t>& attentionMask,
               std::vector<float>& logitsOut, bool isPrefill);

  /**
   * @brief Run one embedding execute on the prefill or decode graph.
   *
   * Counterpart of RunStep() for a caller that already has embeddings.
   * Each compiled input is filled in this order: the LlmInput::extraInputs entry whose
   * key is that input's unprefixed compiled name, otherwise tokenCount rows of
   * LlmInput::embeds copied from row 0 into inputs_embeds, otherwise the attention
   * mask. A step tensor whose host address is already that slot is left as written.
   * Every other input, including input_ids, is zeroed. The logits of the
   * last real token row are written to @p logitsOut.
   *
   * @param step Embedding rows, tokenCount, and extra decoder inputs.
   * @param attentionMask Leading-ones mask for prefill. Decode passes an empty mask.
   * @param logitsOut Logits of the last real token row.
   * @param isPrefill true selects the prefill graph. false selects the decode graph.
   * @return false when tokenCount is not positive, embeds has no host address, the
   *         embedding width is unknown, the window is full, or execute() fails.
   */
  bool RunEmbedStep(const LlmInput& step, const std::vector<int64_t>& attentionMask,
                    std::vector<float>& logitsOut, bool isPrefill);

  /**
   * @brief Prefill every embedding row in one execute.
   *
   * @param prefill Prompt step. tokenCount is the token count. embeds holds those rows from row 0.
   * @param logitsOut Logits of the last prompt token.
   * @throws std::runtime_error when the prefill graph has no embedding input, when
   *         prefill.tokenCount exceeds that input's row count, or when the execute fails.
   *         A full context window throws as well. GenerateFromEmbeds() has already
   *         cleared the cache, so the conversation was not changed.
   */
  void PrefillWithEmbeddings(const LlmInput& prefill, std::vector<float>& logitsOut);

  /**
   * @brief Write the logits of the last prefill execute to m_prefillLogitsPath.
   *
   * One line per prompt row, vocab-size values per line. A graph that keeps only the
   * last token's logits writes one row. Called after prefill, before any decode.
   *
   * @param promptRows Number of prompt positions in the prefill that just ran.
   * @param tokens Prefilled token ids. When non-empty, a first line "# tokens <ids>" holds them.
   * @return Empty on success, otherwise the error message for the caller to report.
   */
  std::string WritePrefillLogits(size_t promptRows, const std::vector<int32_t>& tokens = {});

  /**
   * @brief Single-token decode step. A negative id is rejected. CONTEXT_FULL
   *        from the runner returns false without an extra error log.
   */
  bool Decode(int64_t tokenId, std::vector<float>& logitsOut, bool isPrefill);

  /**
   * @brief Prefill the whole prompt in one execute. A prompt longer than the
   *        compiled window is refused and does not run.
   */
  bool BatchPrefill(const std::vector<int32_t>& promptTokens, std::vector<float>& logitsOut);

  /**
   * @brief Build a leading-ones attention mask of the compiled attention_mask
   *        length. Prefill passes the prompt length. Decode does not use it.
   */
  std::vector<int64_t> BuildLeadingMask(int maskOnes) const;

  /**
   * @brief One runner IO tensor: the compiled tensor metadata plus the
   *        runner-allocated NpuTensor and its host-visible virtual address.
   *
   * Holds either a HW (XRT-BO) or CPU tensor depending on the configured tensor
   * type; both are filled/read through the host pointer, and the write/read
   * helpers honour info.data_type.
   */
  struct IoTensor {
    /* Compiled tensor metadata (name, dtype, shape, strides, size) */
    vart::NpuTensorInfo info;
    /* Runner-allocated NpuTensor (HW XRT-BO or CPU buffer) */
    vart::NpuTensor     tensor;
    /* Host-visible virtual address of the tensor, used to fill/read it */
    void*               data = nullptr;
  };

  /**
   * @brief Execute one phase after the caller fills its inputs.
   *
   * Selects the prefill or decode slots, calls @p fillInputs, then packs those
   * slots, times execute(), and reads the logits row for @p validLen.
   * @p onExecuted runs only after a successful execute, before the logits read.
   *
   * @param isPrefill true selects the prefill graph. false selects the decode graph.
   * @param validLen Valid rows passed to the logits read.
   * @param logitsOut Logits of the last valid row. Resized by the read.
   * @param fillInputs Writes the phase input slots.
   * @param onExecuted Called with the execute time in milliseconds. Empty skips it.
   * @return false when the window is full or execute() fails.
   */
  bool ExecuteFilledStep(bool isPrefill, size_t validLen, std::vector<float>& logitsOut,
                         const std::function<void(std::vector<std::vector<IoTensor>>&)>& fillInputs,
                         const std::function<void(double)>& onExecuted = {});

  /** @brief Allocate the per-phase, per-batch runner IO tensors. */
  bool AllocateIoTensors();

  /**
   * @brief One compiled input or output slot.
   * @param baseName Unprefixed compiled name.
   * @param isPrefill true selects the prefill graph. false selects the decode graph.
   * @param batch Slot index.
   * @param input true selects inputs. false selects outputs.
   * @return The slot allocated for execute().
   * @throws std::runtime_error when the runner is not loaded, the slot is outside
   *         the compiled batch, or the name is absent.
   */
  IoTensor& FindIoTensor(const std::string& baseName, bool isPrefill, size_t batch, bool input);
  /** @copydoc FindIoTensor(const std::string&, bool, size_t, bool) */
  const IoTensor& FindIoTensor(const std::string& baseName, bool isPrefill, size_t batch, bool input) const;

  /** @brief String form ("HW"/"CPU") of a vart::TensorType, for create_runner. */
  static const char* TensorTypeString(vart::TensorType type);

  /**
   * @brief Log the compiled input/output tensor metadata (name, dtype, shape,
   *        strides, size). Emitted at DEBUG.
   */
  void LogTensorInfo() const;

  /* vart-ml LLM runner (RunnerType::VAIML); created via vart::LlmRunnerFactory */
  std::shared_ptr<vart::LlmRunner> m_runner;

  /* Compiled tensor metadata, one set per graph. A single get_tensors_info()
   * query returns both graphs' tensors, split here by the "prefill_"/"decode_"
   * name prefix; each set keeps its own NpuTensorInfo list. */
  /* Prefill-graph input tensor metadata */
  std::vector<vart::NpuTensorInfo> m_prefill_inputInfos;
  /* Prefill-graph output tensor metadata */
  std::vector<vart::NpuTensorInfo> m_prefill_outputInfos;
  /* Decode-graph input tensor metadata */
  std::vector<vart::NpuTensorInfo> m_decode_inputInfos;
  /* Decode-graph output tensor metadata */
  std::vector<vart::NpuTensorInfo> m_decode_outputInfos;
  /* CPU/ONNX logits shapes for row selection and depadding; metadata only. */
  vart::NpuTensorInfo m_prefill_logitsCpuInfo;
  vart::NpuTensorInfo m_decode_logitsCpuInfo;

  /* Prefill-graph input buffers */
  std::vector<std::vector<IoTensor>> m_prefill_inputTensors;
  /* Prefill-graph output buffers */
  std::vector<std::vector<IoTensor>> m_prefill_outputTensors;
  /* Decode-graph input buffers */
  std::vector<std::vector<IoTensor>> m_decode_inputTensors;
  /* Decode-graph output buffers */
  std::vector<std::vector<IoTensor>> m_decode_outputTensors;
  /* Compiled input batch size (from get_batch_size(TensorDirection::INPUT));
   * execute()'s outer input dimension */
  size_t m_inputBatchSize = 1;
  /* Compiled output batch size (from get_batch_size(TensorDirection::OUTPUT));
   * execute()'s outer output dimension */
  size_t m_outputBatchSize = 1;

  /* Metadata from vart::LlmRunner::get_llm_config(), resolved in CreateLlmRunner() */
  /* Vocabulary size (logits width) */
  int64_t              m_vocabSize          = 0;
  /* Model context length (max sequence length) */
  int                  m_maxSeqLen          = 256;
  /* Batch-prefill ingest width (compiled past-sequence length) */
  int64_t              m_compiledPastSeqLen = 1;
  /* Pad token id used to fill unused token-input slots */
  int64_t              m_padTokenId         = 1;
  /* End-of-sequence ids that stop generation. CreateLlmRunner() fills this
   * from the runner; AddStopIds() appends chat stop ids. */
  std::vector<int64_t> m_eosIds;

  /* Compiled attention_mask element count, used by the prefill mask. */
  size_t               m_maskLen   = 0;

  /* Embedded tokenizer (encode prompts / decode generated ids) */
  std::unique_ptr<llm_tokenizer::Tokenizer> m_tokenizer;
  /* Token sampler; when null the runner falls back to m_defaultSampler */
  std::unique_ptr<ISampler>   m_sampler;
  /* Fallback sampler, built once so its RNG is not reseeded from std::random_device per token */
  llm_sampler::GreedySampler  m_defaultSampler;

  /* Runtime configuration (populated from the JSON config) */
  /* Path to the model/tokenizer bundle directory */
  std::string  m_modelPath;
  /* System prompt injected by the chat templates */
  std::string     m_systemPrompt = "You are a helpful assistant.";
  /* Chat prompt template applied to each prompt */
  PromptFormat    m_promptFormat = PromptFormat::ChatML;
  /* Sampler shaping params forwarded on every Sample() call */
  SamplerParams   m_samplerParams;
  /* create_runner options (tensor names, tensor types, NPU placement, profiling) */
  LlmRunnerConfig m_runnerConfig;
  /* Per-tensor exchange-type overrides ("input_tensor_type.<t>"/"output_tensor_type.<t>" -> HW|CPU) */
  std::map<std::string, std::string> m_tensorTypeOverrides;
  /* Application log level (see common/app_logger.hpp) */
  AppLogLevel  m_logLevel            = AppLogLevel::WARNING;
  /* Performance statistics from the most recent generation run */
  GenerationStats m_lastStats;
  /* Status of the most recent execute(); CONTEXT_FULL is not a generic failure. */
  vart::StatusCode m_lastStatus = vart::StatusCode::SUCCESS;
  /* Outcome of the most recent Run() or Generate(). */
  LlmRunStatus m_runStatus = LlmRunStatus::Ok;

  /* KV-cache shift parameters and the reply budget. */
  LlmMultiTurnConfig m_multiTurn;
  /* Prefill logits file. Non-empty skips decode. */
  std::string m_prefillLogitsPath;
  /* True after a turn was stored in the runner KV cache. */
  bool    m_conversationStarted = false;
  /* Last sampled id not fed to decode. -1 when there is none or it was EOS. */
  int32_t m_lastSampledToken   = -1;
};
