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

/**
 * @file main.cpp
 * @brief Basic LLM demo: vart-ml runner + common sampler/tokenizer libs.
 *
 * This is the vart_llm example. It drives generation through the vart-ml
 * public API (vart::LlmRunnerFactory::create_runner + vart::LlmRunner::execute)
 * and uses a configurable sampler/tokenizer.
 * Tokenization and sampling come from the llm_tokenizer and llm_sampler libraries.
 *
 * Usage:
 *   vart_llm [--app-config <path>] [--log-level <n>] [--prompt <text>] [--stream]
 *   vart_llm --help
 *
 * --embeds runs one turn from host-computed prompt embeddings and exits. Without
 * it, the interactive session of an inputs-embeds decoder reads one embeds
 * manifest path per line and runs each manifest as a new conversation.
 *
 * --prompt (-p) runs that text once and exits. Without it, the prompt is
 * entered interactively: the app loops reading a prompt from stdin until an
 * empty line or EOF (Ctrl-D). /clear drops the conversation. /clear followed
 * by text drops it and runs that text as a first turn.
 *
 * The log level is set from the CLI --log-level option only (see below).
 *
 * For the JSON configuration schema, see json_configs/README.md.
 */

#include <algorithm>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <boost/program_options.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include "llm_sampler.hpp"
#include "llm_tokenizer.hpp"
#include "common/app_logger.hpp"
#include "vart_llm_context.hpp"

namespace po = boost::program_options;
namespace pt = boost::property_tree;

using llm_sampler::ISampler;
using llm_sampler::SamplerParams;

