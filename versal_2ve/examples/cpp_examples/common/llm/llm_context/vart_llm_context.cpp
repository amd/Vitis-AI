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
#include "vart_llm_context.hpp"

#include "logits_util.hpp"
#include "stop_session.hpp"

#include <algorithm>
#include <any>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <format>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>

using namespace llm_sampler;

namespace {
/** @brief Format a tensor shape for logs, for example "[1,128,2048]". */
std::string joinDims(const std::vector<uint32_t>& dims) {
  std::string s = "[";
  for (size_t i = 0; i < dims.size(); ++i) s += (i ? "," : "") + std::to_string(dims[i]);
  return s + "]";
}

/* LLMRunner exposes an LLM model's prefill and decode IO as a single merged
 * get_tensors_info() list whose names are disambiguated by a "prefill_" /
 * "decode_" prefix. execute() takes exactly
 * one phase's tensors per call, keeping the prefixed names. */
const std::string kPrefillPrefix = "prefill_";
const std::string kDecodePrefix  = "decode_";

/** @brief Token rows in a compiled inputs_embeds shape. */
int EmbedRows(const std::vector<uint32_t>& shape) {
  if (shape.size() < 2 || shape.back() == 0) return 0;
  uint64_t rows = 1;
  for (size_t i = 0; i + 1 < shape.size(); ++i) {
    if (shape[i] == 0 || rows > std::numeric_limits<uint64_t>::max() / shape[i]) return 0;
    rows *= shape[i];
  }
  if (rows > static_cast<uint64_t>(std::numeric_limits<int>::max())) return 0;
  return static_cast<int>(rows);
}

/**
 * @brief Strip the phase prefix so tensors can be matched by their user-facing base name (e.g. "input_ids",
 *        "attention_mask", "logits") in either phase.
 */
std::string base_tensor_name(const std::string& name) {
  if (name.rfind(kPrefillPrefix, 0) == 0) return name.substr(kPrefillPrefix.size());
  if (name.rfind(kDecodePrefix, 0) == 0)  return name.substr(kDecodePrefix.size());
  return name;
}

/** @brief Split the merged tensor list, keeping only entries with the given prefix. */
std::vector<vart::NpuTensorInfo> filter_by_prefix(const std::vector<vart::NpuTensorInfo>& all,
                                                  const std::string& prefix) {
  std::vector<vart::NpuTensorInfo> out;
  for (const auto& info : all)
    if (info.name.rfind(prefix, 0) == 0) out.push_back(info);
  return out;
}

/** @brief True when this phase list contains the unprefixed compiled name. */
bool has_base_name(const std::vector<vart::NpuTensorInfo>& infos, const std::string& baseName) {
  return std::any_of(infos.begin(), infos.end(), [&](const vart::NpuTensorInfo& info) {
    return base_tensor_name(info.name) == baseName;
  });
}

/** @brief Require each compiled name on the prefill graph and the decode graph. */
bool RequireCompiledNames(const char* kind, const std::vector<std::string>& names,
                          const std::vector<vart::NpuTensorInfo>& prefill,
                          const std::vector<vart::NpuTensorInfo>& decode, AppLogLevel logLevel) {
  for (const std::string& name : names) {
    if (name.empty()) continue;
    const bool onPrefill = has_base_name(prefill, name);
    const bool onDecode = has_base_name(decode, name);
    if (onPrefill && onDecode) continue;
    const char* phase = (!onPrefill && !onDecode) ? "prefill and decode graphs"
                                                   : (onPrefill ? "decode graph" : "prefill graph");
    APP_LOG(AppLogLevel::ERROR, logLevel, "Compiled %s '%s' is missing from the %s", kind, name.c_str(),
            phase);
    return false;
  }
  return true;
}

/** @brief @p n as an int, saturated at INT_MAX. */
int ToIntSaturating(size_t n) {
  constexpr auto kMax = static_cast<size_t>(std::numeric_limits<int>::max());
  if (n > kMax) return std::numeric_limits<int>::max();
  return static_cast<int>(n);
}
}  // namespace

/** @brief Construct an empty context. */
VartLlmContext::VartLlmContext()  = default;
/** @brief Destroy the context, releasing the runner and its IO tensors. */
VartLlmContext::~VartLlmContext() = default;

/** @brief Set the tokenizer used to encode prompts and decode generated ids. */
bool VartLlmContext::SetTokenizer(std::unique_ptr<llm_tokenizer::Tokenizer>&& tokenizer) {
  if (!tokenizer) return false;
  m_tokenizer = std::move(tokenizer);
  return true;
}

/** @brief Set the token sampler; when unset the runner uses greedy argmax. */
bool VartLlmContext::SetSampler(std::unique_ptr<ISampler>&& sampler) {
  m_sampler = std::move(sampler);
  return true;
}

/** @brief Test whether a token id stops generation. */
bool VartLlmContext::IsEos(int32_t token) const {
  return std::find(m_eosIds.begin(), m_eosIds.end(), token) != m_eosIds.end();
}

/** @brief Wrap the raw user prompt in the model's configured chat template. */
std::string VartLlmContext::FormatPrompt(const std::string& prompt) const {
  return FormatPrompt(prompt, !m_conversationStarted);
}

/** @brief FormatPrompt() with the first-turn form chosen by @p firstTurn and the configured system prompt. */
std::string VartLlmContext::FormatPrompt(const std::string& prompt, bool firstTurn) const {
  return FormatPrompt(prompt, firstTurn, m_systemPrompt);
}

/** @brief Wrap @p prompt in the template of the configured prompt format. */
std::string VartLlmContext::FormatPrompt(const std::string& prompt, bool firstTurn,
                                         const std::string& system) const {
  static const std::string kChatMLSystem = "<|im_start|>system\n";
  static const std::string kChatMLUser   = "<|im_start|>user\n";
  static const std::string kChatMLPost   = "<|im_end|>\n<|im_start|>assistant\n";

  /* U+FF5C FULLWIDTH VERTICAL LINE (EF BD 9C) around User/Assistant. The escapes
   * are split with adjacent string literals so a following hex digit (e.g. the
   * 'A' in "Assistant") is not swallowed into the \x9c escape. */
  static const std::string kDeepSeekPre  = "<\xef\xbd\x9c" "User" "\xef\xbd\x9c>";
  static const std::string kDeepSeekPost = "<\xef\xbd\x9c" "Assistant" "\xef\xbd\x9c>";

  static const std::string kLlama3System =
      "<|begin_of_text|><|start_header_id|>system<|end_header_id|>\n\n";
  static const std::string kLlama3User = "<|start_header_id|>user<|end_header_id|>\n\n";
  static const std::string kLlama3Post =
      "<|eot_id|><|start_header_id|>assistant<|end_header_id|>\n\n";

  static const std::string kOlmoSystem = "<|system|>\n";
  static const std::string kOlmoPre  = "<|user|>\n";
  static const std::string kOlmoPost = "\n<|assistant|>\n";

  /* OLMo, DeepSeek, QA and Raw add nothing when the prompt is empty, so the
   * shipped configs with "system-prompt": "" keep the same tokens. */
  const bool addSystem = firstTurn && !system.empty();
  /* QA and Raw have no system slot. the system
   * text goes at the start of the first user message. */
  const std::string merged = addSystem ? system + "\n\n" + prompt : prompt;

  switch (m_promptFormat) {
    case PromptFormat::ChatML:
      /* On a later turn EncodePrompt() prepends the <|im_end|> id. */
      return (firstTurn ? kChatMLSystem + system + "<|im_end|>\n" : std::string("\n")) +
             kChatMLUser + prompt + kChatMLPost;
    case PromptFormat::QA:
      return (firstTurn ? "Q: " : "\nQ: ") + merged + "\nA:";
    case PromptFormat::DeepSeek:
      /* As llama.cpp's deepseek3 template: the system text and a blank line, with no marker. */
      return (addSystem ? system + "\n\n" : std::string()) + kDeepSeekPre + prompt + kDeepSeekPost;
    case PromptFormat::Llama3:
      /* On a later turn EncodePrompt() prepends the <|eot_id|> id. */
      return (firstTurn ? kLlama3System + system + "<|eot_id|>" : std::string()) +
             kLlama3User + prompt + kLlama3Post;
    case PromptFormat::Olmo:
      /* On a later turn EncodePrompt() prepends EOS, and a line break follows it. */
      return (addSystem ? kOlmoSystem + system + "\n" : std::string(firstTurn ? "" : "\n")) + kOlmoPre +
             prompt + kOlmoPost;
    case PromptFormat::Raw:
    default:
      return merged;
  }
}

/** @brief Log the compiled input/output tensor metadata (name, dtype, shape, strides, size). Emitted at DEBUG. */
void VartLlmContext::LogTensorInfo() const {
  auto logTensors = [&](const char* dir, const std::vector<vart::NpuTensorInfo>& infos) {
    APP_LOG(AppLogLevel::DEBUG, m_logLevel, "%s tensors: %zu", dir, infos.size());
    for (const auto& t : infos) {
      APP_LOG(AppLogLevel::DEBUG, m_logLevel,
              "  %s: dtype=%s shape=%s strides=%s size=%zu bytes=%zu", t.name.c_str(),
              vart::to_string(t.data_type).data(), joinDims(t.shape).c_str(),
              joinDims(t.strides).c_str(), t.size, t.size_in_bytes);
    }
  };
  logTensors("PREFILL INPUT", m_prefill_inputInfos);
  logTensors("PREFILL OUTPUT", m_prefill_outputInfos);
  logTensors("DECODE INPUT", m_decode_inputInfos);
  logTensors("DECODE OUTPUT", m_decode_outputInfos);
}

