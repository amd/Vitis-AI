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
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "common/app_logger.hpp"
#include "llm_tokenizer.hpp"
#include "vart_llm_context.hpp"
#include "vlm_engine.hpp"
#include "vlm_config.hpp"

namespace cv {
class Mat;
}

/**
 * @brief Shared pipeline for one turn. A derived class implements the three hooks.
 *
 * Generate() loads an image when the path is set, and runs the decoder. An empty path
 * skips the vision encoder. It does not build the chat, run the vision graph, or run
 * the token embedder. The derived class does that work in PreprocessAndRunVision(),
 * BuildPrefillInputs(), and BuildDecodeInputs(). main.cpp does not include this header.
 */
class VlmModel {
 public:
  /** @brief Destroy a derived model through VlmModel. */
  virtual ~VlmModel() = default;
  /** @brief Store the level for this model and the decoder context. */
  void SetLogLevel(AppLogLevel level);
  /**
   * @brief Run one turn.
   *
   * Generate() does this, in order. Each call starts a new KV cache.
   * 1. An empty image path skips the vision encoder. A non-empty path must be one still
   *    image OpenCV can read. The question is not inspected.
   * 2. For a non-empty path, read the file as BGR and convert it to RGB.
   * 3. For a non-empty path, call PreprocessAndRunVision(). A text turn skips this step.
   * 4. Call BuildPrefillInputs() with the vision output, or nullptr when the image path is empty.
   *    Reject a prompt longer than DecoderMaxPrefillTokens().
   * 5. Run the decoder. That call starts a new KV cache,
   *    prefills the returned step as one execute, and calls BuildDecodeInputs() once per sampled token.
   *    on_token receives each visible piece. cancel is polled before each decode step.
   *
   * @param prompt Image path and question. An empty image path is a text turn.
   * @param on_token Called for each visible GeneratedToken. Empty disables streaming.
   * @param cancel Polled before each decode step. Empty never cancels. Return true to stop.
   * @return The reply, finish reason, and stats from this run. ok is true.
   * @throws std::runtime_error when a non-empty image path is rejected, a hook throws, or the
   *         decoder returns ok == false. The error string then includes the decoder error.
   */
  GenerationResult Generate(const vart::VlmPrompt& prompt, TokenCallback on_token = {},
                            CancelCallback cancel = {});

 protected:
  /**
   * @brief Load the three graphs, the tokenizer, and the sampler.
   * Assumes config already passed VlmConfig::Load. Does not call the hooks:
   * the derived object is not constructed yet.
   */
  explicit VlmModel(const VlmConfig& config);

  /**
   * @brief Write the vision inputs, run that graph, and return its image features.
   *
   * A derived class does these steps, in order.
   * 1. Turn the RGB image into the inputs this model's vision graph expects.
   * 2. Call vision_graph_.Run().
   * 3. Return vision_graph_.Output(featureName_).
   *
   * @param rgb RGB image. Generate() has already converted OpenCV's BGR read.
   * @return The vision output tensor. The reference stays valid until the next vision run.
   */
  virtual const vart::NpuTensor& PreprocessAndRunVision(const cv::Mat& rgb) = 0;
  