namespace {
/* Parsed command-line options for the application. */
struct Options {
  std::string config_path;  // Path to the JSON config file
  int         log_level{};  // Application log level [0, 6]
  std::string prompt;       // One-shot prompt; empty starts the interactive session
  std::string prefill_only;
  std::string embeds;
  bool        stream{};     // Print each decoded piece as it is generated
};

/* Register the command-line options. --help, --app-config, --log-level, --prompt and --stream go on
 * @p desc, which --help prints. */
void add_options(po::options_description& desc, po::options_description& extra, Options& opt) {
  desc.add_options()("help,h", "Print help message")(
      "app-config,c", po::value<std::string>(&opt.config_path)->default_value("/etc/vai/vart_llm/json_configs/vart_llm.json"),
      "JSON config file (see /etc/vai/vart_llm/json_configs/vart_llm.json)")(
      "log-level,l", po::value<int>(&opt.log_level)->default_value(static_cast<int>(AppLogLevel::WARNING)),
      "Application log level: 0 NONE, 1 ERROR, 2 WARNING, 3 RESULT, 4 FIXME, 5 INFO, 6 DEBUG")(
      "prompt,p", po::value<std::string>(&opt.prompt),
      "Run this prompt once and exit. Omit to start the interactive session")(
      "stream", po::bool_switch(&opt.stream), "Print each decoded piece as it is generated");
  /* --embeds: run one turn from a manifest of prompt embeddings, then exit. */
  extra.add_options()(
      "prefill-only", po::value<std::string>(&opt.prefill_only),
      "Write raw prefill logits (one line per prompt token) to this file and skip decoding. "
      "A text prompt's first line '# tokens <ids>' holds its ids. Each prompt overwrites the file "
      "and starts a new conversation")(
      "embeds,e", po::value<std::string>(&opt.embeds),
      "Run one turn from prompt embeddings described by this manifest JSON and exit. "
      "Needs a model with an inputs-embeds tensor. Cannot be combined with --prompt. "
      "Omit to start the interactive session, which reads one manifest path per line");
}

/* Outcome of command-line parsing: proceed, print help, or error out. */
enum class ParseOutcome { Ok, Help, Error };

/* Parse the command line into Options and validate the log level.
 * Returns Help when --help was requested, Error on a parse/validation
 * failure (the caller is responsible for printing usage), and Ok otherwise. */
ParseOutcome parse_options(int argc, char* argv[], Options& opt,
                           po::options_description& desc) {
  try {
    po::variables_map vm;
    po::store(po::command_line_parser(argc, argv).options(desc).run(), vm);
    if (vm.count("help")) return ParseOutcome::Help;
    po::notify(vm);
    if (opt.log_level < 0 || opt.log_level > 6) {
      std::cerr << "Error: --log-level must be in [0, 6] (got " << opt.log_level << ")" << std::endl;
      return ParseOutcome::Error;
    }
    const bool hasPrompt = opt.prompt.find_first_not_of(" \t\n\v\f\r") != std::string::npos;
    if (!opt.embeds.empty() && hasPrompt) {
      std::cerr << "Error: --embeds and --prompt (-p) cannot be used together" << std::endl;
      return ParseOutcome::Error;
    }
    return ParseOutcome::Ok;
  } catch (const po::error& ex) {
    std::cerr << "Error: " << ex.what() << std::endl;
    return ParseOutcome::Error;
  }
}

/* Map a prompt-format string to PromptFormat; defaults to ChatML. */
PromptFormat parsePromptFormat(const std::string& s) {
  if (s == "qa")       return PromptFormat::QA;
  if (s == "deepseek") return PromptFormat::DeepSeek;
  if (s == "llama3")   return PromptFormat::Llama3;
  if (s == "olmo")     return PromptFormat::Olmo;
  if (s == "raw")      return PromptFormat::Raw;
  return PromptFormat::ChatML;
}

/* Split a "strategy=value" sampler string into its parts. When no '=' is
 * present the whole string is the strategy and value is left empty.
 * Returns false when the strategy part is empty. */
bool parseSamplerOptions(const std::string& samplerStr, std::string& strategy,
                         std::string& value) {
  if (samplerStr.empty()) return false;
  auto eq = samplerStr.find('=');
  if (eq == std::string::npos) {
    strategy = samplerStr;
    value.clear();
  } else {
    strategy = samplerStr.substr(0, eq);
    value    = samplerStr.substr(eq + 1);
  }
  return !strategy.empty();
}

/* Build the token sampler from the 'sampler-config' sub-tree.
 *
 * "sampler" selects one of "greedy", "top-k=<K>" or "top-p=<P>". The shaping
 * params read into @p params from the "temperature", "rep-penalty" and
 * "no-repeat-ngram" keys apply to the selected sampler on every call.
 *
 * Returns nullptr (after logging) on an unknown strategy or an unparseable value.
 */
std::unique_ptr<ISampler> createSampler(const pt::ptree& cfg, SamplerParams& params,
                                        AppLogLevel log_level) {
  /* Shaping params forwarded on every Sample() call (read from dedicated keys). */
  params.temperature       = cfg.get<float>("temperature", 1.0f);    // 1.0 = no scaling
  params.repetitionPenalty = cfg.get<float>("rep-penalty", 1.0f);    // 1.0 = disabled
  params.noRepeatNgram     = cfg.get<int>("no-repeat-ngram", 0);     // 0/1 = disabled
  /* Truncation params (construction-time); only the selected sampler uses one. */
  params.topK              = 0;     // 0 = disabled (full distribution)
  params.topP              = 0.0f;  // 0.0 = disabled (full distribution)

  const std::string samplerStr = cfg.get<std::string>("sampler", "greedy");
  std::string strategy, value;
  if (!parseSamplerOptions(samplerStr, strategy, value)) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to parse sampler configuration: %s",
            samplerStr.c_str());
    return nullptr;
  }

  try {
    std::unique_ptr<ISampler> sampler;

    if (strategy == "greedy") {
      sampler = llm_sampler::CreateSampler("greedy", params);

    } else if (strategy == "top-k") {
      int k = std::stoi(value);
      if (k <= 0 || k > 100000) {
        APP_LOG(AppLogLevel::WARNING, log_level,
                "Invalid top-k: %d (0 < k <= 100000); disabling truncation", k);
        k = 0;
      }
      params.topK = k;
      sampler     = llm_sampler::CreateSampler("top-k", params);

    } else if (strategy == "top-p") {
      float p = std::stof(value);
      if (p <= 0.0f || p > 1.0f) {
        APP_LOG(AppLogLevel::WARNING, log_level,
                "Invalid top-p: %.2f (0 < p <= 1.0); disabling truncation", p);
        p = 0.0f;
      }
      params.topP = p;
      sampler     = llm_sampler::CreateSampler("top-p", params);

    } else {
      APP_LOG(AppLogLevel::ERROR, log_level,
              "Unknown sampler strategy: '%s' (valid: greedy, top-k, top-p)", strategy.c_str());
      return nullptr;
    }

    if (const auto seed = cfg.get_optional<uint32_t>("seed")) {
      if (sampler) sampler->SetSeed(static_cast<uint32_t>(*seed));
    }
    return sampler;

  } catch (const std::exception& e) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to parse sampler value '%s' for '%s': %s",
            value.c_str(), strategy.c_str(), e.what());
    return nullptr;
  }
}