/** @brief Create the vart::LlmRunner and read LLM metadata via get_llm_config(). */
bool VartLlmContext::CreateLlmRunner(const std::string& modelPath) {
  m_modelPath = modelPath;
  APP_LOG(AppLogLevel::INFO, m_logLevel, "Loading model bundle from: %s", modelPath.c_str());

  try {
    const std::string logLevelStr = (m_logLevel >= AppLogLevel::DEBUG) ? "DEBUG" : "WARNING";
    std::unordered_map<std::string, std::any> options{
        {"log_level", logLevelStr},
        {"input_tensor_type", std::string{TensorTypeString(m_runnerConfig.inputTensorType)}},
        {"output_tensor_type", std::string{TensorTypeString(m_runnerConfig.outputTensorType)}},
    };
    /* Per-tensor exchange-type overrides forwarded as create_runner options
     * ("input_tensor_type.<t>"/"output_tensor_type.<t>" -> "HW"|"CPU"). */
    for (const auto& [key, val] : m_tensorTypeOverrides) {
      options[key] = std::string{TensorTypeString(ToTensorType(val))};
    }
    if (m_runnerConfig.aieColumnsSharing)   options["aie_columns_sharing"] = m_runnerConfig.aieColumnsSharing;
    if (m_runnerConfig.startColumn > 0)     options["start_column"] = m_runnerConfig.startColumn;
    if (m_runnerConfig.aiAnalyzerProfiling) options["ai_analyzer_profiling"] = m_runnerConfig.aiAnalyzerProfiling;
    /* Vitis AI config JSON (runner-options "config-file"), as ml_vart does. */
    if (!m_runnerConfig.configJson.empty()) {
      if (!std::filesystem::exists(m_runnerConfig.configJson)) {
        APP_LOG(AppLogLevel::ERROR, m_logLevel, "Vitis AI config file not found: %s",
                m_runnerConfig.configJson.c_str());
        return false;
      }
      APP_LOG(AppLogLevel::INFO, m_logLevel, "Using Vitis AI config file: %s",
              m_runnerConfig.configJson.c_str());
      options["config_json"] = m_runnerConfig.configJson;
    }
    /* llm_multi_turn follows enabled. The runner forwards llm_kvcache_shift,
     * llm_kv_n_keep, and llm_kv_n_discard only when llm_multi_turn is already
     * true, and ignores them otherwise, so they are set only in that case. */
    /* For prefill-only multi-turn is turned off */
    if (!m_prefillLogitsPath.empty()) m_multiTurn.enabled = false;
    options["llm_multi_turn"] = m_multiTurn.enabled;
    if (m_multiTurn.enabled) {
      options["llm_kvcache_shift"] = m_multiTurn.kvcacheShift;
      options["llm_kv_n_keep"] = m_multiTurn.kvNKeep;
      options["llm_kv_n_discard"] = m_multiTurn.kvNDiscard;
    }

    m_runner = vart::LlmRunnerFactory::create_runner(vart::RunnerType::VAIML, m_modelPath, options);
  } catch (const std::exception& e) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "Failed to create vart::LlmRunner: %s", e.what());
    return false;
  }
  if (!m_runner) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "vart::LlmRunnerFactory returned a null runner");
    return false;
  }

  /* LLMRunner returns ONE merged list per direction/type containing both graphs'
   * tensors, disambiguated by a "prefill_"/"decode_" name prefix */
  const std::vector<vart::NpuTensorInfo> allInputInfos =
      m_runner->get_tensors_info(vart::TensorDirection::INPUT, m_runnerConfig.inputTensorType);
  const std::vector<vart::NpuTensorInfo> allOutputInfos =
      m_runner->get_tensors_info(vart::TensorDirection::OUTPUT, m_runnerConfig.outputTensorType);

  if (allInputInfos.empty() || allOutputInfos.empty()) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel,
            "Model metadata returned no tensors. Merged INPUT count=%zu OUTPUT count=%zu",
            allInputInfos.size(), allOutputInfos.size());
    return false;
  }

  m_prefill_inputInfos  = filter_by_prefix(allInputInfos,  kPrefillPrefix);
  m_prefill_outputInfos = filter_by_prefix(allOutputInfos, kPrefillPrefix);
  m_decode_inputInfos   = filter_by_prefix(allInputInfos,  kDecodePrefix);
  m_decode_outputInfos  = filter_by_prefix(allOutputInfos, kDecodePrefix);

  /* Re-fetch metadata for each overridden tensor so its info matches the
   * per-tensor type we passed to create_runner (dtype/shape/strides/size). */
  const std::string kInputOptPrefix  = "input_tensor_type.";
  const std::string kOutputOptPrefix = "output_tensor_type.";
  auto applyOverride = [&](std::vector<vart::NpuTensorInfo>& infos, const std::string& name,
                           vart::TensorType type) {
    for (auto& info : infos) {
      if (info.name == name) {
        info = m_runner->get_tensor_info_by_name(name, type);
        return;
      }
    }
  };
  for (const auto& [key, val] : m_tensorTypeOverrides) {
    const vart::TensorType type = ToTensorType(val);
    if (key.rfind(kInputOptPrefix, 0) == 0) {
      const std::string name = key.substr(kInputOptPrefix.size());
      const bool isPrefill = name.rfind(kPrefillPrefix, 0) == 0;
      applyOverride(isPrefill ? m_prefill_inputInfos : m_decode_inputInfos, name, type);
    } else if (key.rfind(kOutputOptPrefix, 0) == 0) {
      const std::string name = key.substr(kOutputOptPrefix.size());
      const bool isPrefill = name.rfind(kPrefillPrefix, 0) == 0;
      applyOverride(isPrefill ? m_prefill_outputInfos : m_decode_outputInfos, name, type);
    }
  }

  if (m_prefill_inputInfos.empty() || m_prefill_outputInfos.empty() ||
      m_decode_inputInfos.empty() || m_decode_outputInfos.empty()) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel,
            "Model metadata is missing prefill_/decode_ prefixed tensors. "
            "Merged INPUT count=%zu OUTPUT count=%zu",
            allInputInfos.size(), allOutputInfos.size());
    return false;
  }

  if (static_cast<int>(m_logLevel) >= static_cast<int>(AppLogLevel::INFO)) {
    LogTensorInfo();
  }

  /* attention_mask and logits are mandatory. Exactly one of input_ids and
   * inputs_embeds must be set: a text LLM sets input_ids, a VLM sets inputs_embeds.
   * Both phases must expose each name that is checked, plus every caller-supplied
   * compiled name. */
  if (m_runnerConfig.attentionMaskName.empty() || m_runnerConfig.logitsName.empty()) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "attention mask and logits names are required");
    return false;
  }
  const bool hasInputIds = !m_runnerConfig.inputIdsName.empty();
  const bool hasEmbeds = !m_runnerConfig.inputsEmbedsName.empty();
  if (hasInputIds == hasEmbeds) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel,
            hasInputIds ? "decoder has both input_ids ('%s') and inputs_embeds ('%s'); exactly one is allowed"
                        : "decoder has neither input_ids nor inputs_embeds; exactly one is required",
            m_runnerConfig.inputIdsName.c_str(), m_runnerConfig.inputsEmbedsName.c_str());
    return false;
  }
  std::vector<std::string> expectedInputs = m_runnerConfig.compiledInputNames;
  std::vector<std::string> expectedOutputs = m_runnerConfig.compiledOutputNames;
  auto addName = [](std::vector<std::string>& names, const std::string& name) {
    if (name.empty()) return;
    if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
  };
  addName(expectedInputs, m_runnerConfig.attentionMaskName);
  addName(expectedOutputs, m_runnerConfig.logitsName);
  addName(expectedInputs, m_runnerConfig.inputIdsName);
  addName(expectedInputs, m_runnerConfig.inputsEmbedsName);
  addName(expectedInputs, m_runnerConfig.positionIdsName);
  if (!RequireCompiledNames("input", expectedInputs, m_prefill_inputInfos, m_decode_inputInfos, m_logLevel) ||
      !RequireCompiledNames("output", expectedOutputs, m_prefill_outputInfos, m_decode_outputInfos, m_logLevel)) {
    return false;
  }
  for (const bool isPrefill : {true, false}) {
    const std::vector<vart::NpuTensorInfo>& infos = isPrefill ? m_prefill_inputInfos : m_decode_inputInfos;
    for (const auto& info : infos) {
      const std::string base = base_tensor_name(info.name);
      if (std::find(expectedInputs.begin(), expectedInputs.end(), base) != expectedInputs.end()) continue;
      APP_LOG(AppLogLevel::WARNING, m_logLevel,
              "decoder %s input '%s' is not a configured compiled name and is zero-filled",
              isPrefill ? "prefill" : "decode", base.c_str());
    }
  }

  /* Resolve, by base (un-prefixed) name against the decode graph for attention_mask and logits
   * for finding the mask length and vocab size. Since prefill and decode share the same tensors,
   * we can use the decode graph to find the mask length and vocab size. */
  const auto maskIt = std::find_if(m_decode_inputInfos.begin(), m_decode_inputInfos.end(),
                                   [&](const auto& t) { return base_tensor_name(t.name) == m_runnerConfig.attentionMaskName; });
  const auto logitsIt = std::find_if(m_decode_outputInfos.begin(), m_decode_outputInfos.end(),
                                     [&](const auto& t) { return base_tensor_name(t.name) == m_runnerConfig.logitsName; });
  if (maskIt == m_decode_inputInfos.end() || logitsIt == m_decode_outputInfos.end()) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel,
            "Model must expose mask '%s' and output '%s'",
            m_runnerConfig.attentionMaskName.c_str(), m_runnerConfig.logitsName.c_str());
    return false;
  }

  /* Element count of the decode attention_mask. Prefill, and embedding decode
   * with multi-turn off, build a leading-ones mask of this length. */
  m_maskLen = maskIt->size;

  vart::LLMConfigInfo llm;
  try {
    llm = m_runner->get_llm_config();
  } catch (const std::exception& e) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "get_llm_config() failed: %s", e.what());
    return false;
  }

  /* Cache logical logits metadata without allocating CPU output buffers. HW
   * shapes can include vocabulary and sequence padding in either phase. */
  try {
    m_prefill_logitsCpuInfo = m_runner->get_tensor_info_by_name(
        kPrefillPrefix + m_runnerConfig.logitsName, vart::TensorType::CPU);
    m_decode_logitsCpuInfo = m_runner->get_tensor_info_by_name(
        kDecodePrefix + m_runnerConfig.logitsName, vart::TensorType::CPU);
  } catch (const std::exception& e) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "Cannot read logical logits metadata: %s", e.what());
    return false;
  }

  /* Prefer the model vocabulary; the fallback must use the unpadded CPU shape. */
  if (llm.vocab_size > 0) {
    m_vocabSize = llm.vocab_size;
  } else if (!m_decode_logitsCpuInfo.shape.empty()) {
    m_vocabSize = static_cast<int64_t>(m_decode_logitsCpuInfo.shape.back());
  }
  if (m_vocabSize <= 0) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel,
            "Could not determine vocab size from get_llm_config() or the logits tensor shape");
    return false;
  }

  /* Resolve runtime parameters from the model metadata. */
  m_compiledPastSeqLen = llm.compiled_past_seq_len;

  if (llm.max_sequence_length > 0) {
    m_maxSeqLen = static_cast<int>(llm.max_sequence_length);
  } else {
    APP_LOG(AppLogLevel::ERROR, m_logLevel,
            "get_llm_config() did not provide a valid max_sequence_length");
    return false;
  }

  if (!llm.eos_token_ids.empty()) {
    m_eosIds = llm.eos_token_ids;
  } else {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "get_llm_config() did not provide eos_token_ids");
    return false;
  }

  /* Use the model's pad token id if it is set,
   * it fills the unused slots of the token input. */
  m_padTokenId = llm.pad_token_id;

  /* The EOS ids decide when a reply ends. List them so a missing chat end marker shows in the log. */
  std::string eosList;
  for (const int64_t id : m_eosIds) {
    if (!eosList.empty()) eosList += ",";
    eosList += std::to_string(id);
  }
  APP_LOG(AppLogLevel::INFO, m_logLevel,
          "LLM config: vocab_size=%ld, eos_count=%zu, eos_ids=[%s], pad_token_id=%ld, max_seq_len=%ld, "
          "compiled_past_seq_len=%ld",
          static_cast<long>(m_vocabSize), m_eosIds.size(), eosList.c_str(), static_cast<long>(m_padTokenId),
          static_cast<long>(llm.max_sequence_length),
          static_cast<long>(m_compiledPastSeqLen));

  /* execute()'s outer input/output dimensions must equal the compiled batch sizes,
   * which can differ between the input and output side. */
  m_inputBatchSize = std::max<size_t>(1, m_runner->get_batch_size(vart::TensorDirection::INPUT));
  m_outputBatchSize = std::max<size_t>(1, m_runner->get_batch_size(vart::TensorDirection::OUTPUT));
  APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Compiled batch size: input=%zu, output=%zu", m_inputBatchSize,
          m_outputBatchSize);

  if (!AllocateIoTensors()) {
    return false;
  }

  APP_LOG(AppLogLevel::DEBUG, m_logLevel,
          "LLM runner ready (prefill %zu/%zu, decode %zu/%zu inputs/outputs, batch=%zu/%zu, "
          "multi-turn=%s, kvcache-shift=%s, max-new-tokens=%d)",
          m_prefill_inputInfos.size(), m_prefill_outputInfos.size(),
          m_decode_inputInfos.size(), m_decode_outputInfos.size(), m_inputBatchSize, m_outputBatchSize,
          m_multiTurn.enabled ? "on" : "off",
          m_multiTurn.kvcacheShift ? "on" : "off", m_multiTurn.maxNewTokens);
  return true;
}

