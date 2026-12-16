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
 * @file vart_session.cpp
 * @brief Load a VartLlmContext and run one completion per request.
 *
 * Config parsing follows vart_llm/main.cpp. Generate() receives the new user
 * text. The context formats it and appends it to the runner KV cache.
 * ClearKVCache() starts a new conversation. Completions requests send the
 * prompt as that user text.
 */

#include "vart_session.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <utility>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

#include "llm_sampler.hpp"
#include "llm_tokenizer.hpp"
#include "sampler_factory.hpp"
#include "vart_llm_context.hpp"

namespace pt = boost::property_tree;

namespace {

int64_t steady_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

double seconds_since(int64_t start_ns) {
  if (start_ns <= 0) return -1.0;
  return static_cast<double>(steady_ns() - start_ns) / 1.0e9;
}

double seconds_since(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

}  // namespace

using llm_sampler::ISampler;
using llm_sampler::SamplerParams;

namespace {
PromptFormat parse_prompt_format(const std::string& name) {
  if (name == "qa") return PromptFormat::QA;
  if (name == "deepseek") return PromptFormat::DeepSeek;
  if (name == "llama3") return PromptFormat::Llama3;
  if (name == "olmo") return PromptFormat::Olmo;
  if (name == "raw") return PromptFormat::Raw;
  return PromptFormat::ChatML;
}

bool parse_sampler_options(const std::string& sampler_str, std::string& strategy, std::string& value) {
  if (sampler_str.empty()) return false;
  const auto eq = sampler_str.find('=');
  if (eq == std::string::npos) {
    strategy = sampler_str;
    value.clear();
  } else {
    strategy = sampler_str.substr(0, eq);
    value = sampler_str.substr(eq + 1);
  }
  return !strategy.empty();
}

/**
 * @brief Read 'sampler-config' the same way vart_llm/main.cpp does.
 *
 * "sampler" selects "greedy", "top-k=<K>" or "top-p=<P>"; "temperature",
 * "rep-penalty" and "no-repeat-ngram" apply on every draw.
 */
std::unique_ptr<ISampler> create_sampler(const pt::ptree& cfg, SamplerParams& params, AppLogLevel log_level) {
  params.temperature = cfg.get<float>("temperature", 1.0f);
  params.repetitionPenalty = cfg.get<float>("rep-penalty", 1.0f);
  params.noRepeatNgram = cfg.get<int>("no-repeat-ngram", 0);
  params.topK = 0;
  params.topP = 0.0f;

  const std::string sampler_str = cfg.get<std::string>("sampler", "greedy");
  std::string strategy;
  std::string value;
  if (!parse_sampler_options(sampler_str, strategy, value)) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to parse sampler configuration: %s", sampler_str.c_str());
    return nullptr;
  }

  try {
    std::unique_ptr<ISampler> sampler;
    if (strategy == "greedy") {
      sampler = llm_sampler::CreateSampler("greedy", params);
      /* Draw() takes the argmax only at temperature <= 0. vart_llm does the same. */
      params.temperature = 0.0f;
    } else if (strategy == "top-k") {
      int k = std::stoi(value);
      if (k <= 0 || k > 100000) {
        APP_LOG(AppLogLevel::WARNING, log_level, "Invalid top-k: %d (0 < k <= 100000); disabling truncation", k);
        k = 0;
      }
      params.topK = k;
      sampler = llm_sampler::CreateSampler("top-k", params);
    } else if (strategy == "top-p") {
      float p = std::stof(value);
      if (p <= 0.0f || p > 1.0f) {
        APP_LOG(AppLogLevel::WARNING, log_level, "Invalid top-p: %.2f (0 < p <= 1.0); disabling truncation", p);
        p = 0.0f;
      }
      params.topP = p;
      sampler = llm_sampler::CreateSampler("top-p", params);
    } else {
      APP_LOG(AppLogLevel::ERROR, log_level, "Unknown sampler strategy: '%s' (valid: greedy, top-k, top-p)",
              strategy.c_str());
      return nullptr;
    }
    if (const auto seed = cfg.get_optional<uint32_t>("seed")) {
      if (sampler) sampler->SetSeed(*seed);
    }
    return sampler;
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to parse sampler value '%s' for '%s': %s", value.c_str(),
            strategy.c_str(), ex.what());
    return nullptr;
  }
}