/* Create the embedded tokenizer with the JSON tokenizer-config directory.
Returns nullptr if the tokenizer cannot be created. */
std::unique_ptr<llm_tokenizer::Tokenizer> createTokenizer(const std::string& tokenizer_path,
                                                          AppLogLevel log_level) {
  APP_LOG(AppLogLevel::INFO, log_level, "Creating embedded tokenizer from: %s",
          tokenizer_path.c_str());
  try {
    return llm_tokenizer::Tokenizer::FromDirectory(tokenizer_path);
  } catch (const std::exception& e) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to create embedded tokenizer: %s", e.what());
    return nullptr;
  }
}

/* Build the VartLlmContext from the JSON config: reads the inference/tokenizer/
 * sampler sub-trees, creates the tokenizer, the vart-ml LLM runner, and the
 * sampler, and wires them into ctx. Returns false (after logging) on any
 * missing-config or creation failure. */
bool createContext(VartLlmContext& ctx, const std::string& config_path, AppLogLevel log_level) {
  pt::ptree tree;
  try {
    pt::read_json(config_path, tree);
  } catch (const std::exception& e) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Could not read config '%s': %s", config_path.c_str(),
            e.what());
    return false;
  }

  /* inference-config sub-tree: model-file is required. */
  const std::string modelFile = tree.get<std::string>("inference-config.model-file", "");
  if (modelFile.empty()) {
    APP_LOG(AppLogLevel::ERROR, log_level,
            "Config '%s' must set 'model-file'", config_path.c_str());
    return false;
  }

  ctx.SetLogLevel(log_level);
  LlmRunnerConfig runnerCfg;
  runnerCfg.aiAnalyzerProfiling =
      tree.get<bool>("inference-config.runner-options.ai-analyzer-profiling", false);
  /* Exactly one of input-ids and inputs-embeds is used. A configured inputs-embeds
   * selects the embeddings decoder, and input-ids then has no default. */
  runnerCfg.inputsEmbedsName =
      tree.get<std::string>("inference-config.in-tensor-names.inputs-embeds", "");
  runnerCfg.inputIdsName = tree.get<std::string>("inference-config.in-tensor-names.input-ids",
                                                 runnerCfg.inputsEmbedsName.empty() ? "input_ids" : "");
  runnerCfg.positionIdsName =
      tree.get<std::string>("inference-config.in-tensor-names.position-ids", "");
  if (!runnerCfg.positionIdsName.empty() && runnerCfg.inputsEmbedsName.empty()) {
    APP_LOG(AppLogLevel::ERROR, log_level, "'position-ids' needs 'inputs-embeds' in '%s'", config_path.c_str());
    return false;
  }
  runnerCfg.attentionMaskName =
      tree.get<std::string>("inference-config.in-tensor-names.attention-mask", "attention_mask");
  runnerCfg.logitsName = tree.get<std::string>("inference-config.out-tensor-names.logits", "logits");
  runnerCfg.configJson = tree.get<std::string>("inference-config.runner-options.config-file", "");
  runnerCfg.inputTensorType = VartLlmContext::ToTensorType(
      tree.get<std::string>("inference-config.runner-options.input-tensor-type", "CPU"));
  runnerCfg.outputTensorType = VartLlmContext::ToTensorType(
      tree.get<std::string>("inference-config.runner-options.output-tensor-type", "HW"));
  ctx.SetRunnerConfig(runnerCfg);
  std::map<std::string, std::string> tensorTypeOverrides;
  if (auto overrides =
          tree.get_child_optional("inference-config.runner-options.tensor-type-overrides")) {
    for (const auto& kv : *overrides) {
      tensorTypeOverrides.emplace(kv.first, kv.second.get_value<std::string>());
    }
  }
  ctx.SetTensorTypeOverrides(std::move(tensorTypeOverrides));

  LlmMultiTurnConfig multiTurn;
  /* The object turns shift on. Its absence leaves the flag false. */
  if (const auto shift = tree.get_child_optional("inference-config.runner-options.llm-kvcache-shift")) {
    if (!shift->data().empty()) {
      APP_LOG(AppLogLevel::ERROR, log_level, "llm-kvcache-shift must be an object");
      return false;
    }
    multiTurn.kvcacheShift = true;
    if (const auto nKeep = shift->get_optional<int32_t>("llm-kv-n-keep")) {
      multiTurn.kvNKeep = *nKeep;
    }
    if (const auto nDiscard = shift->get_optional<int32_t>("llm-kv-n-discard")) {
      multiTurn.kvNDiscard = *nDiscard;
    }
  }
  if (const auto maxNew = tree.get_optional<int>("inference-config.max-new-tokens")) {
    if (*maxNew <= 0 && *maxNew != -1) {
      APP_LOG(AppLogLevel::ERROR, log_level, "max-new-tokens must be -1 or greater than 0 (got %d)", *maxNew);
      return false;
    }
    multiTurn.maxNewTokens = *maxNew;
  }
  /* Embeddings decoder: multi-turn stays off. Each run is a single turn, so the runner
   * keeps no conversation and KV-cache shift does not apply. Must be set before CreateLlmRunner(). */
  if (!runnerCfg.inputsEmbedsName.empty()) {
    if (multiTurn.kvcacheShift) {
      APP_LOG(AppLogLevel::WARNING, log_level,
              "llm-kvcache-shift is ignored for an inputs-embeds decoder (multi-turn is off)");
    }
    multiTurn.enabled = false;
    multiTurn.kvcacheShift = false;
  }
  ctx.SetMultiTurnConfig(multiTurn);

  /* tokenizer-config sub-tree: prompt formatting and tokenizer location. */
  ctx.SetPromptFormat(parsePromptFormat(tree.get<std::string>("tokenizer-config.prompt-format", "chatml")));
  ctx.SetSystemPrompt(tree.get<std::string>("tokenizer-config.system-prompt", ""));

  /* Create the embedded tokenizer from the tokenizer directory (defaults to
     the model directory when tokenizer-path is absent). */
  const std::string tokenizerPath =
      tree.get<std::string>("tokenizer-config.tokenizer-path", modelFile);
  std::unique_ptr<llm_tokenizer::Tokenizer> tokenizer = createTokenizer(tokenizerPath, log_level);
  if (!tokenizer) {
    return false;
  }
  if (!ctx.SetTokenizer(std::move(tokenizer))) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to set tokenizer on runner");
    return false;
  }

  /* The compiled VAIML artifacts that vart-ml loads via create_runner live in
     the model directory. */
  std::cout << "Loading LLM model (this may take 1-3 minutes on first run). Please wait...\n"
            << std::flush;
  if (!ctx.CreateLlmRunner(modelFile)) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to initialize runner");
    return false;
  }

  /* sampler-config sub-tree: selects the base sampler (greedy / top-k / top-p)
     and the shaping params (temperature / repetition-penalty / no-repeat-ngram)
     that VartLlmContext forwards on every Sample() call. */
  const pt::ptree  emptyTree;
  const pt::ptree& samplerCfg = tree.get_child("sampler-config", emptyTree);
  SamplerParams    samplerParams;
  std::unique_ptr<ISampler> sampler = createSampler(samplerCfg, samplerParams, log_level);
  if (!sampler) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to create sampler from 'sampler-config'");
    return false;
  }
  ctx.SetSamplerParams(samplerParams);
  if (!ctx.SetSampler(std::move(sampler))) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to set sampler on runner");
    return false;
  }

  return true;
}

