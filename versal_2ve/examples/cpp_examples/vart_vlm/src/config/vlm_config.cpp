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
#include "vlm_config.hpp"

#include <cctype>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <utility>

using json = nlohmann::json;

namespace {

/** @brief Read and parse a JSON file. Expects a readable path. Throws with the path on I/O or parse failure. */
json ReadConfig(const std::string& path) {
  std::ifstream in(path);
  if (!in) {
    throw std::runtime_error("could not read config '" + path + "'");
  }
  try {
    return json::parse(in);
  } catch (const json::exception& e) {
    throw std::runtime_error("could not parse config '" + path + "': " + e.what());
  }
}

/** @brief Return the object at path. A missing key, or a value that is not an object, throws "path is missing". */
const json& ObjectField(const json& node, const std::string& key, const std::string& path) {
  if (!node.is_object() || !node.contains(key) || !node.at(key).is_object()) {
    throw std::runtime_error(path + " is missing");
  }
  return node.at(key);
}

/** @brief Return a non-empty string field. An absent, non-string, or empty value throws with the key path. */
std::string RequireString(const json& node, const std::string& key, const std::string& path) {
  if (!node.is_object() || !node.contains(key) || !node.at(key).is_string() ||
      node.at(key).get<std::string>().empty()) {
    throw std::runtime_error(path + " is missing");
  }
  return node.at(key).get<std::string>();
}

/**
 * @brief Map one byte with toupper or tolower and keep the result in the signed char range.
 * Config tokens are ASCII. A result outside 0..127 is rejected instead of being narrowed.
 */
char MappedAscii(char c, int (*map)(int)) {
  const int mapped = map(static_cast<unsigned char>(c));
  if (mapped < 0 || mapped > std::numeric_limits<char>::max()) {
    throw std::runtime_error("character is outside the ASCII range");
  }
  return static_cast<char>(mapped);
}

/** @brief ASCII upper-case. Assumes tensor-type tokens are ASCII, so locale conversion is not used. */
std::string Upper(std::string text) {
  for (char& c : text) c = MappedAscii(c, std::toupper);
  return text;
}

/** @brief Map "CPU" or "HW" to TensorType. Comparison is case-insensitive. Any other text throws. */
vart::TensorType ParseTensorType(const std::string& text, const std::string& path) {
  const std::string upper = Upper(text);
  if (upper == "CPU") return vart::TensorType::CPU;
  if (upper == "HW") return vart::TensorType::HW;
  throw std::runtime_error(path + " must be CPU or HW, got '" + text + "'");
}

/**
 * @brief Read a logical-name to compiled-name map.
 * Expects every value to be a non-empty string. The compiled name is what the runner exposes.
 */
std::map<std::string, std::string> ReadNameMap(const json& section, const std::string& field,
                                              const std::string& path) {
  /* Named path: ObjectField returns a reference, and a temporary argument makes GCC warn. */
  const std::string fieldPath = path + "." + field;
  const json& obj = ObjectField(section, field, fieldPath);
  std::map<std::string, std::string> names;
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const std::string keyPath = path + "." + field + "." + it.key();
    if (!it.value().is_string() || it.value().get<std::string>().empty()) {
      throw std::runtime_error(keyPath + " must be a non-empty string");
    }
    names.emplace(it.key(), it.value().get<std::string>());
  }
  return names;
}

/**
 * @brief Fill RunnerSettings from model-file and the optional runner-options object.
 * Assumes a missing runner-options means CPU tensors and profiling off.
 */
RunnerSettings ParseRunner(const json& section, const std::string& path) {
  RunnerSettings settings;
  /* model-file is required. The runner is not created here. */
  settings.modelFile = RequireString(section, "model-file", path + ".model-file");
  json empty = json::object();
  const json* options = &empty;
  if (section.contains("runner-options")) {
    if (!section.at("runner-options").is_object()) {
      throw std::runtime_error(path + ".runner-options must be an object");
    }
    options = &section.at("runner-options");
  }
  const std::string inputPath = path + ".runner-options.input-tensor-type";
  const std::string outputPath = path + ".runner-options.output-tensor-type";
  settings.inputType = ParseTensorType(options->value("input-tensor-type", std::string("CPU")), inputPath);
  settings.outputType = ParseTensorType(options->value("output-tensor-type", std::string("CPU")), outputPath);
  if (options->contains("ai-analyzer-profiling") && !options->at("ai-analyzer-profiling").is_boolean()) {
    throw std::runtime_error(path + ".runner-options.ai-analyzer-profiling must be a bool");
  }
  settings.aiAnalyzerProfiling = options->value("ai-analyzer-profiling", false);
  if (options->contains("config-file") && !options->at("config-file").is_string()) {
    throw std::runtime_error(path + ".runner-options.config-file must be a string");
  }
  settings.configFile = options->value("config-file", std::string());
  return settings;
}