std::string default_model_id(const std::string& prompt_format, const std::string& model_file) {
  if (prompt_format == "olmo") return "AMD-OLMo-1B-SFT-DPO_E2E";
  if (prompt_format == "chatml") return "Qwen3-4B_E2E";
  const auto slash = model_file.find_last_of('/');
  std::string base = (slash == std::string::npos) ? model_file : model_file.substr(slash + 1);
  const auto dot = base.rfind('.');
  if (dot != std::string::npos && dot > 0) base = base.substr(0, dot);
  if (base.empty()) return "vart-llm";
  return base;
}

/* Drop system turns. The system prompt goes to the context separately, on the first turn. */
std::vector<VartChatMessage> dialogue_turns(const std::vector<VartChatMessage>& messages) {
  std::vector<VartChatMessage> turns;
  for (const VartChatMessage& message : messages) {
    if (message.role == "system") continue;
    turns.push_back(message);
  }
  return turns;
}

/* Earlier turns as user/reply exchanges and the new user text. Consecutive messages of one role are
 * joined with a blank line, and user text with no reply after it joins the new user text. */
std::vector<ChatExchange> earlier_exchanges(const std::vector<VartChatMessage>& turns, std::string& prompt) {
  std::vector<ChatExchange> history;
  ChatExchange current;
  bool has_user = false;
  bool has_reply = false;
  for (size_t i = 0; i + 1 < turns.size(); ++i) {
    const VartChatMessage& turn = turns[i];
    if (turn.role == "assistant") {
      if (has_reply) current.assistant += "\n\n";
      current.assistant += turn.content;
      has_reply = true;
      continue;
    }
    if (has_reply) {
      history.push_back(std::move(current));
      current = ChatExchange{};
      has_user = false;
      has_reply = false;
    }
    if (has_user) current.user += "\n\n";
    current.user += turn.content;
    has_user = true;
  }
  prompt = turns.back().content;
  if (has_reply) {
    history.push_back(std::move(current));
  } else if (has_user) {
    prompt = current.user + "\n\n" + prompt;
  }
  return history;
}

/* The request's system messages, joined in order. False when it has none. */
bool client_system_prompt(const std::vector<VartChatMessage>& messages, std::string& system) {
  bool found = false;
  system.clear();
  for (const VartChatMessage& message : messages) {
    if (message.role != "system") continue;
    if (found) system += "\n\n";
    system += message.content;
    found = true;
  }
  return found;
}

/* The client resends a reasoning reply as its answer only, so an assistant turn also matches without <think>. */
bool same_turn(const VartChatMessage& left, const VartChatMessage& right, bool reasoning_model) {
  if (left.role != right.role) return false;
  if (left.content == right.content) return true;
  return left.role == "assistant" && left.content == reply_answer(right.content, reasoning_model);
}

/* Upstream puts the refused prompt length in "context window (N tokens)". */
int prompt_tokens_from_error(const std::string& error) {
  const std::string key = "context window (";
  const size_t at = error.find(key);
  if (at == std::string::npos) return 0;
  int value = 0;
  bool any = false;
  for (size_t i = at + key.size(); i < error.size(); ++i) {
    const auto digit = static_cast<unsigned char>(error[i]);
    if (digit < '0' || digit > '9') break;
    const int next = digit - '0';
    if (value > (std::numeric_limits<int>::max() - next) / 10) return 0;
    any = true;
    value = value * 10 + next;
  }
  return any ? value : 0;
}

/**
 * @brief Fill @p completion from a GenerationResult.
 * @param stopped_by_caller True when the token callback returned false.
 */