/** @brief Map a case-insensitive "HW"/"CPU" string to the vart::TensorType enum. */
vart::TensorType VartLlmContext::ToTensorType(const std::string& type) {
  std::string t;
  t.reserve(type.size());
  for (char c : type) t.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
  if (t == "CPU") return vart::TensorType::CPU;
  return vart::TensorType::HW;  /* default / "HW" */
}

/** @brief String form of a vart::TensorType, for the create_runner options. */
const char* VartLlmContext::TensorTypeString(vart::TensorType type) {
  return (type == vart::TensorType::CPU) ? "CPU" : "HW";
}

/** @brief Allocate one NpuTensor per model input/output, for every batch slot. */
bool VartLlmContext::AllocateIoTensors() {
  auto allocAll = [&](const std::vector<vart::NpuTensorInfo>& infos,
                      std::vector<std::vector<IoTensor>>& out, size_t batchSize) -> bool {
    out.assign(batchSize, {});
    for (size_t b = 0; b < batchSize; ++b) {
      out[b].reserve(infos.size());
      for (const auto& info : infos) {
        IoTensor t;
        t.info = info;
        try {
          t.tensor = m_runner->allocate_npu_tensor(info);
        } catch (const std::exception& e) {
          APP_LOG(AppLogLevel::ERROR, m_logLevel, "allocate_npu_tensor failed for '%s': %s",
                  info.name.c_str(), e.what());
          return false;
        }
        t.data = t.tensor.get_virtual_address();
        if (!t.data) {
          APP_LOG(AppLogLevel::ERROR, m_logLevel,
                  "allocate_npu_tensor returned no host address for '%s'", info.name.c_str());
          return false;
        }
        out[b].push_back(std::move(t));
      }
    }
    return true;
  };
  if (!allocAll(m_prefill_inputInfos, m_prefill_inputTensors, m_inputBatchSize)) return false;
  if (!allocAll(m_prefill_outputInfos, m_prefill_outputTensors, m_outputBatchSize)) return false;
  if (!allocAll(m_decode_inputInfos, m_decode_inputTensors, m_inputBatchSize)) return false;
  if (!allocAll(m_decode_outputInfos, m_decode_outputTensors, m_outputBatchSize)) return false;
  return true;
}

/** @brief Pack filled inputs, execute one phase, and read that step's logits. */
bool VartLlmContext::ExecuteFilledStep(
    bool isPrefill, size_t validLen, std::vector<float>& logitsOut,
    const std::function<void(std::vector<std::vector<IoTensor>>&)>& fillInputs,
    const std::function<void(double)>& onExecuted) {
  m_runner->set_llm_phase(isPrefill ? vart::LlmPhase::PREFILL : vart::LlmPhase::DECODE);
  std::vector<std::vector<IoTensor>>& inputTensors = isPrefill ? m_prefill_inputTensors : m_decode_inputTensors;
  std::vector<std::vector<IoTensor>>& outputTensors = isPrefill ? m_prefill_outputTensors : m_decode_outputTensors;

  fillInputs(inputTensors);

  std::vector<std::vector<vart::NpuTensor>> inputs(inputTensors.size());
  for (size_t b = 0; b < inputTensors.size(); ++b) {
    inputs[b].reserve(inputTensors[b].size());
    for (auto& t : inputTensors[b]) inputs[b].push_back(t.tensor);
  }
  std::vector<std::vector<vart::NpuTensor>> outputs(outputTensors.size());
  for (size_t b = 0; b < outputTensors.size(); ++b) {
    outputs[b].reserve(outputTensors[b].size());
    for (auto& t : outputTensors[b]) outputs[b].push_back(t.tensor);
  }

  const auto executeStart = std::chrono::high_resolution_clock::now();
  const vart::StatusCode status = m_runner->execute(inputs, outputs);
  const auto executeEnd = std::chrono::high_resolution_clock::now();
  const double executeMs = std::chrono::duration<double, std::milli>(executeEnd - executeStart).count();
  if (isPrefill) m_lastStats.prefillTimeMs += executeMs;
  else m_lastStats.decodeTimeMs += executeMs;

  m_lastStatus = status;
  if (status == vart::StatusCode::CONTEXT_FULL) return false;
  if (status != vart::StatusCode::SUCCESS) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "vart::LlmRunner::execute failed (status=%d)",
            static_cast<int>(status));
    return false;
  }
  if (onExecuted) onExecuted(executeMs);

  /* execute() has synchronized HW output BOs through XRT. Read only the
   * selected logits row; BO sync does not imply BF16-to-FP32 conversion. */
  for (auto& t : outputTensors[0]) {
    if (base_tensor_name(t.info.name) == m_runnerConfig.logitsName) {
      const auto& cpuInfo = isPrefill ? m_prefill_logitsCpuInfo : m_decode_logitsCpuInfo;
      size_t selectedRow = 0;
      if (!ReadLogitsBuffer(t.data, t.info, cpuInfo, m_vocabSize, validLen,
                            logitsOut, &selectedRow)) {
        APP_LOG(AppLogLevel::ERROR, m_logLevel,
                "Invalid logits buffer metadata for '%s': phase=%s vocab=%ld valid_len=%zu "
                "elements=%zu data_bytes=%zu allocation_bytes=%zu",
                t.info.name.c_str(), isPrefill ? "prefill" : "decode", static_cast<long>(m_vocabSize),
                validLen, t.info.size, t.info.size_in_bytes, t.info.allocation_size_in_bytes);
        auto logMetadata = [&](const char* label, const vart::NpuTensorInfo& info) {
          APP_LOG(AppLogLevel::ERROR, m_logLevel,
                  "Logits %s metadata: tensor=%s type=%s dtype=%s layout=%s order=%s "
                  "shape=%s strides=%s elements=%zu data_bytes=%zu allocation_bytes=%zu",
                  label, info.name.c_str(), vart::to_string(info.tensor_type).data(),
                  vart::to_string(info.data_type).data(), vart::to_string(info.memory_layout).data(),
                  joinDims(info.memory_layout_order).c_str(), joinDims(info.shape).c_str(),
                  joinDims(info.strides).c_str(), info.size, info.size_in_bytes,
                  info.allocation_size_in_bytes);
        };
        logMetadata("source", t.info);
        logMetadata("CPU/ONNX", cpuInfo);
        return false;
      }
      APP_LOG(AppLogLevel::DEBUG, m_logLevel,
              "Sampler logits: tensor=%s row=%zu values=%zu source=%s fp32_bytes=%zu",
              t.info.name.c_str(), selectedRow,
              logitsOut.size(), t.info.data_type == vart::DataType::BF16 ? "BF16" : "FP32",
              logitsOut.size() * sizeof(float));
    }
  }
  return true;
}

/** @brief Run one execute() call (prefill or decode) through vart::LlmRunner. */
bool VartLlmContext::RunStep(const std::vector<int64_t>& inputIds,
                            const std::vector<int64_t>& attentionMask,
                            std::vector<float>& logitsOut, bool isPrefill) {
  /* Token ids are padded to the compiled length. Every other input except the mask is zeroed. */
  return ExecuteFilledStep(isPrefill, inputIds.size(), logitsOut,
                           [&](std::vector<std::vector<IoTensor>>& inputTensors) {
                             for (auto& batch : inputTensors) {
                               for (auto& t : batch) {
                                 const std::string base = base_tensor_name(t.info.name);
                                 if (base == m_runnerConfig.inputIdsName) {
                                   /* Real ids, then padId through the compiled length. */
                                   std::vector<int64_t> ids(t.info.size, m_padTokenId);
                                   const size_t nIds = std::min(ids.size(), inputIds.size());
                                   std::copy_n(inputIds.begin(), nIds, ids.begin());
                                   WriteInts(t.tensor, ids.data(), ids.size());
                                 } else if (base == m_runnerConfig.attentionMaskName) {
                                   WriteInts(t.tensor, attentionMask.data(), attentionMask.size());
                                 } else {
                                   /* Any other compiled input (e.g. position ids) is zero-filled. */
                                   std::memset(t.data, 0, t.info.size_in_bytes);
                                 }
                               }
                             }
                           });
}


/** @brief Build a leading-ones attention mask of the compiled length (m_maskLen). */
std::vector<int64_t> VartLlmContext::BuildLeadingMask(int maskOnes) const {
  std::vector<int64_t> mask(m_maskLen, 0);
  const int ones = std::min<int>(maskOnes, static_cast<int>(m_maskLen));
  std::fill_n(mask.begin(), ones, 1);
  return mask;
}

/** @brief Run one single-token step. */
bool VartLlmContext::Decode(int64_t tokenId, std::vector<float>& logitsOut, bool isPrefill) {
  if (tokenId < 0) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "Decode refused a negative token id");
    return false;
  }
  return RunStep({tokenId}, /*attentionMask=*/{}, logitsOut, isPrefill);
}

/** @brief Prefill the whole prompt in a single [1, chunk] execute(). */
bool VartLlmContext::BatchPrefill(const std::vector<int32_t>& promptTokens,
                                 std::vector<float>& logitsOut) {
  if (promptTokens.empty() ||
      (m_maxSeqLen >= 0 && promptTokens.size() > static_cast<size_t>(m_maxSeqLen))) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel,
            "Prefill refused: %zu tokens do not fit the compiled context (%d)",
            promptTokens.size(), m_maxSeqLen);
    m_lastStatus = vart::StatusCode::CONTEXT_FULL;
    return false;
  }
  std::vector<int64_t> chunk(promptTokens.begin(), promptTokens.end());
  std::vector<int64_t> mask = BuildLeadingMask(ToIntSaturating(promptTokens.size()));
  if (!RunStep(chunk, mask, logitsOut, /*isPrefill=*/true)) {
    if (m_lastStatus != vart::StatusCode::CONTEXT_FULL) {
      APP_LOG(AppLogLevel::ERROR, m_logLevel, "Batch prefill execute failed");
    }
    return false;
  }
  return true;
}