/* ASCII whitespace, matching std::isspace in the "C" locale. */
bool isAsciiSpace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

/* Trim ASCII space so "/clear" is recognized with surrounding whitespace.
 * A whitespace-only line stays empty and quits the REPL. */
std::string removeSpace(const std::string& text) {
  auto notSpace = [](char c) { return !isAsciiSpace(c); };
  const auto begin = std::find_if(text.begin(), text.end(), notSpace);
  const auto end = std::find_if(text.rbegin(), text.rend(), notSpace).base();
  if (begin >= end) return {};
  return std::string(begin, end);
}

/* "/clear" alone, or "/clear" plus a prompt. On a match, prompt is the text after
 * the command (empty when the line is only "/clear"). */
bool checkForClearCommand(const std::string& trimmed, std::string& prompt) {
  constexpr std::string_view kClear = "/clear";
  if (trimmed == kClear) {
    prompt.clear();
    return true;
  }
  if (trimmed.size() > kClear.size() && trimmed.compare(0, kClear.size(), kClear) == 0 &&
      isAsciiSpace(trimmed[kClear.size()])) {
    prompt = removeSpace(trimmed.substr(kClear.size()));
    return true;
  }
  return false;
}

/* Print the prefill/decode stats of the last generation. */
void printStats(const GenerationStats& stats) {
  std::cout << "\n";
  std::cout << std::format(
      "Prefill: {} tok in {:.1f} ms ({:.1f} tok/s) | Decode: {} tok in {:.1f} ms ({:.1f} tok/s)\n",
      stats.prefillTokens, stats.prefillTimeMs, stats.GetPrefillTokensPerSecond(),
      stats.decodeTokens, stats.decodeTimeMs, stats.GetDecodeTokensPerSecond());
  std::cout.flush();
}