  /**
   * @brief Build the one prefill LlmInput from the question, and from the image features when present.
   *
   * The derived class does these steps, in order. Generate() does not build the chat or run the embedder.
   * 1. Build this model's chat string from the question. A non-null @p features also inserts the
   *    image placeholder. A null @p features is a text turn and adds no vision tokens.
   * 2. Tokenize that string. Reject a prompt longer than DecoderMaxPrefillTokens().
   * 3. Produce the prompt embedding rows. Text positions hold token embeddings. When @p features
   *    is non-null, image positions hold those rows, either written over the token embeddings after
   *    EmbedPrompt() or Embed(), or merged by an extra embedder input passed to Embed().
   *    EmbedPrompt() is the input-ids path, and it runs a short input-ids tensor in chunks.
   *    Embed() clears every embedder input missing from its map.
   * 4. Fill any extra decoder inputs, such as position ids.
   * 5. Return the LlmInput.
   *
   * @param features Image features returned by PreprocessAndRunVision(), or nullptr for a text turn.
   * @param question The user question. The derived class wraps it in this model's chat template.
   * @return embeds holds the prompt rows from row 0, tokenCount is the token count, and
   *         extraInputs holds other decoder inputs keyed by unprefixed compiled name.
   *         The embeds tensor must stay valid through the prefill execute. InputTensor()
   *         is that execute buffer, and the decoder reads it in place.
   */
  virtual LlmInput BuildPrefillInputs(const vart::NpuTensor* features, const std::string& question) = 0;
  /**
   * @brief Build the decode-phase LlmInput for one sampled token.
   *
   * This is the PrepareDecodePhaseFn passed to the decoder's GenerateFromEmbeds(). A derived class
   * does these steps, in order.
   * 1. Call Embed() with a map that holds this one token as "input-ids" and no image input.
   *    Embed() clears image features left from prefill, runs the embedder, and reuses its
   *    output buffer.
   * 2. Fill the same extra decoder inputs used at prefill, for this one token.
   * 3. Return the LlmInput.
   *
   * Called once per sampled token. The prefill rows already sit in the decoder input,
   * so reusing the embedder buffer is safe.
   *
   * @param token Vocab id just sampled. It has not been fed to the decoder yet.
   * @return embeds is that one row at row 0, tokenCount is 1, and extraInputs holds this step's
   *         extra inputs keyed by unprefixed compiled name.
   */
  virtual LlmInput BuildDecodeInputs(int32_t token) = 0;

