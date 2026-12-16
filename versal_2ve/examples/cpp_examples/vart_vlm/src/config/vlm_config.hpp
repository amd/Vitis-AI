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

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "graph_runner.hpp"

/**
 * @brief One compiled graph: file, tensor-name maps, and runner options.
 *
 * inputs and outputs map a logical config key to the unprefixed compiled tensor
 * name. "position-ids" is a logical key. "position_ids" is a compiled name.
 * LlmInput::extraInputs and GraphRunner are addressed by the compiled name. Embed()
 * is addressed by the logical key.
 */
struct GraphConfig {
  /** @brief JSON object name, used in error messages. Example: "llm-config". */
  std::string section;
  /** @brief model-file and runner-options for this graph. */
  RunnerSettings runner;
  /** @brief Logical input key to unprefixed compiled input name. */
  std::map<std::string, std::string> inputs;
  /** @brief Logical output key to unprefixed compiled output name. */
  std::map<std::string, std::string> outputs;

  /**
   * @brief Whether a logical input key is present.
   * Does not check the compiled graph.
   * @param key Logical name, such as "position-ids".
   */
  bool HasInput(const std::string& key) const;
  /**
   * @brief Whether a logical output key is present.
   * Does not check the compiled graph.
   * @param key Logical name, such as "inputs-embeds".
   */
  bool HasOutput(const std::string& key) const;
  /**
   * @brief Compiled input name for a logical key.
   * @param key Logical name, such as "position-ids".
   * @return The unprefixed compiled name stored for @p key.
   * @throws std::runtime_error when @p key is absent.
   */
  const std::string& Input(const std::string& key) const;
  /**
   * @brief Compiled output name for a logical key.
   * @param key Logical name, such as "inputs-embeds".
   * @return The unprefixed compiled name stored for @p key.
   * @throws std::runtime_error when @p key is absent.
   */
  const std::string& Output(const std::string& key) const;
};

/** @brief Tokenizer directory, chat template name, and optional system text. */
struct TokenizerConfig {
  std::string path;
  std::string promptFormat;
  std::string systemPrompt;
};

/** @brief Sampler selection. Defaults match a greedy, unseeded decode. */
struct SamplerConfig {
  std::string sampler = "greedy";
  uint32_t seed = 0;
  float temperature = 1.0f;
  float repPenalty = 1.0f;
  int noRepeatNgram = 0;
};

/**
 * @brief llm-config keys that select the decoder. The decoder is VartLlmContext, which reads
 * llm-config.model-file and runner-options.
 */
struct DecoderBackendConfig {
  /** @brief llm-config.max-new-tokens. Reply budget. -1 decodes until the window is full. */
  int maxNewTokens = 1024;
};

/**
 * @brief The JSON fields every model shares.
 * preprocess is the top-level preprocess-config object, unread by Load.
 */
struct VlmConfig {
  std::string path;
  std::string modelType;
  GraphConfig vision;
  nlohmann::json preprocess;
  GraphConfig embedder;
  GraphConfig llm;
  DecoderBackendConfig decoder;
  TokenizerConfig tokenizer;
  SamplerConfig sampler;

  /**
   * @brief Parse the fields every model shares.
   * Expects model-type and the three graph blocks. preprocess-config is stored
   * and not interpreted here. A missing preprocess object stays null JSON.
   */
  static VlmConfig Load(const std::string& path);
};

/** @brief Positive integer from a preprocess object, or throw with the key path. */
int RequireInt(const nlohmann::json& node, const std::string& key, const std::string& path);

/**
 * @brief Read three channel floats into dst when key is present.
 * An absent key leaves dst unchanged. A zero standard deviation throws.
 */
void ReadChannelStats(const nlohmann::json& node, const std::string& key, const std::string& path, float (&dst)[3]);