/* Set by Ctrl+C. sig_atomic_t so the handler and the cancel callback can share it. */
volatile std::sig_atomic_t g_stopRequested = 0;

/* Record Ctrl+C. The cancel callback reads the flag before the next decode step. */
void requestStop(int) { g_stopRequested = 1; }

/* Install requestStop for SIGINT and restore the previous handler on scope exit.
 * A failed install leaves the flag clear, so generation runs to completion. */
class StopOnSigInt {
 public:
  StopOnSigInt() {
    g_stopRequested = 0;
    previous_ = std::signal(SIGINT, requestStop);
  }
  ~StopOnSigInt() {
    if (previous_ != SIG_ERR) std::signal(SIGINT, previous_);
  }
  StopOnSigInt(const StopOnSigInt&) = delete;
  StopOnSigInt& operator=(const StopOnSigInt&) = delete;

 private:
  void (*previous_)(int) = SIG_DFL;
};

/* Cancel check: true once Ctrl+C has been pressed during this reply. */
bool stopRequested() { return g_stopRequested != 0; }

/* Streaming callback: print "[Response] " before the first piece, then each piece as it is decoded.
 * @p streamed is set once a piece is printed. */
TokenCallback streamPrinter(bool& streamed) {
  return [&streamed](const GeneratedToken& token) {
    if (!streamed) std::cout << "[Response] ";
    streamed = true;
    std::cout << token.text << std::flush;
  };
}

/* Generate one prompt, print the reply and the prefill/decode stats.
 * With @p stream, the reply is printed piece by piece as it is decoded.
 * Returns 1 when generation fails, 0 when the reply is printed or the
 * context is full. */
int processPrompt(VartLlmContext& ctx, const std::string& userPrompt, bool stream, AppLogLevel log_level) {
  std::cout << std::format("[User Prompt] {}\n", userPrompt);
  bool streamed = false;
  LlmRunResult result;
  {
    /* Ctrl+C ends this reply only. */
    [[maybe_unused]] const StopOnSigInt stopOnSigInt;
    result = ctx.Run(userPrompt, stream ? streamPrinter(streamed) : TokenCallback{}, stopRequested);
  }
  if (result.status == LlmRunStatus::ContextFull) return 0;
  if (result.status != LlmRunStatus::Ok) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Generation failed for the given prompt");
    return 1;
  }
  if (!stream) {
    std::cout << std::format("[Response] {}\n", result.text);
  } else if (!streamed) {
    std::cout << "[Response] \n";
  }
  printStats(ctx.GetLastStats());
  return 0;
}

namespace fs = std::filesystem;

/* A required manifest key. Throws with the key name when it is absent. */
const pt::ptree& ManifestField(const pt::ptree& node, const char* key) {
  const auto child = node.get_child_optional(pt::ptree::path_type(key, '/'));
  if (!child) {
    throw std::runtime_error(std::string("embeds manifest is missing '") + key + "'");
  }
  return *child;
}

/* Read a raw little-endian file of T. When count is set, the file must hold exactly that many
 * elements. Otherwise any whole number of elements is accepted. */
template <typename T>
std::vector<T> ReadRaw(const fs::path& path, std::optional<size_t> count) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw std::runtime_error("cannot open " + path.string());
  }
  const auto bytes = static_cast<size_t>(fs::file_size(path));
  if (bytes % sizeof(T) != 0 || (count && bytes != *count * sizeof(T))) {
    throw std::runtime_error(path.string() + " has " + std::to_string(bytes) + " bytes" +
                             (count ? ", expected " + std::to_string(*count * sizeof(T)) : std::string()));
  }
  std::vector<T> data(bytes / sizeof(T));
  in.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(bytes));
  if (!in) {
    throw std::runtime_error("failed to read " + path.string());
  }
  return data;
}