void to_completion(const GenerationResult& result, bool stopped_by_caller, VartCompletion& completion) {
  completion.prompt_tokens = result.stats.prefillTokens;
  completion.completion_tokens = result.stats.decodeTokens;
  const bool length = result.finish_reason == GenerationFinishReason::MaxTokens ||
                      result.finish_reason == GenerationFinishReason::ContextLimit;
  completion.finish_reason = length ? "length" : "stop";

  if (!result.ok && result.finish_reason == GenerationFinishReason::ContextLimit) {
    completion.exceed_context = true;
    completion.n_prompt_tokens = result.stats.prefillTokens > 0 ? result.stats.prefillTokens
                                                                : prompt_tokens_from_error(result.error);
    completion.error = "request exceeds the available context size";
    if (!result.error.empty()) completion.error += ": " + result.error;
    return;
  }
  const bool caller_stop = stopped_by_caller && result.finish_reason == GenerationFinishReason::Cancelled;
  if (!result.ok && !caller_stop) {
    completion.error = result.error.empty() ? FinishReasonName(result.finish_reason) : result.error;
    return;
  }
  completion.ok = true;
  completion.text = result.text;
  completion.tokens = result.tokens;
}

/* Overlay the HTTP sampling fields onto the model-config defaults. */
void apply_request(GenerationOptions& options, const VartRequestOptions& request) {
  options.max_tokens = request.max_tokens;
  if (request.temperature >= 0.0f) options.temperature = request.temperature;
  if (request.top_p >= 0.0f) options.top_p = request.top_p;
  if (request.top_k >= 0) options.top_k = request.top_k;
  if (request.has_seed) options.seed = request.seed;
  options.stop = request.stop;
  options.logprobs = request.logprobs;
  options.top_logprobs = request.logprobs ? request.top_logprobs : 0;
}

/* A hit's prefill starts with the previous reply's last token, which saved_total
 * already counted. Subtract that one. EOS does not carry it. A miss passes base 0. */
void account_prompt(bool continuation, int saved_total, bool carried, int prefill,
                    int& prompt_tokens, int& cached_tokens) {
  const int base = continuation && saved_total > 0 ? saved_total : 0;
  const int overlap = continuation && carried && base > 0 ? 1 : 0;
  cached_tokens = base - overlap;
  if (prefill < 0) prefill = 0;
  if (cached_tokens > std::numeric_limits<int>::max() - prefill) {
    prompt_tokens = std::numeric_limits<int>::max();
    return;
  }
  prompt_tokens = cached_tokens + prefill;
}

int token_total(int prompt, int completion) {
  if (prompt < 0) prompt = 0;
  if (completion < 0) completion = 0;
  if (prompt > std::numeric_limits<int>::max() - completion) return std::numeric_limits<int>::max();
  return prompt + completion;
}

/* Seconds after the session clock started. count is the visible pieces. */
struct VisibleTokenTimes {
  double first_s = -1.0;
  double last_s = -1.0;
  int count = 0;
};

TokenCallback to_token_callback(const VartTokenCallback& on_token, bool& stopped_by_caller, int64_t session_ns,
                                 VisibleTokenTimes& times) {
  stopped_by_caller = false;
  times = {};
  if (!on_token) return {};
  return [&on_token, &stopped_by_caller, &times, session_ns](const GeneratedToken& token) {
    const bool keep = on_token(token);
    if (!keep) stopped_by_caller = true;
    if (token.text.empty()) return;
    const double now_s = seconds_since(session_ns);
    if (times.first_s < 0.0) times.first_s = now_s;
    times.last_s = now_s;
    if (times.count < std::numeric_limits<int>::max()) ++times.count;
  };
}

GenerationOptions options_from_model(const VartLlmContext& ctx) {
  const SamplerParams& params = ctx.GetSamplerParams();
  GenerationOptions options;
  options.temperature = params.temperature;
  options.top_k = params.topK;
  options.top_p = (params.topP > 0.0f && params.topP <= 1.0f) ? params.topP : 1.0f;
  options.repetition_penalty = params.repetitionPenalty > 0.0f ? params.repetitionPenalty : 1.0f;
  options.no_repeat_ngram = params.noRepeatNgram;
  return options;
}

const std::string k_think_open = "<think>";
const std::string k_think_close = "</think>";
const char * const k_space = " \t\r\n";

/* Length of the longest end of text that is a start of tag. */
size_t partial_tag(const std::string& text, const std::string& tag) {
  for (size_t n = std::min(text.size(), tag.size() - 1); n > 0; --n) {
    if (text.compare(text.size() - n, n, tag, 0, n) == 0) return n;
  }
  return 0;
}
}  // namespace