/** @brief Draw the next token from @p logits with the active sampler. */
llm_sampler::SampleResult VartLlmContext::SampleNextToken(
    const std::vector<float>& logits, const SamplerParams& params,
    const std::vector<int32_t>& generatedTokens) {
  return ActiveSampler().Draw(logits, params, generatedTokens);
}

/** @brief The sampler set with the JSON config, or the built-in default when none is set. */
ISampler& VartLlmContext::ActiveSampler() {
  if (m_sampler) return *m_sampler;
  return m_defaultSampler;
}

/**
 * @brief Build the request options for the CLI path (Run()) from the JSON sampler settings and the multi-turn reply
 *        cap.
 */
GenerationOptions VartLlmContext::OptionsFromSampler() const {
  GenerationOptions options;
  options.max_tokens = m_multiTurn.maxNewTokens;
  options.temperature = m_samplerParams.temperature;
  options.top_k = std::max(0, m_samplerParams.topK);
  options.top_p = (m_samplerParams.topP > 0.0f && m_samplerParams.topP <= 1.0f) ? m_samplerParams.topP
                                                                                  : 1.0f;
  options.repetition_penalty =
      m_samplerParams.repetitionPenalty > 0.0f ? m_samplerParams.repetitionPenalty : 1.0f;
  options.no_repeat_ngram = std::max(0, m_samplerParams.noRepeatNgram);
  options.top_logprobs = std::max(0, m_samplerParams.topLogprobs);
  if (m_sampler && m_sampler->GetName() == "Greedy") options.temperature = 0.0f;
  return options;
}

namespace {

/** @brief Copy the per-request sampling fields of @p options into SamplerParams for Draw(). */
SamplerParams ParamsFromOptions(const GenerationOptions& options) {
  SamplerParams params;
  params.temperature = options.temperature;
  params.topK = options.top_k;
  params.topP = options.top_p;
  params.repetitionPenalty = options.repetition_penalty;
  params.noRepeatNgram = options.no_repeat_ngram;
  params.topLogprobs = options.top_logprobs;
  params.logprobs = options.logprobs;
  return params;
}

/** @brief A result with ok false, finish reason Error, and @p error as the message. */
GenerationResult FailedResult(const std::string& error) {
  GenerationResult result;
  result.ok = false;
  result.finish_reason = GenerationFinishReason::Error;
  result.error = error;
  return result;
}

/** @brief true when @p text ends inside a UTF-8 sequence, or with U+FFFD from a split byte sequence. */
bool EndsWithIncompleteUtf8(const std::string& text) {
  static const std::string kReplacement = "\xEF\xBF\xBD";
  if (text.size() >= kReplacement.size() &&
      text.compare(text.size() - kReplacement.size(), kReplacement.size(), kReplacement) == 0) {
    return true;
  }
  size_t i = text.size();
  size_t continuation = 0;
  while (i > 0 && continuation < 3 && (std::char_traits<char>::to_int_type(text[i - 1]) & 0xC0) == 0x80) {
    ++continuation;
    --i;
  }
  if (i == 0) return continuation > 0;
  const int lead = std::char_traits<char>::to_int_type(text[i - 1]);
  size_t length = 1;
  if ((lead & 0xE0) == 0xC0) {
    length = 2;
  } else if ((lead & 0xF0) == 0xE0) {
    length = 3;
  } else if ((lead & 0xF8) == 0xF0) {
    length = 4;
  }
  return continuation + 1 < length;
}

/** @brief Attach @p stats to @p value and log the outcome at INFO. */
GenerationResult Finished(GenerationResult&& value, const GenerationStats& stats, AppLogLevel logLevel) {
  value.stats = stats;
  APP_LOG(AppLogLevel::INFO, logLevel,
          "Generation done {\n"
          "  ok             : %d\n"
          "  finish_reason  : %s\n"
          "  error          : '%s'\n"
          "  prefill_tokens : %d\n"
          "  decode_tokens  : %d\n"
          "  visible_tokens : %zu\n"
          "  text_bytes     : %zu\n"
          "  prefill_ms     : %.2f\n"
          "  decode_ms      : %.2f\n"
          "  text           : '%s'\n"
          "}",
          value.ok ? 1 : 0, FinishReasonName(value.finish_reason), value.error.c_str(),
          value.stats.prefillTokens, value.stats.decodeTokens, value.tokens.size(), value.text.size(),
          value.stats.prefillTimeMs, value.stats.decodeTimeMs, value.text.c_str());
  return std::move(value);
}

/**
 * @brief Reply budget after prefill. A negative @p maxTokens decodes until the window is full; otherwise it is clamped
 *        to @p remaining unless KV-cache shift frees room.
 */
int ReplyBudget(int maxTokens, int remaining, bool kvcacheShift) {
  if (maxTokens < 0) return remaining;
  if (!kvcacheShift) return std::min(maxTokens, remaining);
  return maxTokens;
}

}  // namespace

/** @brief Write the prefill logits to the prefill logits file, for prefill-only runs. */
std::string VartLlmContext::WritePrefillLogits(size_t promptRows, const std::vector<int32_t>& tokens) {
  std::ofstream out(m_prefillLogitsPath, std::ios::trunc);
  if (!out) return "cannot open prefill logits file: " + m_prefillLogitsPath;
  if (!tokens.empty()) {
    out << "# tokens";
    for (int32_t id : tokens) out << ' ' << id;
    out << '\n';
  }
  out << std::setprecision(std::numeric_limits<float>::max_digits10);
  const IoTensor& t = FindIoTensor(m_runnerConfig.logitsName, /*isPrefill=*/true, 0, /*input=*/false);
  const auto& cpuShape = m_prefill_logitsCpuInfo.shape;
  const size_t logicalRows = cpuShape.size() >= 2 ? cpuShape[cpuShape.size() - 2] : 0;
  /* A graph that keeps only the last token's logits has one logical row. */
  const size_t rows = logicalRows == 1 ? 1 : promptRows;
  if (logicalRows == 1 && promptRows > 1) {
    APP_LOG(AppLogLevel::WARNING, m_logLevel,
            "Prefill logits hold only the last token's row; writing 1 row for %zu prompt tokens", promptRows);
  }
  std::vector<float> row;
  for (size_t r = 0; r < rows; ++r) {
    /* ReadLogitsBuffer validates layout, dtype and bounds, and reads logical row r. */
    if (!ReadLogitsBuffer(t.data, t.info, m_prefill_logitsCpuInfo, m_vocabSize, r + 1, row)) {
      return "invalid prefill logits layout for row " + std::to_string(r) + " (logical rows " +
             std::to_string(logicalRows) + ")";
    }
    for (size_t c = 0; c < row.size(); ++c) out << row[c] << (c + 1 == row.size() ? '\n' : ' ');
  }
  out.close();
  if (!out) return "failed to write prefill logits to " + m_prefillLogitsPath;
  APP_LOG(AppLogLevel::INFO, m_logLevel, "Wrote %zu prefill logit rows (%ld values each) to %s", rows,
          static_cast<long>(m_vocabSize), m_prefillLogitsPath.c_str());
  return "";
}

/** @brief Tokenize the formatted prompt, run prefill and the decode loop. */
GenerationResult VartLlmContext::GenerateWithOptions(const std::string& formatted,
                                                     const GenerationOptions& options,
                                                     bool continuation, TokenCallback on_token,
                                                     CancelCallback cancel) {
  APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Formatted prompt: '%s'", formatted.c_str());
  std::vector<int32_t> promptTokens;
  if (m_tokenizer) promptTokens = EncodePrompt(formatted, continuation);
  return GenerateFromTokens(std::move(promptTokens), options, continuation, std::move(on_token),
                            std::move(cancel));
}

/** @brief Prefill token ids that are already encoded, then run the decode loop. */
GenerationResult VartLlmContext::GenerateFromTokens(std::vector<int32_t> promptTokens,
                                                    const GenerationOptions& options, bool continuation,
                                                    TokenCallback on_token, CancelCallback cancel) {
  m_lastStats = GenerationStats{};
  m_runStatus = LlmRunStatus::Failed;
  auto finish = [&](GenerationResult&& value) { return Finished(std::move(value), m_lastStats, m_logLevel); };

  APP_LOG(AppLogLevel::INFO, m_logLevel,
          "Request options: max_tokens=%d temperature=%.3f top_k=%d top_p=%.3f repetition_penalty=%.3f "
          "no_repeat_ngram=%d seed=%s stop_strings=%zu logprobs=%d top_logprobs=%d continuation=%d",
          options.max_tokens, static_cast<double>(options.temperature), options.top_k,
          static_cast<double>(options.top_p), static_cast<double>(options.repetition_penalty),
          options.no_repeat_ngram, options.seed ? std::to_string(*options.seed).c_str() : "unset",
          options.stop.size(), options.logprobs ? 1 : 0, options.top_logprobs, continuation ? 1 : 0);
  const std::string invalid = ValidateGenerationOptions(options);
  if (!invalid.empty()) return finish(FailedResult(invalid));
  if (!m_tokenizer) return finish(FailedResult("tokenizer is not set"));
  if (!m_runner) return finish(FailedResult("runner is not initialized"));
  if (UsesEmbeds()) {
    return finish(FailedResult("decoder takes inputs_embeds, not input_ids; use GenerateEmbedsFromManifest()"));
  }

  if (options.seed) ActiveSampler().SetSeed(*options.seed);

  /* Prefill-only scores the end of the prompt, so a long prompt keeps its last tokens. */
  if (!m_prefillLogitsPath.empty() && m_maxSeqLen > 0 && promptTokens.size() > static_cast<size_t>(m_maxSeqLen)) {
    APP_LOG(AppLogLevel::WARNING, m_logLevel, "Prefill-only: dropping the first %zu of %zu prompt tokens (window %d)",
            promptTokens.size() - static_cast<size_t>(m_maxSeqLen), promptTokens.size(), m_maxSeqLen);
    promptTokens.erase(promptTokens.begin(), promptTokens.end() - m_maxSeqLen);
  }
  if (m_logLevel >= AppLogLevel::DEBUG) {
    std::string ids;
    for (int32_t id : promptTokens) {
      if (!ids.empty()) ids += ' ';
      ids += std::to_string(id);
    }
    APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Prompt tokens (%zu, continuation=%d, prepended_last=%d): %s",
            promptTokens.size(), continuation ? 1 : 0, (continuation && m_lastSampledToken >= 0) ? 1 : 0,
            ids.c_str());
  }
  if (promptTokens.empty()) return finish(FailedResult("tokenizer returned an empty sequence"));

  GenerationResult result;
  if (m_maxSeqLen >= 0 && promptTokens.size() > static_cast<size_t>(m_maxSeqLen)) {
    APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Prompt refused: %zu tokens exceed the compiled window (%d)",
            promptTokens.size(), m_maxSeqLen);
    m_runStatus = LlmRunStatus::ContextFull;
    result.ok = false;
    result.finish_reason = GenerationFinishReason::ContextLimit;
    result.error = "prompt leaves no room for completion in the context window (" +
                   std::to_string(promptTokens.size()) + " tokens)";
    return finish(std::move(result));
  }

  APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Prefill: %zu tokens, remaining capacity before=%d",
          promptTokens.size(), EstimateRemainingCapacity());
  std::vector<float> logitsOut;
  if (!BatchPrefill(promptTokens, logitsOut)) {
    APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Prefill failed (status=%d)", static_cast<int>(m_lastStatus));
    if (m_lastStatus == vart::StatusCode::CONTEXT_FULL) {
      m_runStatus = LlmRunStatus::ContextFull;
      result.ok = false;
      result.finish_reason = GenerationFinishReason::ContextLimit;
      result.error = "context_full";
      return finish(std::move(result));
    }
    return finish(FailedResult("prefill failed"));
  }
  m_lastStats.prefillTokens = ToIntSaturating(promptTokens.size());

  if (!m_prefillLogitsPath.empty()) {
    const std::string error = WritePrefillLogits(promptTokens.size(), promptTokens);
    if (!error.empty()) return finish(FailedResult(error));
    m_runStatus = LlmRunStatus::Ok;
    result.ok = true;
    result.finish_reason = GenerationFinishReason::None;
    return finish(std::move(result));
  }

  const int remaining = EstimateRemainingCapacity();
  const int maxNewTokens = ReplyBudget(options.max_tokens, remaining, KvcacheShiftEnabled());
  APP_LOG(AppLogLevel::DEBUG, m_logLevel,
          "Prefill done in %.2f ms: remaining capacity=%d kvcache_shift=%d max_new_tokens=%d",
          m_lastStats.prefillTimeMs, remaining, KvcacheShiftEnabled() ? 1 : 0, maxNewTokens);

  const DecodeStepFn step = [this](int32_t token, std::vector<float>& logits) {
    return Decode(static_cast<int64_t>(token), logits, /*isPrefill=*/false);
  };
  return DecodeLoop(logitsOut, options, maxNewTokens, step, on_token, cancel);
}