/* Read an embeds manifest and the raw files it names. Relative paths resolve against the
 * manifest's directory. */
LlmEmbedsManifest LoadEmbedsManifest(const std::string& manifestPath) {
  pt::ptree m;
  try {
    pt::read_json(manifestPath, m);
  } catch (const std::exception& e) {
    throw std::runtime_error("cannot read embeds manifest " + manifestPath + ": " + e.what());
  }
  const fs::path base = fs::path(manifestPath).parent_path();
  auto resolve = [&](const std::string& file) { return base / file; };

  LlmEmbedsManifest request;
  try {
    request.rows = ManifestField(m, "rows").get_value<int>();
    if (request.rows <= 0) {
      throw std::runtime_error("embeds manifest 'rows' must be positive");
    }
    request.positionSections = m.get<int>(pt::ptree::path_type("position-sections", '/'), 1);
    if (request.positionSections <= 0) {
      throw std::runtime_error("embeds manifest 'position-sections' must be positive");
    }
    request.nextPosition = m.get<int64_t>(pt::ptree::path_type("next-position", '/'), int64_t{-1});

    request.embeds = ReadRaw<float>(resolve(ManifestField(m, "embeds").get_value<std::string>()), std::nullopt);
    if (request.embeds.size() % static_cast<size_t>(request.rows) != 0) {
      throw std::runtime_error("embeds hold " + std::to_string(request.embeds.size()) +
                               " values, which is not " + std::to_string(request.rows) + " equal rows");
    }

    if (const auto positions = m.get_optional<std::string>(pt::ptree::path_type("position-ids", '/'))) {
      const size_t count = static_cast<size_t>(request.positionSections) * static_cast<size_t>(request.rows);
      request.positionIds = ReadRaw<int64_t>(resolve(*positions), count);
    }
    if (const auto table = m.get_optional<std::string>(pt::ptree::path_type("embed-table", '/'))) {
      request.embedTablePath = resolve(*table).string();
    }
  } catch (const pt::ptree_error& e) {
    throw std::runtime_error(std::string("invalid embeds manifest: ") + e.what());
  }
  return request;
}

/* Run one turn from the embeds manifest, print the reply and the stats.
 * With @p stream, the reply is printed piece by piece as it is decoded.
 * Returns 1 when the manifest cannot be read or generation fails. */
int processEmbeds(VartLlmContext& ctx, const std::string& manifestPath, bool prefillOnly, bool stream,
                  AppLogLevel log_level) {
  try {
    const LlmEmbedsManifest request = LoadEmbedsManifest(manifestPath);
    std::cout << std::format("[Embeds] {} rows from {}\n", request.rows, manifestPath);
    bool streamed = false;
    GenerationResult result;
    {
      /* Ctrl+C ends this reply only. */
      [[maybe_unused]] const StopOnSigInt stopOnSigInt;
      result = ctx.GenerateEmbedsFromManifest(request, stream ? streamPrinter(streamed) : TokenCallback{},
                                              stopRequested);
    }
    /* Streamed text ends without a line break. */
    if (streamed) std::cout << "\n";
    if (!result.ok) {
      APP_LOG(AppLogLevel::ERROR, log_level, "Embeds generation failed: %s", result.error.c_str());
      return 1;
    }
    if (result.finish_reason == GenerationFinishReason::ContextLimit && result.stats.decodeTokens == 0) {
      std::cout << "No room left for a reply." << std::endl;
    } else if (result.finish_reason == GenerationFinishReason::Cancelled) {
      std::cout << "Reply stopped." << std::endl;
    }
    if (!prefillOnly && !stream) {
      std::cout << std::format("[Response] {}\n", CleanForCli(result.text));
    } else if (!prefillOnly && !streamed) {
      std::cout << "[Response] \n";
    }
    printStats(ctx.GetLastStats());
    return 0;
  } catch (const std::exception& e) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Embeds generation failed: %s", e.what());
    return 1;
  }
}
}  /* namespace */

/* ===== Main ===== */
/*
 * vart_llm entry point.
 *
 * Flow:
 * - Parse the command line (--app-config, --log-level, --prompt; --help prints usage).
 * - Build the VartLlmContext from the JSON config (tokenizer + runner + sampler).
 * - With --prompt, generate that text once and exit. Otherwise run an
 *   interactive REPL: read a prompt from stdin, generate a response, and
 *   print it, looping until an empty line or EOF (Ctrl-D). /clear starts
 *   a new conversation. /clear followed by text starts one and runs that text.
 *
 * Returns 0 on success, 1 on a configuration or generation failure.
 */