void ReasoningSplit::add(const std::string& piece, std::string& reasoning, std::string& content) {
  if (state_ == State::Start) ++start_pieces_;
  if (state_ == State::Reasoning) ++reasoning_tokens_;
  held_ += piece;
  drain(reasoning, content, false);
}

void ReasoningSplit::finish(std::string& reasoning, std::string& content) {
  drain(reasoning, content, true);
}

void ReasoningSplit::drain(std::string& reasoning, std::string& content, bool final) {
  if (state_ == State::Start) {
    const size_t first = held_.find_first_not_of(k_space);
    if (first == std::string::npos) {
      if (final) {
        content += held_;
        held_.clear();
      }
      return;
    }
    if (held_.compare(first, k_think_open.size(), k_think_open) == 0) {
      held_.erase(0, first + k_think_open.size());
      state_ = State::Reasoning;
      opened_ = true;
      reasoning_tokens_ = start_pieces_;
    } else if (!final && held_.size() - first < k_think_open.size() &&
               k_think_open.compare(0, held_.size() - first, held_, first) == 0) {
      return;
    } else if (reasoning_model_) {
      state_ = State::Reasoning;
      opened_ = true;
      reasoning_tokens_ = start_pieces_;
    } else {
      state_ = State::Answer;
    }
  }
  if (state_ == State::Reasoning) {
    const size_t close = held_.find(k_think_close);
    if (close == std::string::npos) {
      const size_t keep = final ? 0 : partial_tag(held_, k_think_close);
      reasoning += held_.substr(0, held_.size() - keep);
      held_.erase(0, held_.size() - keep);
      return;
    }
    reasoning += held_.substr(0, close);
    held_.erase(0, close + k_think_close.size());
    state_ = State::Answer;
    trim_answer_ = true;
  }
  if (trim_answer_) {
    const size_t first = held_.find_first_not_of(k_space);
    if (first == std::string::npos) {
      held_.clear();
      return;
    }
    held_.erase(0, first);
    trim_answer_ = false;
  }
  content += held_;
  held_.clear();
}

std::string reply_answer(const std::string& text, bool reasoning_model) {
  ReasoningSplit split(reasoning_model);
  std::string reasoning;
  std::string content;
  split.add(text, reasoning, content);
  split.finish(reasoning, content);
  return content;
}

VartSession::VartSession()
    : ctx_(std::make_unique<VartLlmContext>()), log_level_(AppLogLevel::INFO), loaded_(false) {}

VartSession::~VartSession() = default;

void VartSession::reset_prompt_account() {
  saved_total_ = 0;
  carried_token_ = false;
}

void VartSession::unload() {
  ctx_ = std::make_unique<VartLlmContext>();
  counter_.reset();
  loaded_ = false;
  model_id_.clear();
  prompt_format_.clear();
  reasoning_model_ = false;
  config_system_prompt_.clear();
  resident_.clear();
  resident_system_.clear();
  reset_prompt_account();
}

int VartSession::context_window() const {
  return 0;
}