/** @brief Sample and decode up to @p maxNewTokens tokens after a prefill. */
GenerationResult VartLlmContext::DecodeLoop(std::vector<float>& logitsOut, const GenerationOptions& options,
                                            int maxNewTokens, const DecodeStepFn& decodeStep,
                                            const TokenCallback& on_token, const CancelCallback& cancel) {
  const SamplerParams draw_params = ParamsFromOptions(options);
  auto finish = [&](GenerationResult&& value) { return Finished(std::move(value), m_lastStats, m_logLevel); };

  GenerationResult result;
  if (maxNewTokens <= 0) {
    APP_LOG(AppLogLevel::DEBUG, m_logLevel, "No room left for a reply after prefill");
    m_conversationStarted = true;
    m_lastSampledToken = -1;
    m_runStatus = LlmRunStatus::Ok;
    result.ok = true;
    result.finish_reason = GenerationFinishReason::ContextLimit;
    return finish(std::move(result));
  }

  StopSession stops(options.stop);
  std::vector<int32_t> generatedTokens;
  generatedTokens.reserve(static_cast<size_t>(maxNewTokens));
  auto log_sample = [&](int step, const llm_sampler::SampleResult& sample) {
    if (m_logLevel < AppLogLevel::DEBUG) return;
    const int eos = IsEos(sample.id) ? 1 : 0;
    /* Draw() leaves logprob at 0 unless the request asked for logprobs. */
    if (!draw_params.logprobs && draw_params.topLogprobs <= 0) {
      APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Step %d sampled id=%d eos=%d", step, sample.id, eos);
      return;
    }
    std::string alternatives;
    for (const llm_sampler::TokenAlternative& alt : sample.top_logprobs) {
      if (!alternatives.empty()) alternatives += ", ";
      alternatives += std::to_string(alt.id) + ":" + std::to_string(alt.logprob);
    }
    APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Step %d sampled id=%d logprob=%.4f eos=%d top=[%s]", step,
            sample.id, static_cast<double>(sample.logprob), eos, alternatives.c_str());
  };
  GeneratedToken newest;
  /* Every visible character goes through here, so result.text equals the streamed token texts. */
  auto emit = [&](const std::string& text) {
    if (text.empty()) return;
    GeneratedToken token = newest;
    token.text_offset = result.text.size();
    token.text = text;
    result.text += text;
    result.tokens.push_back(std::move(token));
    const GeneratedToken& out = result.tokens.back();
    APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Emit token id=%d offset=%zu text='%s'", out.id, out.text_offset,
            out.text.c_str());
    if (on_token) on_token(out);
  };
  /* Incremental detokenization: decode the ids of the last emitted step (context) plus the ids since
   * (pending) and emit what goes beyond the context text. Decoding with context keeps SentencePiece
   * leading spaces, and a step ending inside a UTF-8 character waits for the next token. */
  std::vector<int32_t> context;
  std::vector<int32_t> pending;
  std::string context_text;
  auto decode_window = [&]() {
    std::vector<int32_t> window = context;
    window.insert(window.end(), pending.begin(), pending.end());
    return m_tokenizer->Decode(window, /*skip_special_tokens=*/true);
  };
  auto decode_text = [&](bool final_step) -> std::string {
    if (pending.empty()) return {};
    const std::string text = decode_window();
    if (text.size() <= context_text.size()) return {};
    if (!final_step && EndsWithIncompleteUtf8(text)) return {};
    std::string delta = text.substr(context_text.size());
    context.swap(pending);
    pending.clear();
    context_text = m_tokenizer->Decode(context, /*skip_special_tokens=*/true);
    return delta;
  };
  /* Text still held by the detokenizer or StopSession is streamed as one more entry with the newest token's id. */
  auto last_str = [&]() {
    bool matched = false;
    std::string tail = stops.Push(decode_text(/*final_step=*/true), matched);
    if (!matched) tail += stops.Release();
    if (!tail.empty()) APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Releasing held text '%s'", tail.c_str());
    emit(tail);
  };
  auto append = [&](const llm_sampler::SampleResult& sample) {
    generatedTokens.push_back(sample.id);
    pending.push_back(sample.id);
    if (m_lastStats.decodeTokens < std::numeric_limits<int>::max()) ++m_lastStats.decodeTokens;
    bool matched = false;
    const std::string raw = decode_text(/*final_step=*/false);
    const std::string piece = stops.Push(raw, matched);
    APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Token %d text='%s' visible='%s' stop_matched=%d", sample.id,
            raw.c_str(), piece.c_str(), matched ? 1 : 0);
    newest.id = sample.id;
    newest.logprob = sample.logprob;
    emit(piece);
    return matched;
  };

  llm_sampler::SampleResult sample = SampleNextToken(logitsOut, draw_params, generatedTokens);
  log_sample(0, sample);
  if (IsEos(sample.id)) {
    APP_LOG(AppLogLevel::DEBUG, m_logLevel, "EOS sampled right after prefill");
    m_conversationStarted = true;
    m_lastSampledToken = -1;
    m_runStatus = LlmRunStatus::Ok;
    result.ok = true;
    result.finish_reason = GenerationFinishReason::Eos;
    return finish(std::move(result));
  }
  if (append(sample)) {
    m_conversationStarted = true;
    m_lastSampledToken = sample.id;
    m_runStatus = LlmRunStatus::Ok;
    result.ok = true;
    result.finish_reason = GenerationFinishReason::StopSequence;
    return finish(std::move(result));
  }

  int32_t nextToken = sample.id;
  for (int step = 1; step < maxNewTokens; ++step) {
    if (cancel && cancel()) {
      APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Cancelled at step %d", step);
      last_str();
      result.ok = true;
      result.finish_reason = GenerationFinishReason::Cancelled;
      m_runStatus = LlmRunStatus::Ok;
      m_conversationStarted = true;
      m_lastSampledToken = nextToken;
      return finish(std::move(result));
    }
    if (!decodeStep(nextToken, logitsOut)) {
      APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Decode of token %d failed at step %d (status=%d)", nextToken,
              step, static_cast<int>(m_lastStatus));
      if (m_lastStatus == vart::StatusCode::CONTEXT_FULL) {
        last_str();
        result.ok = true;
        result.finish_reason = GenerationFinishReason::ContextLimit;
        m_runStatus = LlmRunStatus::Ok;
        m_conversationStarted = true;
        m_lastSampledToken = nextToken;
        return finish(std::move(result));
      }
      result.ok = false;
      result.finish_reason = GenerationFinishReason::Error;
      result.error = "decode failed";
      return finish(std::move(result));
    }
    APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Decode step %d: remaining capacity=%d", step,
            EstimateRemainingCapacity());
    sample = SampleNextToken(logitsOut, draw_params, generatedTokens);
    log_sample(step, sample);
    if (IsEos(sample.id)) {
      last_str();
      result.ok = true;
      result.finish_reason = GenerationFinishReason::Eos;
      m_runStatus = LlmRunStatus::Ok;
      m_conversationStarted = true;
      m_lastSampledToken = -1;
      return finish(std::move(result));
    }
    nextToken = sample.id;
    if (append(sample)) {
      result.ok = true;
      result.finish_reason = GenerationFinishReason::StopSequence;
      m_runStatus = LlmRunStatus::Ok;
      m_conversationStarted = true;
      m_lastSampledToken = nextToken;
      return finish(std::move(result));
    }
  }

  APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Reached max_new_tokens=%d", maxNewTokens);
  last_str();
  result.ok = true;
  result.finish_reason = GenerationFinishReason::MaxTokens;
  m_runStatus = LlmRunStatus::Ok;
  m_conversationStarted = true;
  m_lastSampledToken = nextToken;
  return finish(std::move(result));
}

/** @brief CLI turn: format @p prompt, generate with the JSON sampler settings, and print why the reply ended. */
std::string VartLlmContext::GenerateText(const std::string& prompt, TokenCallback on_token,
                                         CancelCallback cancel) {
  APP_LOG(AppLogLevel::INFO, m_logLevel, "GenerateText() called with a %zu-byte prompt", prompt.size());
  APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Prompt: '%s'", prompt.c_str());
  const bool streaming = static_cast<bool>(on_token);
  const GenerationResult result = GenerateWithOptions(FormatPrompt(prompt), OptionsFromSampler(),
                                                      m_conversationStarted, std::move(on_token), std::move(cancel));
  /* Streamed text ends without a line break, so the messages below start on a new line. */
  if (streaming && !result.text.empty()) std::cout << std::endl;
  if (result.finish_reason == GenerationFinishReason::ContextLimit && result.stats.prefillTokens > 0 &&
      result.stats.decodeTokens == 0) {
    std::cout << "No room left for a reply." << std::endl;
  } else if (result.finish_reason == GenerationFinishReason::ContextLimit && result.stats.decodeTokens > 0) {
    std::cout << "Context window is full; ending the reply." << std::endl;
  } else if (result.finish_reason == GenerationFinishReason::MaxTokens) {
    std::cout << "Reached max tokens limit (" << result.stats.decodeTokens << ")" << std::endl;
  } else if (result.finish_reason == GenerationFinishReason::Cancelled) {
    std::cout << "Reply stopped." << std::endl;
  }
  if (!result.ok) return "";
  return result.text;
}