int main(int argc, char* argv[]) {
  Options opt{};
  po::options_description desc(
      "\nvart_llm — interactive LLM text generation on the vart-ml runner, with "
      "HuggingFace tokenization and configurable sampling."
      "\n\nAllowed options");
  po::options_description extra("Options");
  add_options(desc, extra, opt);
  po::options_description all;
  all.add(desc).add(extra);

  const ParseOutcome parsed = parse_options(argc, argv, opt, all);
  if (parsed == ParseOutcome::Help) {
    std::cout << desc << std::endl;
    return 0;
  }
  if (parsed == ParseOutcome::Error) {
    std::cerr << desc << std::endl;
    return 1;
  }

  AppLogLevel log_level = static_cast<AppLogLevel>(opt.log_level);

  APP_LOG(AppLogLevel::INFO, log_level, "Loading config from: %s", opt.config_path.c_str());
  VartLlmContext ctx;
  /* -p / --prompt runs once and exits. An absent or blank prompt starts the REPL. */
  const std::string cliPrompt = removeSpace(opt.prompt);
  /* Set before createContext(), which creates the runner. */
  ctx.SetPrefillOnly(opt.prefill_only);
  if (!createContext(ctx, opt.config_path, log_level)) {
    return 1;
  }

  /* The decoder takes either input_ids (text prompts) or inputs_embeds, not both. */
  if (!opt.embeds.empty()) {
    if (!ctx.UsesEmbeds()) {
      APP_LOG(AppLogLevel::ERROR, log_level,
              "--embeds needs 'inference-config.in-tensor-names.inputs-embeds' in '%s'",
              opt.config_path.c_str());
      return 1;
    }
    return processEmbeds(ctx, opt.embeds, !opt.prefill_only.empty(), opt.stream, log_level);
  }
  /* An inputs-embeds decoder takes no text: its interactive session reads embeds manifest paths. */
  const bool embedsSession = ctx.UsesEmbeds();
  if (embedsSession && !cliPrompt.empty()) {
    APP_LOG(AppLogLevel::ERROR, log_level,
            "'%s' configures an inputs-embeds decoder; text prompts are not available. Use --embeds",
            opt.config_path.c_str());
    return 1;
  }

  if (!cliPrompt.empty()) {
    std::string userPrompt;
    if (checkForClearCommand(cliPrompt, userPrompt)) {
      if (!ctx.ClearKVCache()) return 1;
      std::cout << "Conversation cleared.\n";
      if (userPrompt.empty()) return 0;
    } else {
      userPrompt = cliPrompt;
    }
    return processPrompt(ctx, userPrompt, opt.stream, log_level);
  }

  /* Interactive session: read a prompt (an embeds manifest path for an inputs-embeds
     decoder) from stdin and generate, looping until the user enters an empty line or
     sends EOF (Ctrl-D). */
  if (embedsSession) {
    std::cout << "\nInteractive LLM session. Enter an embeds manifest path (empty line or Ctrl-D to quit). "
                 "Each manifest starts a new conversation. Ctrl+C during generation stops that reply.\n";
  } else {
    std::cout << "\nInteractive LLM session. Enter a prompt (empty line or Ctrl-D to quit). "
                 "/clear starts a new conversation. /clear <prompt> clears, then runs that prompt. "
                 "Ctrl+C during generation stops that reply.\n";
  }
  std::string prompt;
  while (true) {
    std::cout << "\n> " << std::flush;
    if (!std::getline(std::cin, prompt)) {
      std::cout << std::endl;  // EOF (Ctrl-D)
      break;
    }
    const std::string trimmed = removeSpace(prompt);
    if (trimmed.empty()) break;
    std::string userPrompt;
    if (checkForClearCommand(trimmed, userPrompt)) {
      if (!ctx.ClearKVCache()) return 1;
      std::cout << "Conversation cleared.\n";
      if (userPrompt.empty()) continue;
    } else {
      userPrompt = prompt;
    }
    const int status = embedsSession ? processEmbeds(ctx, removeSpace(userPrompt), !opt.prefill_only.empty(),
                                                     opt.stream, log_level)
                                     : processPrompt(ctx, userPrompt, opt.stream, log_level);
    if (status != 0) return 1;
  }

  return 0;
}