bool VartSession::load(const std::string& config_path, AppLogLevel log_level, const std::string& model_name) {
  log_level_ = log_level;
  const auto load_start = std::chrono::steady_clock::now();
  pt::ptree tree;
  try {
    pt::read_json(config_path, tree);
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Could not read config '%s': %s", config_path.c_str(), ex.what());
    return false;
  }

  const std::string model_file = tree.get<std::string>("inference-config.model-file", "");
  if (model_file.empty()) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Config '%s' must set 'model-file'", config_path.c_str());
    return false;
  }

  /* Build the new runner beside the current one. A failed load keeps the resident model. */
  auto next = std::make_unique<VartLlmContext>();
  next->SetLogLevel(log_level);
  LlmRunnerConfig runner;
  runner.aiAnalyzerProfiling = tree.get<bool>("inference-config.runner-options.ai-analyzer-profiling", false);
  runner.inputIdsName = tree.get<std::string>("inference-config.in-tensor-names.input-ids", "input_ids");
  runner.attentionMaskName =
      tree.get<std::string>("inference-config.in-tensor-names.attention-mask", "attention_mask");
  runner.logitsName = tree.get<std::string>("inference-config.out-tensor-names.logits", "logits");
  runner.configJson = tree.get<std::string>("inference-config.runner-options.config-file", "");
  runner.inputTensorType = VartLlmContext::ToTensorType(
      tree.get<std::string>("inference-config.runner-options.input-tensor-type", "CPU"));
  runner.outputTensorType = VartLlmContext::ToTensorType(
      tree.get<std::string>("inference-config.runner-options.output-tensor-type", "CPU"));
  runner.configJson = tree.get<std::string>("inference-config.runner-options.config-file", "");
  next->SetRunnerConfig(runner);

  LlmMultiTurnConfig multi_turn;
  /* The object turns shift on. Its absence leaves the flag false. */
  if (const auto shift = tree.get_child_optional("inference-config.runner-options.llm-kvcache-shift")) {
    if (!shift->data().empty()) {
      APP_LOG(AppLogLevel::ERROR, log_level, "llm-kvcache-shift must be an object");
      return false;
    }
    multi_turn.kvcacheShift = true;
    if (const auto keep = shift->get_optional<int32_t>("llm-kv-n-keep")) {
      multi_turn.kvNKeep = *keep;
    }
    if (const auto discard = shift->get_optional<int32_t>("llm-kv-n-discard")) {
      multi_turn.kvNDiscard = *discard;
    }
  }
  next->SetMultiTurnConfig(multi_turn);

  std::map<std::string, std::string> tensor_type_overrides;
  if (auto overrides = tree.get_child_optional("inference-config.runner-options.tensor-type-overrides")) {
    for (const auto& kv : *overrides) {
      tensor_type_overrides.emplace(kv.first, kv.second.get_value<std::string>());
    }
  }
  next->SetTensorTypeOverrides(std::move(tensor_type_overrides));

  const std::string prompt_format = tree.get<std::string>("tokenizer-config.prompt-format", "chatml");
  next->SetPromptFormat(parse_prompt_format(prompt_format));
  const std::string config_system_prompt = tree.get<std::string>("tokenizer-config.system-prompt", "");
  next->SetSystemPrompt(config_system_prompt);
  const bool reasoning_model = tree.get<bool>("tokenizer-config.reasoning-model", false);

  const std::string tokenizer_path = tree.get<std::string>("tokenizer-config.tokenizer-path", model_file);
  APP_LOG(AppLogLevel::INFO, log_level, "Creating tokenizer from: %s", tokenizer_path.c_str());
  const auto tokenizer_start = std::chrono::steady_clock::now();
  std::unique_ptr<llm_tokenizer::Tokenizer> tokenizer;
  try {
    tokenizer = llm_tokenizer::Tokenizer::FromDirectory(tokenizer_path);
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to create embedded tokenizer: %s", ex.what());
    return false;
  }
  std::unique_ptr<llm_tokenizer::Tokenizer> counter;
  try {
    counter = llm_tokenizer::Tokenizer::FromDirectory(tokenizer_path);
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to create token counter: %s", ex.what());
    return false;
  }
  if (!tokenizer || !counter || !next->SetTokenizer(std::move(tokenizer))) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to set tokenizer on runner");
    return false;
  }
  APP_LOG(AppLogLevel::TIME, log_level, "tokenizer %.3f s: read tokenizer.json and tokenizer_config.json",
          seconds_since(tokenizer_start));

  const std::string model_id = model_name.empty() ? default_model_id(prompt_format, model_file) : model_name;
  APP_LOG(AppLogLevel::INFO, log_level, "Loading LLM model '%s' (this may take 1-3 minutes). Please wait...",
          model_id.c_str());
  const auto model_start = std::chrono::steady_clock::now();
  if (!next->CreateLlmRunner(model_file)) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to initialize runner");
    return false;
  }
  APP_LOG(AppLogLevel::TIME, log_level, "model %.3f s: create the runner and read model.rai",
          seconds_since(model_start));

  const pt::ptree empty_tree;
  const pt::ptree& sampler_cfg = tree.get_child("sampler-config", empty_tree);
  SamplerParams sampler_params;
  const auto sampler_start = std::chrono::steady_clock::now();
  std::unique_ptr<ISampler> sampler = create_sampler(sampler_cfg, sampler_params, log_level);
  if (!sampler) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to create sampler from 'sampler-config'");
    return false;
  }
  next->SetSamplerParams(sampler_params);
  if (!next->SetSampler(std::move(sampler))) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Failed to set sampler on runner");
    return false;
  }
  APP_LOG(AppLogLevel::TIME, log_level, "sampler %.3f s: create the sampler from sampler-config",
          seconds_since(sampler_start));

  ctx_ = std::move(next);
  counter_ = std::move(counter);
  loaded_ = true;
  model_id_ = model_id;
  prompt_format_ = prompt_format;
  reasoning_model_ = reasoning_model;
  config_system_prompt_ = config_system_prompt;
  resident_.clear();
  resident_system_.clear();
  reset_prompt_account();
  APP_LOG(AppLogLevel::INFO, log_level, "model ready id=%s format=%s reasoning-model=%d", model_id_.c_str(),
          prompt_format_.c_str(), reasoning_model_ ? 1 : 0);
  APP_LOG(AppLogLevel::TIME, log_level, "load %.3f s: total, config read plus tokenizer, model, and sampler",
          seconds_since(load_start));
  return true;
}