/**
 * @brief Format @p prompt for the current turn and generate with per-request @p options. Continues the conversation in
 *        the KV cache when one is started.
 */
GenerationResult VartLlmContext::Generate(const std::string& prompt, const GenerationOptions& options,
                                          TokenCallback on_token, CancelCallback cancel) {
  APP_LOG(AppLogLevel::INFO, m_logLevel, "Generate() called with a %zu-byte prompt", prompt.size());
  APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Prompt: '%s'", prompt.c_str());
  return GenerateWithOptions(FormatPrompt(prompt), options, m_conversationStarted, std::move(on_token),
                             std::move(cancel));
}

/**
 * @brief Prefill @p history and @p prompt as one new conversation, then decode. Fails when the KV cache already holds a
 *        conversation.
 */
GenerationResult VartLlmContext::GenerateConversation(const std::vector<ChatExchange>& history,
                                                      const std::string& prompt, const GenerationOptions& options,
                                                      TokenCallback on_token, CancelCallback cancel) {
  APP_LOG(AppLogLevel::INFO, m_logLevel,
          "GenerateConversation() called with %zu earlier exchanges and a %zu-byte prompt", history.size(),
          prompt.size());
  if (m_conversationStarted) {
    m_lastStats = GenerationStats{};
    m_runStatus = LlmRunStatus::Failed;
    return Finished(FailedResult("GenerateConversation() needs a cleared KV cache"), m_lastStats, m_logLevel);
  }
  std::vector<int32_t> promptTokens;
  if (m_tokenizer) promptTokens = EncodeConversation(m_systemPrompt, history, prompt);
  return GenerateFromTokens(std::move(promptTokens), options, /*continuation=*/false, std::move(on_token),
                            std::move(cancel));
}

/** @brief Encode @p formatted for prefill. */
std::vector<int32_t> VartLlmContext::EncodePrompt(const std::string& formatted, bool continuation) const {
  std::vector<int32_t> tokens = m_tokenizer->Encode(formatted, !continuation);
  if (!continuation) return tokens;
  std::vector<int32_t> prefix;
  if (m_lastSampledToken >= 0) prefix.push_back(m_lastSampledToken);
  const int32_t turnEnd = TurnEndId();
  if (turnEnd >= 0) prefix.push_back(turnEnd);
  tokens.insert(tokens.begin(), prefix.begin(), prefix.end());
  return tokens;
}

/** @brief Id that closes an assistant reply in the configured template. */
int32_t VartLlmContext::TurnEndId() const {
  /* <｜end▁of▁sentence｜>: U+FF5C around the text, U+2581 between the words. */
  static const std::string kDeepSeekEnd =
      "<\xef\xbd\x9c" "end" "\xe2\x96\x81" "of" "\xe2\x96\x81" "sentence" "\xef\xbd\x9c>";
  std::string marker;
  switch (m_promptFormat) {
    case PromptFormat::ChatML:   marker = "<|im_end|>"; break;
    case PromptFormat::Llama3:   marker = "<|eot_id|>"; break;
    case PromptFormat::DeepSeek: marker = kDeepSeekEnd; break;
    /* OLMo ends a reply with its EOS token. */
    case PromptFormat::Olmo:     return m_eosIds.empty() ? -1 : static_cast<int32_t>(m_eosIds.front());
    default:                     return -1;
  }
  if (!m_tokenizer) return -1;
  try {
    return m_tokenizer->TokenToId(marker);
  } catch (const std::exception&) {
    return -1;
  }
}

/* Each piece is encoded on its own, as the turns of Generate() are, so the ids match a conversation
 * built turn by turn. Only the first piece gets BOS, and TurnEndId() follows each reply. */
std::vector<int32_t> VartLlmContext::EncodeConversation(const std::string& system,
                                                        const std::vector<ChatExchange>& history,
                                                        const std::string& prompt) const {
  std::vector<int32_t> tokens;
  auto append = [&](const std::string& text, bool first) {
    const std::vector<int32_t> ids = m_tokenizer->Encode(text, first);
    tokens.insert(tokens.end(), ids.begin(), ids.end());
  };
  const int32_t turnEnd = TurnEndId();
  bool first = true;
  for (const ChatExchange& exchange : history) {
    append(FormatPrompt(exchange.user, first, system), first);
    first = false;
    if (!exchange.assistant.empty()) append(exchange.assistant, false);
    if (turnEnd >= 0) tokens.push_back(turnEnd);
  }
  append(FormatPrompt(prompt, first, system), first);
  return tokens;
}

/** @brief Prefill size of @p prompt as a first turn. Reads no conversation state. -1 without a tokenizer. */
int VartLlmContext::CountPromptTokens(const std::string& prompt) const {
  if (!m_tokenizer) return -1;
  return ToIntSaturating(EncodePrompt(FormatPrompt(prompt, /*firstTurn=*/true), false).size());
}

/** @brief Prefill size of GenerateConversation(@p history, @p prompt) with the configured system prompt. */
int VartLlmContext::CountConversationTokens(const std::vector<ChatExchange>& history,
                                            const std::string& prompt) const {
  return CountConversationTokens(m_systemPrompt, history, prompt);
}

/** @brief Prefill size of a conversation that uses @p system. Reads no conversation state. -1 without a tokenizer. */
int VartLlmContext::CountConversationTokens(const std::string& system, const std::vector<ChatExchange>& history,
                                            const std::string& prompt) const {
  if (!m_tokenizer) return -1;
  return ToIntSaturating(EncodeConversation(system, history, prompt).size());
}

/** @brief Free positions in the runner context window: capacity minus n_past. */
int VartLlmContext::EstimateRemainingCapacity() const {
  if (!m_runner) return 0;
  try {
    const vart::LlmContextState state = m_runner->get_llm_context_state();
    const int64_t room = std::max<int64_t>(0, state.capacity - state.n_past);
    return static_cast<int>(std::min<int64_t>(room, std::numeric_limits<int>::max()));
  } catch (const std::exception& e) {
    APP_LOG(AppLogLevel::WARNING, m_logLevel, "get_llm_context_state failed: %s", e.what());
    return 0;
  }
}

/** @brief Reply room after an embeddings prefill. */
int VartLlmContext::EstimateEmbedRemainingCapacity(int validTokens) const {
  int64_t window = static_cast<int64_t>(m_maskLen);
  if (m_maxSeqLen > 0 && (window <= 0 || static_cast<int64_t>(m_maxSeqLen) < window)) {
    window = m_maxSeqLen;
  }
  const int64_t room = std::max<int64_t>(0, window - validTokens);
  APP_LOG(AppLogLevel::DEBUG, m_logLevel, "Embedding window=%ld valid_tokens=%d room=%ld",
          static_cast<long>(window), validTokens, static_cast<long>(room));
  return static_cast<int>(std::min<int64_t>(room, std::numeric_limits<int>::max()));
}

/**
 * @brief Clear the runner KV cache and start a new conversation. The next Generate() is a first turn again, with BOS
 *        and the system prompt.
 */
bool VartLlmContext::ClearKVCache() {
  if (!m_runner) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "Cannot clear the conversation: runner is not initialized");
    return false;
  }
  try {
    m_runner->clear_llm_kvcache();
  } catch (const std::exception& e) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "clear_llm_kvcache failed: %s", e.what());
    return false;
  }
  m_conversationStarted = false;
  m_lastSampledToken = -1;
  m_runStatus = LlmRunStatus::Ok;
  return true;
}

/** @brief Run generation for a prompt. */
LlmRunResult VartLlmContext::Run(const std::string& prompt, TokenCallback on_token, CancelCallback cancel) {
  try {
    if (!m_tokenizer) {
      APP_LOG(AppLogLevel::ERROR, m_logLevel, "Runner has no tokenizer set");
      return {"", LlmRunStatus::Failed};
    }

    std::string result = GenerateText(prompt, std::move(on_token), std::move(cancel));
    if (m_runStatus == LlmRunStatus::ContextFull) {
      std::cout << "Context is full; this turn was not added." << std::endl;
      return {"", LlmRunStatus::ContextFull};
    }
    if (m_runStatus != LlmRunStatus::Ok) {
      APP_LOG(AppLogLevel::ERROR, m_logLevel, "Generation failed or produced no text");
      return {"", LlmRunStatus::Failed};
    }

    return {CleanForCli(result), LlmRunStatus::Ok};
  } catch (const std::exception& e) {
    m_runStatus = LlmRunStatus::Failed;
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "Error: %s", e.what());
    return {"", LlmRunStatus::Failed};
  }
}

/** @brief Append stop ids to the EOS list that IsEos() checks. */
void VartLlmContext::AddStopIds(const std::vector<int64_t>& ids) {
  for (const int64_t id : ids) {
    if (std::find(m_eosIds.begin(), m_eosIds.end(), id) == m_eosIds.end()) {
      m_eosIds.push_back(id);
    }
  }
}

/** @brief Encode @p text with the tokenizer. Throws std::runtime_error when no tokenizer is set. */
std::vector<llm_tokenizer::TokenId> VartLlmContext::Encode(const std::string& text, bool addSpecialTokens) {
  if (!m_tokenizer) {
    throw std::runtime_error("No tokenizer set");
  }
  return m_tokenizer->Encode(text, addSpecialTokens);
}

/** @brief Vocab id of @p token. Throws std::runtime_error when no tokenizer is set. */
llm_tokenizer::TokenId VartLlmContext::TokenToId(const std::string& token) {
  if (!m_tokenizer) {
    throw std::runtime_error("No tokenizer set");
  }
  return m_tokenizer->TokenToId(token);
}

/** @brief Compiled shape of one tensor, matched after the phase prefix is removed. */
std::vector<uint32_t> VartLlmContext::TensorShape(const std::string& baseName, bool isPrefill) const {
  if (!m_runner) return {};
  const std::vector<vart::NpuTensorInfo>& inputs = isPrefill ? m_prefill_inputInfos : m_decode_inputInfos;
  const std::vector<vart::NpuTensorInfo>& outputs = isPrefill ? m_prefill_outputInfos : m_decode_outputInfos;
  for (const auto& info : inputs) {
    if (base_tensor_name(info.name) == baseName) return info.shape;
  }
  for (const auto& info : outputs) {
    if (base_tensor_name(info.name) == baseName) return info.shape;
  }
  return {};
}