/**
 * @brief Parse one of the three identical graph blocks.
 * Expects model-file, in-tensor-names, and out-tensor-names. Does not look inside preprocess-config.
 */
GraphConfig ReadGraph(const json& tree, const std::string& section) {
  const json& node = ObjectField(tree, section, section);
  GraphConfig config;
  config.section = section;
  config.runner = ParseRunner(node, section);
  config.inputs = ReadNameMap(node, "in-tensor-names", section);
  config.outputs = ReadNameMap(node, "out-tensor-names", section);
  return config;
}

/** @brief ASCII lower-case. Used so "ChatML" and "chatml" select the same template. */
std::string Lower(std::string text) {
  for (char& c : text) c = MappedAscii(c, std::tolower);
  return text;
}

/**
 * @brief Parse llm-config. The decoder is VartLlmContext, which reads model-file and runner-options.
 * max-new-tokens sets the reply budget. Other llm-config keys are not read.
 */
void ReadLlm(const json& tree, VlmConfig& config) {
  const std::string section = "llm-config";
  const json& node = ObjectField(tree, section, section);
  config.llm.section = section;
  config.llm.inputs = ReadNameMap(node, "in-tensor-names", section);
  config.llm.outputs = ReadNameMap(node, "out-tensor-names", section);
  if (node.contains("max-new-tokens")) {
    const json& budget = node.at("max-new-tokens");
    if (!budget.is_number_integer() || (budget.get<int>() != -1 && budget.get<int>() <= 0)) {
      throw std::runtime_error("llm-config.max-new-tokens must be -1 or a positive integer");
    }
    config.decoder.maxNewTokens = budget.get<int>();
  }
  config.llm.runner = ParseRunner(node, section);
}
}  // namespace

/** @brief Logical input key only. A compiled tensor can exist in the graph and still be absent here. */
bool GraphConfig::HasInput(const std::string& key) const { return inputs.contains(key); }

/** @brief Logical output key only. */
bool GraphConfig::HasOutput(const std::string& key) const { return outputs.contains(key); }

/** @brief Compiled input name. Throws "<section>.in-tensor-names.<key> is missing" when the logical key is absent. */
const std::string& GraphConfig::Input(const std::string& key) const {
  const auto it = inputs.find(key);
  if (it == inputs.end()) {
    throw std::runtime_error(section + ".in-tensor-names." + key + " is missing");
  }
  return it->second;
}

/** @brief Compiled output name. Throws "<section>.out-tensor-names.<key> is missing" when the logical key is absent. */
const std::string& GraphConfig::Output(const std::string& key) const {
  const auto it = outputs.find(key);
  if (it == outputs.end()) {
    throw std::runtime_error(section + ".out-tensor-names." + key + " is missing");
  }
  return it->second;
}

/**
 * @brief Positive integer from a model-specific object.
 * A float such as 224.0 is rejected. The caller supplies the key path used in the error.
 */
int RequireInt(const json& node, const std::string& key, const std::string& path) {
  const std::string full = path + "." + key;
  if (!node.is_object() || !node.contains(key) || !node.at(key).is_number_integer() || node.at(key).get<int>() <= 0) {
    throw std::runtime_error(full + " must be a positive integer");
  }
  return node.at(key).get<int>();
}

/**
 * @brief Read image-mean or image-std into dst when the key is present.
 * An absent key leaves the model-type default already stored in dst.
 * Expects three numbers. A zero image-std entry throws because normalize divides by it.
 */