VartCompletion VartSession::complete(const std::vector<VartChatMessage>& messages) {
  return complete(messages, {}, {}, {});
}

VartCompletion VartSession::complete(
    const std::vector<VartChatMessage>& messages,
    const VartRequestOptions& request,
    const VartTokenCallback& on_token,
    const VartCancelCallback& cancelled) {
  VartCompletion completion;
  const int64_t session_ns = steady_ns();
  const std::vector<VartChatMessage> turns = dialogue_turns(messages);
  if (turns.empty() || turns.back().role != "user") {
    completion.error = "messages must include a user turn";
    return completion;
  }

  if (static_cast<int>(log_level_) >= static_cast<int>(AppLogLevel::INFO)) {
    std::string stops;
    for (const std::string& stop : request.stop) {
      if (!stops.empty()) stops += " | ";
      stops += stop;
    }
    APP_LOG(AppLogLevel::INFO, log_level_,
            "client params max_tokens=%d temperature=%.4f top_p=%.4f top_k=%d has_seed=%d seed=%u "
            "logprobs=%d top_logprobs=%d stops='%s'",
            request.max_tokens, static_cast<double>(request.temperature), static_cast<double>(request.top_p),
            request.top_k, request.has_seed ? 1 : 0, request.seed, request.logprobs ? 1 : 0, request.top_logprobs,
            stops.c_str());
  }

  std::string system;
  const bool client_system = client_system_prompt(messages, system);
  if (!client_system) system = config_system_prompt_;
  APP_LOG(AppLogLevel::DEBUG, log_level_, "system prompt from %s: '%s'", client_system ? "request" : "config",
          system.c_str());

  bool continuation = !resident_.empty() && turns.size() == resident_.size() + 1;
  if (continuation && system != resident_system_) {
    APP_LOG(AppLogLevel::INFO, log_level_, "system prompt changed since the stored conversation");
    continuation = false;
  }
  if (continuation) {
    for (size_t i = 0; i < resident_.size(); ++i) {
      APP_LOG(AppLogLevel::DEBUG, log_level_, "compare turn %zu client role='%s' content='%s'", i,
              turns[i].role.c_str(), turns[i].content.c_str());
      APP_LOG(AppLogLevel::DEBUG, log_level_, "compare turn %zu resident role='%s' content='%s'", i,
              resident_[i].role.c_str(), resident_[i].content.c_str());
      if (!same_turn(turns[i], resident_[i], reasoning_model_)) {
        continuation = false;
        break;
      }
    }
  }

  APP_LOG(AppLogLevel::DEBUG, log_level_, "vart run format=%s messages=%zu", prompt_format_.c_str(),
          messages.size());
  APP_LOG(AppLogLevel::INFO, log_level_, "vart prompt: %s", turns.back().content.c_str());

  try {
    GenerationOptions options = options_from_model(*ctx_);
    apply_request(options, request);
    bool stopped_by_caller = false;
    /* A hit appends the new user text to the KV cache. A miss prefills the whole conversation. */
    if (continuation) {
      APP_LOG(AppLogLevel::INFO, log_level_, "prompt cache hit, sending the new user text");
    } else {
      if (!resident_.empty()) {
        APP_LOG(AppLogLevel::INFO, log_level_, "prompt cache miss, clear kv cache");
      } else {
        APP_LOG(AppLogLevel::INFO, log_level_, "prompt cache empty, full prefill");
      }
      if (turns.size() != 1) {
        APP_LOG(AppLogLevel::INFO, log_level_, "replaying %zu earlier turns", turns.size() - 1);
      }
      if (!ctx_->ClearKVCache()) {
        completion.error = "session reset failed";
        resident_.clear();
        reset_prompt_account();
        return completion;
      }
      resident_.clear();
      reset_prompt_account();
      /* The cleared context adds this on the first turn it formats. */
      ctx_->SetSystemPrompt(system);
      resident_system_ = system;
    }

    const CancelCallback cancel = [&]() {
      return stopped_by_caller || (cancelled && cancelled());
    };
    VisibleTokenTimes times;
    const TokenCallback token_callback = to_token_callback(on_token, stopped_by_caller, session_ns, times);
    GenerationResult result;
    if (continuation || turns.size() == 1) {
      result = ctx_->Generate(turns.back().content, options, token_callback, cancel);
    } else {
      std::string prompt;
      const std::vector<ChatExchange> history = earlier_exchanges(turns, prompt);
      result = ctx_->GenerateConversation(history, prompt, options, token_callback, cancel);
    }
    if (times.first_s >= 0.0) {
      APP_LOG(AppLogLevel::TIME, log_level_,
              "first_token %.3f s: from the session start until the first reply token is ready", times.first_s);
    }
    APP_LOG(AppLogLevel::TIME, log_level_, "prefill %.3f s: NPU execute for the prompt",
            result.stats.prefillTimeMs / 1000.0);
    APP_LOG(AppLogLevel::TIME, log_level_, "decode %.3f s: NPU execute for the reply tokens",
            result.stats.decodeTimeMs / 1000.0);
    /* The runner emits only visible text, so the rate uses those pieces. */
    const double reply_span_s = times.last_s - times.first_s;
    if (times.count > 1 && reply_span_s > 0.0) {
      const double tps = static_cast<double>(times.count - 1) / reply_span_s;
      APP_LOG(AppLogLevel::TIME, log_level_,
              "tps %.2f tok/s: %d visible tokens after the first, over %.3f s from the first visible token to the last",
              tps, times.count - 1, reply_span_s);
    }
    to_completion(result, stopped_by_caller, completion);
    if (completion.exceed_context) completion.n_ctx = ctx_->GetMaxSeqLen();
    if (completion.ok) {
      int cached = 0;
      int prompt = 0;
      account_prompt(continuation, saved_total_, carried_token_, result.stats.prefillTokens, prompt, cached);
      completion.prompt_tokens = prompt;
      completion.cached_tokens = cached;
    }

    const bool keep = result.ok && (result.finish_reason == GenerationFinishReason::Eos ||
                                    result.finish_reason == GenerationFinishReason::StopSequence ||
                                    result.finish_reason == GenerationFinishReason::MaxTokens ||
                                    result.finish_reason == GenerationFinishReason::ContextLimit);
    if (keep) {
      saved_total_ = token_total(completion.prompt_tokens, completion.completion_tokens);
      carried_token_ = result.finish_reason != GenerationFinishReason::Eos && completion.completion_tokens > 0;
      resident_ = turns;
      resident_.push_back(VartChatMessage{"assistant", result.text});
    } else if (!( !result.ok && result.finish_reason == GenerationFinishReason::ContextLimit)) {
      resident_.clear();
      reset_prompt_account();
      ctx_->ClearKVCache();
    }
  } catch (const std::exception& ex) {
    completion.error = ex.what();
    resident_.clear();
    reset_prompt_account();
    ctx_->ClearKVCache();
  }
  APP_LOG(AppLogLevel::INFO, log_level_,
          "vart result prompt_tokens=%d cached_tokens=%d completion_tokens=%d finish_reason=%s%s%s",
          completion.prompt_tokens, completion.cached_tokens, completion.completion_tokens,
          completion.finish_reason.c_str(),
          completion.error.empty() ? "" : " error=", completion.error.c_str());
  APP_LOG(AppLogLevel::INFO, log_level_, "vart response: %s", completion.text.c_str());
  return completion;
}