  /**
   * @brief Copy this step's embedder inputs, run that graph, and return inputs-embeds.
   *
   * The map key is the logical config name, such as "input-ids". It is not the compiled
   * tensor name, and it is not an LlmInput::extraInputs key. input-ids is required. Pass any
   * other logical input only when this step's embedder graph takes it. An input missing
   * from the map is cleared, so a later step does not reuse an earlier one. A tensor
   * that is already that embedder input is left in place.
   *
   * @param inputs Logical name to the tensor to copy into that embedder input.
   * @return The embedder output buffer. The same buffer is reused on the next call,
   *         so finish reading it before the next Embed().
   */
  vart::NpuTensor& Embed(const std::map<std::string, const vart::NpuTensor*>& inputs);
  /**
   * @brief Encode text to token ids.
   * Special tokens are not added. The chat string already contains them.
   * @param text Chat text to encode.
   * @return Token ids from the context tokenizer.
   */
  std::vector<llm_tokenizer::TokenId> Tokenize(const std::string& text);
  /**
   * @brief Vocab id of one special token.
   * @param token Token text, such as a chat end marker.
   * @return That vocab id.
   * @throws std::runtime_error when the tokenizer does not contain @p token.
   */
  llm_tokenizer::TokenId RequireToken(const std::string& token);
  /**
   * @brief Embed every prompt id through the token embedder.
   *
   * A derived model calls this after it has tokenized its own chat string.
   * The call writes input-ids and nothing else. Two ways to add image features:
   * pass them as another embedder input to Embed(), or copy feature rows onto
   * the buffer returned here. A text turn passes the text ids alone.
   *
   * Text rows are written into the decoder prefill inputs_embeds buffer from
   * InputTensor(). One Embed() call when the compiled input-ids tensor holds the
   * prompt. A shorter input-ids tensor is run once per chunk, and each chunk's
   * rows are copied into that same decoder buffer. Rows at and after ids.size()
   * stay zero. The caller sets LlmInput::tokenCount to ids.size() so the decoder
   * reads the prompt prefix. The next EmbedPrompt() overwrites the buffer.
   *
   * @param ids Prompt token ids.
   * @return The decoder prefill inputs_embeds tensor. The first ids.size() rows are the prompt.
   * @throws std::runtime_error when that buffer is shorter than the prompt, or when
   *         a chunk returns fewer rows than the ids written.
   */
  vart::NpuTensor& EmbedPrompt(const std::vector<int64_t>& ids);
  /** @brief Compiled decoder input batch slots. */
  size_t InputBatch() const;
  /** @brief Compiled decoder output batch slots. */
  size_t OutputBatch() const;
  /**
   * @brief Decoder input already allocated for execute().
   * Forwards to VartLlmContext. baseName is the unprefixed
   * compiled name. isPrefill selects the graph. batch defaults to 0.
   * @param baseName Unprefixed compiled name, such as "position_ids".
   * @param isPrefill true selects the prefill graph. false selects the decode graph.
   * @param batch Slot index. The default is 0.
   * @return That input. The decoder owns the buffer.
   * @throws std::runtime_error when the decoder is not loaded, @p batch is outside
   *         InputBatch(), or @p baseName is not an input.
   */
  vart::NpuTensor& InputTensor(const std::string& baseName, bool isPrefill, size_t batch = 0);
  /** @copydoc InputTensor(const std::string&, bool, size_t) */
  const vart::NpuTensor& InputTensor(const std::string& baseName, bool isPrefill, size_t batch = 0) const;
  /**
   * @brief Decoder output already allocated for execute().
   * Same name, phase, and batch rules as InputTensor().
   * @param baseName Unprefixed compiled name, such as "logits".
   * @param isPrefill true selects the prefill graph. false selects the decode graph.
   * @param batch Slot index. The default is 0.
   * @return That output. The decoder owns the buffer.
   * @throws std::runtime_error when the decoder is not loaded, @p batch is outside
   *         OutputBatch(), or @p baseName is not an output of the decoder.
   */
  vart::NpuTensor& OutputTensor(const std::string& baseName, bool isPrefill, size_t batch = 0);
  /** @copydoc OutputTensor(const std::string&, bool, size_t) */
  const vart::NpuTensor& OutputTensor(const std::string& baseName, bool isPrefill, size_t batch = 0) const;
  /**
   * @brief Maximum prompt tokens the active decoder accepts in one prefill.
   * The prefill inputs_embeds shape from VartLlmContext::TensorShape().
   * @return That token count, or 0 before the decoder is loaded.
   */
  int DecoderMaxPrefillTokens() const;

  const VlmConfig config_;
  GraphRunner vision_graph_;
  GraphRunner embedder_graph_;
  /** @brief The decoder context, VartLlmContext. */
  std::unique_ptr<VartLlmContext> context_;
  std::string idsName_;
  std::string embedsName_;
  std::string featureName_;
  int hiddenSize_ = 0;
  AppLogLevel logLevel_ = AppLogLevel::WARNING;

 private:
  /**
   * @brief Accept an OpenCV still-image path, or throw.
   * A video extension is rejected on its own. Any other extension is rejected
   * because OpenCV imread cannot decode it. The question is not inspected.
   */
  void FeatureCheck(const vart::VlmPrompt& prompt) const;
  bool SetDecoderTokenizer(std::unique_ptr<llm_tokenizer::Tokenizer>&& tokenizer);
  void LoadDecoder();
  /**
   * @brief Build the sampler named by sampler-config.
   * Load has already stored the fields. Expects "greedy", "top-k=<K>", or "top-p=<P>".
   * A seed of 0 leaves the sampler unseeded. Fills params with the temperature, penalty,
   * and n-gram the decoder must be told about.
   */
  std::unique_ptr<ISampler> CreateSampler(const SamplerConfig& config, SamplerParams& params);
  void SetDecoderSampler(std::unique_ptr<ISampler>&& sampler, const SamplerParams& params);
  int DecoderHiddenSize() const;
  GenerationResult RunDecoder(const LlmInput& prefill, PrepareDecodePhaseFn prepare, TokenCallback on_token,
                              CancelCallback cancel);
};