void ReadChannelStats(const json& node, const std::string& key, const std::string& path, float (&dst)[3]) {
  /* Missing key is not an error. The caller already stored the default. */
  if (!node.is_object() || !node.contains(key)) return;
  const std::string full = path + "." + key;
  const json& value = node.at(key);
  if (!value.is_array() || value.size() != 3) {
    throw std::runtime_error(full + " must be three numbers");
  }
  for (size_t i = 0; i < 3; ++i) {
    if (!value[i].is_number()) {
      throw std::runtime_error(full + " must be three numbers");
    }
    dst[i] = value[i].get<float>();
    if (key == "image-std" && dst[i] == 0.f) {
      throw std::runtime_error(full + " entries must be non-zero");
    }
  }
}

/**
 * @brief Parse the common config shape and stop there.
 * Assumes the three graph blocks have the same keys, so one function reads all three.
 * preprocess-config keys are left for the model. Graphs are not created.
 */
VlmConfig VlmConfig::Load(const std::string& path) {
  const json tree = ReadConfig(path);
  VlmConfig config;
  config.path = path;
  /* model-type selects the class later. An empty or non-string value throws before any graph is loaded. */
  if (!tree.is_object() || !tree.contains("model-type") || !tree.at("model-type").is_string() ||
      tree.at("model-type").get<std::string>().empty()) {
    throw std::runtime_error("model-type is missing");
  }
  config.modelType = tree.at("model-type").get<std::string>();
  config.vision = ReadGraph(tree, "vision-encoder-config");
  config.embedder = ReadGraph(tree, "token-embedder-config");
  ReadLlm(tree, config);

  /* Store the object. Do not read resized-height, num-crops, mean, or std. */
  if (tree.contains("preprocess-config")) {
    if (!tree.at("preprocess-config").is_object()) {
      throw std::runtime_error("preprocess-config must be an object");
    }
    config.preprocess = tree.at("preprocess-config");
  }

  /* tokenizer-path is required. prompt-format and system-prompt are optional. */
  /* Named key: a string literal becomes a temporary, and ObjectField returns a reference. */
  const std::string tokenizerSection = "tokenizer-config";
  const json& tokenizer = ObjectField(tree, tokenizerSection, tokenizerSection);
  config.tokenizer.path = RequireString(tokenizer, "tokenizer-path", "tokenizer-config.tokenizer-path");
  if (tokenizer.contains("prompt-format")) {
    if (!tokenizer.at("prompt-format").is_string()) {
      throw std::runtime_error("tokenizer-config.prompt-format must be a string");
    }
    config.tokenizer.promptFormat = Lower(tokenizer.at("prompt-format").get<std::string>());
  }
  if (tokenizer.contains("system-prompt")) {
    if (!tokenizer.at("system-prompt").is_string()) {
      throw std::runtime_error("tokenizer-config.system-prompt must be a string");
    }
    config.tokenizer.systemPrompt = tokenizer.at("system-prompt").get<std::string>();
  }

  /* A missing sampler-config keeps the greedy defaults on SamplerConfig. */
  if (tree.contains("sampler-config")) {
    const std::string samplerSection = "sampler-config";
    const json& sampler = ObjectField(tree, samplerSection, samplerSection);
    if (sampler.contains("sampler")) {
      if (!sampler.at("sampler").is_string() || sampler.at("sampler").get<std::string>().empty()) {
        throw std::runtime_error("sampler-config.sampler is missing");
      }
      config.sampler.sampler = sampler.at("sampler").get<std::string>();
    }
    if (sampler.contains("seed")) {
      if (!sampler.at("seed").is_number_integer() || sampler.at("seed").get<int64_t>() < 0) {
        throw std::runtime_error("sampler-config.seed must be an unsigned integer");
      }
      config.sampler.seed = sampler.at("seed").get<uint32_t>();
    }
    if (sampler.contains("temperature")) {
      if (!sampler.at("temperature").is_number()) {
        throw std::runtime_error("sampler-config.temperature must be a number");
      }
      config.sampler.temperature = sampler.at("temperature").get<float>();
    }
    if (sampler.contains("rep-penalty")) {
      if (!sampler.at("rep-penalty").is_number()) {
        throw std::runtime_error("sampler-config.rep-penalty must be a number");
      }
      config.sampler.repPenalty = sampler.at("rep-penalty").get<float>();
    }
    if (sampler.contains("no-repeat-ngram")) {
      if (!sampler.at("no-repeat-ngram").is_number_integer()) {
        throw std::runtime_error("sampler-config.no-repeat-ngram must be an integer");
      }
      config.sampler.noRepeatNgram = sampler.at("no-repeat-ngram").get<int>();
    }
  }
  return config;
}