VartCompletion VartSession::complete_prompt(const std::string& prompt) {
  return complete({VartChatMessage{"user", prompt}}, {}, {}, {});
}

bool VartSession::count_tokens(const std::vector<VartChatMessage>& messages, int& tokens) const {
  if (!loaded_ || !ctx_) return false;
  const std::vector<VartChatMessage> turns = dialogue_turns(messages);
  if (turns.empty()) return false;
  std::string system;
  if (!client_system_prompt(messages, system)) system = config_system_prompt_;
  try {
    std::string prompt;
    const std::vector<ChatExchange> history = earlier_exchanges(turns, prompt);
    const int count = ctx_->CountConversationTokens(system, history, prompt);
    if (count < 0) return false;
    tokens = count;
    return true;
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::WARNING, log_level_, "count_tokens failed: %s", ex.what());
    return false;
  }
}

bool VartSession::count_text_tokens(const std::string& text, int& tokens) const {
  if (!loaded_ || !counter_) return false;
  try {
    const size_t count = counter_->Encode(text, true).size();
    if (count > static_cast<size_t>(std::numeric_limits<int>::max())) return false;
    tokens = static_cast<int>(count);
    return true;
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::WARNING, log_level_, "count_text_tokens failed: %s", ex.what());
    return false;
  }
}