/** @brief One compiled input or output slot. */
VartLlmContext::IoTensor& VartLlmContext::FindIoTensor(const std::string& baseName, bool isPrefill, size_t batch, bool input) {
  if (!m_runner) {
    throw std::runtime_error("Decoder runner is not loaded");
  }
  auto& batches = input ? (isPrefill ? m_prefill_inputTensors : m_decode_inputTensors)
                        : (isPrefill ? m_prefill_outputTensors : m_decode_outputTensors);
  const char* side = input ? "input" : "output";
  if (batch >= batches.size()) {
    throw std::runtime_error(std::string("decoder ") + side + " batch " + std::to_string(batch) +
                             " is outside the compiled batch of " + std::to_string(batches.size()));
  }
  for (auto& tensor : batches[batch]) {
    if (base_tensor_name(tensor.info.name) == baseName) return tensor;
  }
  throw std::runtime_error(std::string("decoder ") + side + " not found: " + baseName);
}

/** @brief Const FindIoTensor(). */
const VartLlmContext::IoTensor& VartLlmContext::FindIoTensor(const std::string& baseName, bool isPrefill, size_t batch,
                                                    bool input) const {
  return const_cast<VartLlmContext*>(this)->FindIoTensor(baseName, isPrefill, batch, input);
}

/** @brief Compiled input tensor @p baseName of the prefill or decode graph. Throws when it is absent. */
vart::NpuTensor& VartLlmContext::InputTensor(const std::string& baseName, bool isPrefill, size_t batch) {
  return FindIoTensor(baseName, isPrefill, batch, /*input=*/true).tensor;
}

/** @brief Const InputTensor(). */
const vart::NpuTensor& VartLlmContext::InputTensor(const std::string& baseName, bool isPrefill, size_t batch) const {
  return FindIoTensor(baseName, isPrefill, batch, /*input=*/true).tensor;
}

/** @brief Compiled output tensor @p baseName of the prefill or decode graph. Throws when it is absent. */
vart::NpuTensor& VartLlmContext::OutputTensor(const std::string& baseName, bool isPrefill, size_t batch) {
  return FindIoTensor(baseName, isPrefill, batch, /*input=*/false).tensor;
}

/** @brief Const OutputTensor(). */
const vart::NpuTensor& VartLlmContext::OutputTensor(const std::string& baseName, bool isPrefill, size_t batch) const {
  return FindIoTensor(baseName, isPrefill, batch, /*input=*/false).tensor;
}

/**
 * @brief Run one embedding execute on the prefill or decode graph.
 *
 * Counterpart of RunStep for a caller that already has embeddings. Each compiled input
 * is filled in this order: the step.extraInputs entry whose key is that input's unprefixed
 * compiled name, then tokenCount rows of step.embeds copied from row 0 into inputs_embeds,
 * then the attention mask. A step tensor that already is that slot is left as written.
 * Any other input, including input_ids, is zeroed. The logits
 * of the last real token row are written to logitsOut, and the
 * execute time is added to the prefill or decode total. CONTEXT_FULL is recorded and
 * returned as failure without an error log, matching RunStep. ExecuteFilledStep()
 * packs the slots, times execute(), and reads the logits.
 */
bool VartLlmContext::RunEmbedStep(const LlmInput& step, const std::vector<int64_t>& attentionMask,
                                 std::vector<float>& logitsOut, bool isPrefill) {
  if (step.tokenCount <= 0 || step.embeds.get_virtual_address() == nullptr) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "embedding step has no rows");
    return false;
  }
  const std::vector<uint32_t> embedShape = TensorShape(m_runnerConfig.inputsEmbedsName, isPrefill);
  if (embedShape.empty() || embedShape.back() == 0) {
    APP_LOG(AppLogLevel::ERROR, m_logLevel, "decoder has no embedding input '%s'",
            m_runnerConfig.inputsEmbedsName.c_str());
    return false;
  }
  if (embedShape.back() > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    throw std::runtime_error("embedding width does not fit in int");
  }
  const int width = static_cast<int>(embedShape.back());

  /* A step tensor that is already this slot was written by the caller. Clearing it would erase that write. */
  auto alreadyBound = [](const vart::NpuTensor& src, const IoTensor& dst) {
    if (src.get_virtual_address() != dst.data) return false;
    if (src.get_info().size_in_bytes != dst.info.size_in_bytes) {
      throw std::runtime_error("decoder input '" + dst.info.name + "' does not match the compiled buffer");
    }
    return true;
  };

  std::string embedsHow = "missing";
  std::string extraHow;
  int zeroed = 0;
  return ExecuteFilledStep(
      isPrefill, static_cast<size_t>(step.tokenCount), logitsOut,
      [&](std::vector<std::vector<IoTensor>>& inputTensors) {
        bool firstBatch = true;
        for (auto& batch : inputTensors) {
          for (auto& t : batch) {
            const std::string base = base_tensor_name(t.info.name);
            auto extra = step.extraInputs.find(base);
            if (extra != step.extraInputs.end()) {
              if (extra->second.get_virtual_address() == nullptr) {
                throw std::runtime_error("decoder input '" + base + "' has no host address");
              }
              const bool bound = alreadyBound(extra->second, t);
              if (firstBatch) {
                if (!extraHow.empty()) extraHow += ' ';
                extraHow += base + (bound ? "=in-place" : "=copied");
              }
              if (!bound) {
                std::memset(t.data, 0, t.info.size_in_bytes);
                const size_t n = std::min(t.info.size, extra->second.get_info().size);
                CopyElements(extra->second, 0, t.tensor, 0, n);
              }
            } else if (base == m_runnerConfig.inputsEmbedsName) {
              const bool bound = alreadyBound(step.embeds, t);
              if (firstBatch) embedsHow = bound ? "in-place" : "copied";
              if (!bound) {
                std::memset(t.data, 0, t.info.size_in_bytes);
                const size_t dstRows = t.info.size / static_cast<size_t>(width);
                if (dstRows > static_cast<size_t>(std::numeric_limits<int>::max())) {
                  throw std::runtime_error("embedding row count does not fit in int");
                }
                const int count = std::min(step.tokenCount, static_cast<int>(dstRows));
                for (int r = 0; r < count; ++r) {
                  CopyFloatRow(step.embeds, r, t.tensor, r, width);
                }
              }
            } else if (base == m_runnerConfig.attentionMaskName) {
              WriteInts(t.tensor, attentionMask.data(), attentionMask.size());
            } else {
              if (firstBatch) ++zeroed;
              std::memset(t.data, 0, t.info.size_in_bytes);
            }
          }
          firstBatch = false;
        }
      },
      [&](double executeMs) {
        APP_LOG(AppLogLevel::DEBUG, m_logLevel,
                "Decoder %s: tokens=%d embeds=%s extraInputs=%s mask=%zu zeroed=%d %.2f ms",
                isPrefill ? "prefill" : "decode", step.tokenCount, embedsHow.c_str(),
                extraHow.empty() ? "none" : extraHow.c_str(), attentionMask.size(), zeroed, executeMs);
      });
}


/**
 * @brief Prefill every embedding row in one execute.
 *
 * The prompt must fit the compiled inputs_embeds rows and the model's
 * max_sequence_length. A longer prompt is rejected here instead of being split.
 * RunEmbedStep copies only min(tokenCount, compiled rows), so the row check has
 * to happen before execute.
 */
void VartLlmContext::PrefillWithEmbeddings(const LlmInput& prefill, std::vector<float>& logitsOut) {
  const int compiledRows = EmbedRows(TensorShape(m_runnerConfig.inputsEmbedsName, /*isPrefill=*/true));
  if (compiledRows <= 0) {
    throw std::runtime_error("decoder prefill graph has no '" + m_runnerConfig.inputsEmbedsName + "' input");
  }
  if (m_maxSeqLen <= 0) {
    throw std::runtime_error("decoder has no max sequence length");
  }
  if (prefill.tokenCount > compiledRows) {
    throw std::runtime_error("prompt has " + std::to_string(prefill.tokenCount) +
                             " tokens; the compiled inputs_embeds buffer has " +
                             std::to_string(compiledRows) + " rows");
  }
  if (prefill.tokenCount > m_maxSeqLen) {
    throw std::runtime_error("prompt has " + std::to_string(prefill.tokenCount) +
                             " tokens; the model sequence length is " + std::to_string(m_maxSeqLen));
  }
  if (!RunEmbedStep(prefill, BuildLeadingMask(prefill.tokenCount), logitsOut, /*isPrefill=*/true)) {
    if (m_lastStatus == vart::StatusCode::CONTEXT_FULL) {
      throw std::runtime_error("prompt does not fit the context window");
    }
    throw std::runtime_error("decoder prefill execute failed");
  }
}

/**
 * @brief Prefill caller-supplied embeddings, then decode with the loop Generate() uses.
 *
 * Clears the runner KV cache first, so this call does not continue a previous text or image
 * turn. Does not format or tokenize. After the one prefill execute, @p prepareDecodePhase fills
 * each following one-row decode-phase step from the token just sampled. With multi-turn on, decode
 * writes an empty attention mask and leaves the KV cache to the runner. With multi-turn off, each
 * decode step writes a leading-ones mask covering the prompt and the tokens fed so far. Sampling settings and
 * the reply budget come from OptionsFromSampler(), as for Run(): the multi-turn maxNewTokens,
 * clamped to the compiled window left after prefill unless KV-cache shift is on.
 */
GenerationResult VartLlmContext::GenerateFromEmbeds(const LlmInput& prefill,
                                                    PrepareDecodePhaseFn prepareDecodePhase,
                                                    TokenCallback on_token, CancelCallback cancel) {
  if (!m_tokenizer) throw std::runtime_error("No tokenizer set");
  if (!m_runner) throw std::runtime_error("Decoder runner is not loaded");
  if (!prepareDecodePhase) throw std::runtime_error("GenerateFromEmbeds requires a decode-phase function");
  if (prefill.tokenCount <= 0 || prefill.embeds.get_virtual_address() == nullptr) {
    throw std::runtime_error("Prefill embeddings are empty");
  }
  const GenerationOptions options = OptionsFromSampler();
  const std::string invalid = ValidateGenerationOptions(options);
  if (!invalid.empty()) throw std::runtime_error("invalid sampler settings: " + invalid);
  if (!ClearKVCache()) {
    throw std::runtime_error("failed to clear the decoder KV cache");
  }

  m_lastStats = GenerationStats{};
  m_runStatus = LlmRunStatus::Failed;
  m_lastStats.prefillTokens = prefill.tokenCount;

  std::vector<float> logitsOut;
  PrefillWithEmbeddings(prefill, logitsOut);

  if (!m_prefillLogitsPath.empty()) {
    /* Prefill-only: write the prompt rows' logits and return without decoding. */
    const std::string error = WritePrefillLogits(static_cast<size_t>(prefill.tokenCount));
    GenerationResult done;
    if (error.empty()) {
      m_runStatus = LlmRunStatus::Ok;
      done.ok = true;
      done.finish_reason = GenerationFinishReason::None;
    } else {
      done = FailedResult(error);
    }
    return Finished(std::move(done), m_lastStats, m_logLevel);
  }

  const int remaining = EstimateEmbedRemainingCapacity(prefill.tokenCount);
  const int maxNewTokens = ReplyBudget(options.max_tokens, remaining, KvcacheShiftEnabled());
  APP_LOG(AppLogLevel::DEBUG, m_logLevel,
          "Embedding prefill of %d rows done in %.2f ms: remaining capacity=%d max_new_tokens=%d",
          prefill.tokenCount, m_lastStats.prefillTimeMs, remaining, maxNewTokens);

  /* Multi-turn leaves the mask empty because the runner owns the cache. With multi-turn off,
   * the compiled mask is a real input. An empty vector leaves the whole compiled
   * attention_mask (m_maskLen elements) zero, so decode attends to nothing.
   * Count the prompt plus this token. */
  int placed = prefill.tokenCount;
  const DecodeStepFn step = [&](int32_t token, std::vector<float>& logits) {
    LlmInput decodeStep;
    prepareDecodePhase(token, decodeStep);
    const std::vector<int64_t> mask = m_multiTurn.enabled ? std::vector<int64_t>{} : BuildLeadingMask(placed + 1);
    const bool ok = RunEmbedStep(decodeStep, mask, logits, /*isPrefill=*/false);
    if (ok && !m_multiTurn.enabled) ++placed;
    return ok;
  };
  return DecodeLoop(logitsOut, options, maxNewTokens, step, on_token, cancel);
}