bool VartSession::decode_tokens(const std::vector<int64_t>& ids, std::string& text) const {
  if (!loaded_ || !counter_) return false;
  try {
    text = counter_->Decode(std::vector<llm_tokenizer::TokenId>(ids.begin(), ids.end()), true);
    return true;
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::WARNING, log_level_, "decode_tokens failed: %s", ex.what());
    return false;
  }
}

VartCompletion VartSession::complete_raw(
    const std::string& prompt,
    const VartRequestOptions& request,
    const VartTokenCallback& on_token,
    const VartCancelCallback& cancelled) {
  VartCompletion completion;
  const int64_t session_ns = steady_ns();
  /* Restores the chat template and drops the raw text from the KV cache, also on an exception. */
  struct Restore {
    VartSession& session;
    ~Restore() {
      session.ctx_->SetPromptFormat(parse_prompt_format(session.prompt_format_));
      session.ctx_->SetSystemPrompt(session.config_system_prompt_);
      session.ctx_->ClearKVCache();
      session.resident_.clear();
      session.reset_prompt_account();
    }
  } restore{*this};

  try {
    resident_.clear();
    reset_prompt_account();
    if (!ctx_->ClearKVCache()) {
      completion.error = "session reset failed";
      return completion;
    }
    ctx_->SetPromptFormat(PromptFormat::Raw);
    /* Raw merges a system prompt into the text. A completion continues the text as sent. */
    ctx_->SetSystemPrompt("");
    GenerationOptions options = options_from_model(*ctx_);
    apply_request(options, request);
    bool stopped_by_caller = false;
    const CancelCallback cancel = [&]() { return stopped_by_caller || (cancelled && cancelled()); };
    VisibleTokenTimes times;
    const GenerationResult result =
        ctx_->Generate(prompt, options, to_token_callback(on_token, stopped_by_caller, session_ns, times), cancel);
    to_completion(result, stopped_by_caller, completion);
    if (completion.exceed_context) completion.n_ctx = ctx_->GetMaxSeqLen();
  } catch (const std::exception& ex) {
    completion.error = ex.what();
  }
  APP_LOG(AppLogLevel::INFO, log_level_, "vart raw result prompt_tokens=%d completion_tokens=%d finish_reason=%s%s%s",
          completion.prompt_tokens, completion.completion_tokens, completion.finish_reason.c_str(),
          completion.error.empty() ? "" : " error=", completion.error.c_str());
  return completion;
}