namespace {

/**
 * @brief Write a [sections, rows] position table into a [sections, plane] decoder tensor.
 * pos holds sections planes of rows values each. Each plane of the tensor is count / sections
 * long, and positions past rows stay zero. Qwen M-RoPE uses 3 planes: time, height, width.
 */
void WritePositionPlanes(vart::NpuTensor& dst, const std::vector<int64_t>& pos, int sections, size_t rows) {
  const size_t count = dst.get_info().size;
  const size_t planes = static_cast<size_t>(sections);
  if (planes == 0 || count % planes != 0) {
    throw std::runtime_error("position tensor size is not divisible by position-sections");
  }
  const size_t plane = count / planes;
  if (rows > plane) {
    throw std::runtime_error("position tensor is shorter than the prompt");
  }
  std::vector<int64_t> packed(count, 0);
  for (size_t s = 0; s < planes; ++s) {
    for (size_t i = 0; i < rows; ++i) packed[s * plane + i] = pos[s * rows + i];
  }
  WriteInts(dst, packed.data(), packed.size());
}

}  // namespace

/**
 * @brief Generate a reply from host-computed prompt embeddings.
 *
 * Writes the prompt rows, zero-padded, into the prefill inputs_embeds, and the
 * position ids when the decoder has a position input (M-RoPE models). Each decode
 * step reads the sampled token's row from the embed table. Without an embed table
 * only the first token is produced; the configured reply budget comes back afterwards.
 */
GenerationResult VartLlmContext::GenerateEmbedsFromManifest(const LlmEmbedsManifest& request,
                                                           TokenCallback on_token, CancelCallback cancel) {
  if (!m_runner) throw std::runtime_error("Decoder runner is not loaded");
  if (!UsesEmbeds()) {
    throw std::runtime_error("decoder has no inputs_embeds input; embeddings cannot be used");
  }
  const std::string& embedsName = m_runnerConfig.inputsEmbedsName;
  const std::vector<uint32_t> prefillShape = TensorShape(embedsName, /*isPrefill=*/true);
  if (prefillShape.empty() || prefillShape.back() == 0) {
    throw std::runtime_error("decoder prefill graph has no '" + embedsName + "' input");
  }
  const size_t hidden = prefillShape.back();
  const int rows = request.rows;
  if (rows <= 0) {
    throw std::runtime_error("embeds rows must be positive");
  }
  const size_t n = static_cast<size_t>(rows);
  if (request.embeds.size() != n * hidden) {
    throw std::runtime_error("embeds hold " + std::to_string(request.embeds.size()) + " values; " +
                             std::to_string(rows) + " rows of hidden " + std::to_string(hidden) + " need " +
                             std::to_string(n * hidden));
  }
  const int compiledRows = EmbedRows(prefillShape);
  if (rows > compiledRows) {
    throw std::runtime_error("prompt has " + std::to_string(rows) + " tokens; the decoder prefill takes at most " +
                             std::to_string(compiledRows));
  }
  if (request.positionSections <= 0) {
    throw std::runtime_error("position-sections must be positive");
  }
  const size_t planes = static_cast<size_t>(request.positionSections);

  /* Prefill inputs_embeds: rows from 0, zeros after them. */
  vart::NpuTensor& prefillEmbeds = InputTensor(embedsName, /*isPrefill=*/true);
  const size_t prefillValues = prefillEmbeds.get_info().size;
  if (prefillValues < request.embeds.size()) {
    throw std::runtime_error("prompt has " + std::to_string(rows) + " rows; the prefill embeds buffer holds " +
                             std::to_string(prefillValues / hidden));
  }
  std::vector<float> prefillBuffer(prefillValues, 0.0f);
  std::copy(request.embeds.begin(), request.embeds.end(), prefillBuffer.begin());
  WriteFloats(prefillEmbeds, prefillBuffer.data(), prefillBuffer.size());

  LlmInput prefill;
  prefill.embeds = prefillEmbeds;
  prefill.tokenCount = rows;

  /* Position ids are a decoder input only for M-RoPE models such as Qwen. */
  const std::string& positionName = m_runnerConfig.positionIdsName;
  const bool hasPositions = !positionName.empty();
  if (!hasPositions && !request.positionIds.empty()) {
    APP_LOG(AppLogLevel::WARNING, m_logLevel,
            "this decoder has no position-ids input; the manifest positions are ignored");
  }
  if (hasPositions) {
    for (const bool isPrefill : {true, false}) {
      const std::vector<uint32_t> shape = TensorShape(positionName, isPrefill);
      const size_t modelPlanes = shape.size() >= 2 ? shape.front() : 1;
      if (modelPlanes != planes) {
        throw std::runtime_error("position-sections is " + std::to_string(planes) + ", but the decoder " +
                                 (isPrefill ? "prefill" : "decode") + " '" + positionName + "' input has " +
                                 std::to_string(modelPlanes) + " planes");
      }
    }
    std::vector<int64_t> pos = request.positionIds;
    if (pos.empty()) {
      pos.resize(planes * n);
      for (size_t s = 0; s < planes; ++s) {
        for (size_t i = 0; i < n; ++i) pos[s * n + i] = static_cast<int64_t>(i);
      }
    } else if (pos.size() != planes * n) {
      throw std::runtime_error("position-ids hold " + std::to_string(pos.size()) + " values; " +
                               std::to_string(request.positionSections) + " planes of " + std::to_string(rows) +
                               " rows need " + std::to_string(planes * n));
    }
    vart::NpuTensor& prefillPos = InputTensor(positionName, /*isPrefill=*/true);
    WritePositionPlanes(prefillPos, pos, request.positionSections, n);
    prefill.extraInputs.emplace(positionName, prefillPos);
  }

  /* Without an embed table only the first token is produced: the reply budget is one token.
   * The configured budget comes back when this call ends. */
  const bool hasTable = !request.embedTablePath.empty();
  struct BudgetGuard {
    VartLlmContext& ctx;
    LlmMultiTurnConfig saved;
    ~BudgetGuard() { ctx.m_multiTurn = saved; }
  } budgetGuard{*this, m_multiTurn};
  if (!hasTable) {
    m_multiTurn.maxNewTokens = 1;
    APP_LOG(AppLogLevel::INFO, m_logLevel, "no embed-table: prefill only, one token");
  }
  std::ifstream table;
  if (hasTable) {
    table.open(request.embedTablePath, std::ios::binary);
    if (!table) {
      throw std::runtime_error("cannot open embed-table " + request.embedTablePath);
    }
    /* Whole fp32 rows only: a header or a truncated file would shift every row read. */
    const size_t rowBytes = hidden * sizeof(float);
    const size_t tableBytes = static_cast<size_t>(std::filesystem::file_size(request.embedTablePath));
    if (tableBytes % rowBytes != 0 || tableBytes / rowBytes < static_cast<size_t>(m_vocabSize)) {
      throw std::runtime_error("embed-table " + request.embedTablePath + " has " + std::to_string(tableBytes) +
                               " bytes; it must hold whole fp32 rows of hidden " + std::to_string(hidden) +
                               ", at least vocab " + std::to_string(m_vocabSize) + " rows");
    }
  }

  /* Decode buffer is zero-padded like the prefill buffer. Rows after row 0 stay zero. */
  vart::NpuTensor& decodeEmbeds = InputTensor(embedsName, /*isPrefill=*/false);
  std::vector<float> decodeBuffer(decodeEmbeds.get_info().size, 0.0f);
  if (decodeBuffer.size() < hidden) {
    throw std::runtime_error("decode inputs_embeds buffer is shorter than the hidden width");
  }
  std::vector<float> row(hidden);
  /* Without next-position, decode continues after the largest prompt position. That is rows for
   * ordinary positions, and less than rows when the prompt has M-RoPE image positions. */
  int64_t nextPosition = static_cast<int64_t>(rows);
  if (request.nextPosition >= 0) {
    nextPosition = request.nextPosition;
  } else if (!request.positionIds.empty()) {
    nextPosition = *std::max_element(request.positionIds.begin(), request.positionIds.end()) + 1;
  }
  PrepareDecodePhaseFn prepare = [&](int32_t token, LlmInput& out) {
    if (!table.is_open()) {
      throw std::runtime_error("decode needs an embed-table");
    }
    if (token < 0) {
      throw std::runtime_error("sampled token id " + std::to_string(token) + " is negative");
    }
    table.seekg(static_cast<std::streamoff>(token) * static_cast<std::streamoff>(hidden * sizeof(float)));
    table.read(reinterpret_cast<char*>(row.data()), static_cast<std::streamsize>(hidden * sizeof(float)));
    if (!table) {
      throw std::runtime_error("embed-table has no row " + std::to_string(token));
    }
    std::fill(decodeBuffer.begin(), decodeBuffer.end(), 0.0f);
    std::copy(row.begin(), row.end(), decodeBuffer.begin());
    WriteFloats(decodeEmbeds, decodeBuffer.data(), decodeBuffer.size());
    out.embeds = decodeEmbeds;
    out.tokenCount = 1;
    out.extraInputs.clear();
    if (hasPositions) {
      std::vector<int64_t> pos(planes, nextPosition);
      vart::NpuTensor& decodePos = InputTensor(positionName, /*isPrefill=*/false);
      WritePositionPlanes(decodePos, pos, request.positionSections, 1);
      out.extraInputs.emplace(positionName, decodePos);
    }
    ++nextPosition;
  };

  return GenerateFromEmbeds(prefill, std::move(prepare), std::move(on_token), std::move(cancel));
}
