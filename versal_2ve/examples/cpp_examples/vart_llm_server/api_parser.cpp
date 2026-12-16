/*
 * Copyright (C) 2026 Advanced Micro Devices, Inc.
 * Portions taken from llama.cpp (MIT, Copyright (c) 2023-2026 The ggml authors), see third_party/llama.cpp/LICENSE.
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
 * @file api_parser.cpp
 * @brief Map OpenAI HTTP requests onto the VART worker.
 */

#include "api_parser.hpp"

#include "request_convert.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

/* One stored Responses or chat completion object. items and transcript are used by Responses only. */
struct StoredObject {
  json object;
  json items;
  std::vector<VartChatMessage> transcript;
};

/* Keeps the newest k_limit objects in memory. The oldest is dropped first. Thread safe. */
class ObjectStore {
 public:
  void put(const std::string& id, StoredObject item) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (order_.size() == k_limit) {
      items_.erase(order_.front());
      order_.pop_front();
    }
    items_[id] = std::move(item);
    order_.push_back(id);
  }

  bool get(const std::string& id, StoredObject& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = items_.find(id);
    if (found == items_.end()) return false;
    out = found->second;
    return true;
  }

  bool erase(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (items_.erase(id) == 0) return false;
    order_.erase(std::find(order_.begin(), order_.end(), id));
    return true;
  }

  /* Newest first, as the OpenAI list routes return them. */
  json objects() {
    std::lock_guard<std::mutex> lock(mutex_);
    json list = json::array();
    for (auto it = order_.rbegin(); it != order_.rend(); ++it) list.push_back(items_.at(*it).object);
    return list;
  }

 private:
  static constexpr size_t k_limit = 256;
  std::mutex mutex_;
  std::map<std::string, StoredObject> items_;
  std::deque<std::string> order_;
};

namespace {

std::time_t unix_now();

// Adapted from llama.cpp tools/server/server-common.h. Type names follow OpenAI.
enum ErrorType {
  ERROR_TYPE_INVALID_REQUEST,
  ERROR_TYPE_SERVER,
  ERROR_TYPE_UNAVAILABLE,
};

json format_error_response(const std::string& message, ErrorType type) {
  int code = 500;
  const char * type_name = "server_error";
  switch (type) {
    case ERROR_TYPE_INVALID_REQUEST:
      code = 400;
      type_name = "invalid_request_error";
      break;
    case ERROR_TYPE_UNAVAILABLE:
      code = 503;
      break;
    case ERROR_TYPE_SERVER:
      break;
  }
  return {{"code", code}, {"message", message}, {"type", type_name}};
}

const char * const k_chat_roles = "'system', 'developer', 'user', and 'assistant'";

/* The most choices one request may ask for (n). */
const uint64_t k_max_choices = 128;

/* Legacy completions reply length when max_tokens is absent. */
const int k_default_completion_tokens = 16;

/* Smallest top_p VartLlmContext accepts. Stands in for top_p 0. */
const float k_min_top_p = 1e-6f;

/* bound is the accepted side, for example ">= 1" or "<= 2". kind is the field type: "integer" or "decimal". */
[[noreturn]] void out_of_range(const std::string& name, const json& value, const std::string& bound,
                               const std::string& kind) {
  const bool below = bound[0] == '>';
  throw RequestError("Invalid '" + name + "': " + kind + (below ? " below minimum" : " above maximum") +
                     " value. Expected a value " + bound + ", but got " + value.dump() + " instead.",
                     name, kind + (below ? "_below_min_value" : "_above_max_value"));
}

/* Optional boolean field. */
bool flag(const json& body, const char * key, const std::string& param) {
  if (!body.contains(key) || body.at(key).is_null()) return false;
  if (!body.at(key).is_boolean()) invalid_type(param, body.at(key), "a boolean");
  return body.at(key).get<bool>();
}

bool flag(const json& body, const char * key) {
  return flag(body, key, key);
}

void reject_unsupported_request(const json& body, bool allow_stream) {
  const auto present = [&](const char * key) {
    return body.contains(key) && !body.at(key).is_null();
  };

  if (present("tools")) {
    const json& tools = body.at("tools");
    if (!tools.is_array() || !tools.empty()) unsupported_param("tools");
  }
  if (present("tool_choice")) {
    const json& choice = body.at("tool_choice");
    if (!(choice.is_string() && choice.get<std::string>() == "none")) {
      unsupported_value("tool_choice", choice, "Only 'none' is supported.");
    }
  }
  if (present("parallel_tool_calls")) unsupported_param("parallel_tool_calls");
  if (present("functions")) unsupported_param("functions");
  if (present("function_call")) {
    const json& choice = body.at("function_call");
    if (!(choice.is_string() && choice.get<std::string>() == "none")) {
      unsupported_value("function_call", choice, "Only 'none' is supported.");
    }
  }
  if (present("modalities")) {
    const json& modalities = body.at("modalities");
    if (!modalities.is_array()) invalid_type("modalities", modalities, "an array");
    for (size_t i = 0; i < modalities.size(); ++i) {
      const std::string param = "modalities[" + std::to_string(i) + "]";
      if (!modalities.at(i).is_string()) invalid_type(param, modalities.at(i), "a string");
      const std::string modality = modalities.at(i).get<std::string>();
      if (modality == "audio") unsupported_value(param, modality, "Only 'text' is supported.");
      if (modality != "text") invalid_value(param, modality, "'text' and 'audio'");
    }
  }
  /* A prediction only speeds up the reply on OpenAI. The text is the same, so it is checked and ignored. */
  if (present("prediction")) {
    const json& prediction = body.at("prediction");
    if (!prediction.is_object()) invalid_type("prediction", prediction, "an object");
    const std::string type = require_string(prediction, "type", "prediction.type");
    if (type != "content") invalid_value("prediction.type", type, "'content'");
    if (!prediction.contains("content") || prediction.at("content").is_null()) missing_param("prediction.content");
    const json& content = prediction.at("content");
    if (!content.is_string() && !content.is_array()) invalid_type("prediction.content", content, "a string or an array");
  }
  if (present("response_format")) {
    const json& format = body.at("response_format");
    if (!format.is_object()) invalid_type("response_format", format, "an object");
    const std::string type = require_string(format, "type", "response_format.type");
    if (type == "json_object" || type == "json_schema") {
      unsupported_value("response_format.type", type, "Only 'text' is supported.");
    }
    if (type != "text") invalid_value("response_format.type", type, "'text', 'json_object', and 'json_schema'");
  }
  if (present("n")) {
    const json& n = body.at("n");
    if (!n.is_number_integer()) invalid_type("n", n, "an integer");
    if (!n.is_number_unsigned() || n.get<uint64_t>() == 0) out_of_range("n", n, ">= 1", "integer");
    if (n.get<uint64_t>() > k_max_choices) out_of_range("n", n, "<= " + std::to_string(k_max_choices), "integer");
  }
  for (const char * key : {
      "repetition_penalty", "logit_bias",
      "reasoning_effort", "reasoning", "audio",
      "web_search_options", "chat_template_kwargs", "grammar", "json_schema"}) {
    if (present(key)) unsupported_param(key);
  }
  if (present("stream_options")) {
    const json& options = body.at("stream_options");
    if (!options.is_object()) invalid_type("stream_options", options, "an object");
    for (auto it = options.begin(); it != options.end(); ++it) {
      if (it.key() != "include_usage" && it.key() != "include_obfuscation") {
        unsupported_param("stream_options." + it.key());
      }
    }
    flag(options, "include_usage", "stream_options.include_usage");
    flag(options, "include_obfuscation", "stream_options.include_obfuscation");
  }
  const bool stream = flag(body, "stream");
  if (!allow_stream && stream) unsupported_value("stream", true, "Only false is supported.");
  if (present("stream_options") && !stream) {
    throw RequestError("The 'stream_options' parameter is only allowed when 'stream' is enabled.", "stream_options",
                       "");
  }
}

/* Fields that chat, completions and responses share. Each value is checked, then ignored when VART has no
 * feature for it: store, service_tier, user, metadata and include. */
void check_common_fields(const json& body) {
  const auto present = [&](const char * key) {
    return body.contains(key) && !body.at(key).is_null();
  };
  if (present("user") && !body.at("user").is_string()) invalid_type("user", body.at("user"), "a string");
  flag(body, "store");
  if (present("service_tier")) {
    const json& tier = body.at("service_tier");
    if (!tier.is_string()) invalid_type("service_tier", tier, "a string");
    const std::string value = tier.get<std::string>();
    if (value != "auto" && value != "default" && value != "flex") {
      invalid_value("service_tier", value, "'auto', 'default', and 'flex'");
    }
  }
  if (present("metadata")) {
    const json& metadata = body.at("metadata");
    if (!metadata.is_object()) invalid_type("metadata", metadata, "an object");
    if (metadata.size() > 16) {
      throw RequestError("Invalid 'metadata': at most 16 keys are allowed.", "metadata", "invalid_value");
    }
    for (auto it = metadata.begin(); it != metadata.end(); ++it) {
      if (!it.value().is_string()) invalid_type("metadata." + it.key(), it.value(), "a string");
      if (it.key().size() > 64) {
        throw RequestError("Invalid 'metadata': keys are at most 64 characters.", "metadata", "invalid_value");
      }
      if (it.value().get<std::string>().size() > 512) {
        throw RequestError("Invalid 'metadata': values are at most 512 characters.", "metadata", "invalid_value");
      }
    }
  }
  if (present("include")) {
    const json& include = body.at("include");
    if (!include.is_array()) invalid_type("include", include, "an array");
    for (size_t i = 0; i < include.size(); ++i) {
      const std::string param = "include[" + std::to_string(i) + "]";
      if (!include.at(i).is_string()) invalid_type(param, include.at(i), "a string");
      const std::string value = include.at(i).get<std::string>();
      if (value != "file_search_call.results" && value != "message.input_image.image_url" &&
          value != "computer_call_output.output.image_url") {
        invalid_value(param, value, "'file_search_call.results', 'message.input_image.image_url', and "
                      "'computer_call_output.output.image_url'");
      }
    }
  }
}

/* Responses fields VART can't serve. Checked before conversion so errors name the client field.
 * Keep in sync with convert_responses_to_chat in request_convert.cpp. */
void reject_unsupported_responses(const json& body) {
  const auto present = [&](const char * key) {
    return body.contains(key) && !body.at(key).is_null();
  };

  if (present("reasoning")) unsupported_param("reasoning");
  if (present("tools")) {
    const json& tools = body.at("tools");
    if (!tools.is_array() || !tools.empty()) unsupported_param("tools");
  }
  if (present("text")) {
    const json& text = body.at("text");
    if (!text.is_object()) invalid_type("text", text, "an object");
    if (text.contains("format") && !text.at("format").is_null()) {
      const json& format = text.at("format");
      if (!format.is_object()) invalid_type("text.format", format, "an object");
      const std::string type = require_string(format, "type", "text.format.type");
      if (type == "json_object" || type == "json_schema") {
        unsupported_value("text.format.type", type, "Only 'text' is supported.");
      }
      if (type != "text") invalid_value("text.format.type", type, "'text', 'json_schema', and 'json_object'");
    }
  }
  if (present("truncation")) {
    const json& truncation = body.at("truncation");
    if (!truncation.is_string()) invalid_type("truncation", truncation, "a string");
    if (truncation == "auto") unsupported_value("truncation", truncation, "Only 'disabled' is supported.");
    if (truncation != "disabled") invalid_value("truncation", truncation, "'auto' and 'disabled'");
  }
  if (!present("input") || !body.at("input").is_array()) return;
  const json& items = body.at("input");
  for (size_t i = 0; i < items.size(); ++i) {
    const json& item = items.at(i);
    const std::string item_param = "input[" + std::to_string(i) + "]";
    if (!item.is_object()) continue;
    const json type = item.value("type", json());
    /* A reasoning item replays an earlier reply. It becomes reasoning_content, which the prompt leaves out. */
    if (type == "function_call" || type == "function_call_output") {
      unsupported_value(item_param + ".type", type, "Only 'message' and 'reasoning' items are supported.");
    }
    if (!item.contains("content") || !item.at("content").is_array()) continue;
    const json& parts = item.at("content");
    for (size_t j = 0; j < parts.size(); ++j) {
      const json& part = parts.at(j);
      if (!part.is_object() || !part.contains("type")) continue;
      if (part.at("type") == "input_image" || part.at("type") == "input_file") {
        unsupported_value(item_param + ".content[" + std::to_string(j) + "].type", part.at("type"),
                          "Only 'input_text' is supported.");
      }
    }
  }
}

/* Anthropic fields VART can't serve. Checked before conversion so errors use the client message index.
 * Keep in sync with convert_anthropic_to_chat in request_convert.cpp. */
void reject_unsupported_anthropic(const json& body) {
  if (body.contains("thinking") && body.at("thinking").is_object()) {
    const json& thinking = body.at("thinking");
    if (thinking.contains("type") && thinking.at("type") != "disabled") {
      unsupported_value("thinking.type", thinking.at("type"), "Only 'disabled' is supported.");
    }
  }
  if (!body.contains("messages") || !body.at("messages").is_array()) return;
  const json& messages = body.at("messages");
  for (size_t i = 0; i < messages.size(); ++i) {
    const json& message = messages.at(i);
    if (!message.is_object() || !message.contains("content") || !message.at("content").is_array()) continue;
    const json& blocks = message.at("content");
    for (size_t j = 0; j < blocks.size(); ++j) {
      const json& block = blocks.at(j);
      if (block.is_object() && block.contains("type") && block.at("type") != "text") {
        unsupported_value("messages[" + std::to_string(i) + "].content[" + std::to_string(j) + "].type",
                          block.at("type"), "Only 'text' is supported.");
      }
    }
  }
}

/* OpenAI takes at most 4 stop sequences. Anthropic stop_sequences has no limit. */
void limit_stop_count(const json& body) {
  if (!body.contains("stop") || !body.at("stop").is_array() || body.at("stop").size() <= 4) return;
  throw RequestError("Invalid 'stop': array too long. Expected an array with maximum length 4, but got an array with "
                     "length " + std::to_string(body.at("stop").size()) + " instead.", "stop", "array_above_max_length");
}

/* One choice of a reply. */
struct GeneratedChoice {
  std::string text;
  std::string finish_reason;
  int completion_tokens = 0;
  std::vector<GeneratedToken> tokens;
  /* Cumulative token log probability. Only best_of reads it. */
  double score = 0.0;
};

struct GeneratedReply {
  std::string id;
  std::string model;
  /* The prompt counts once per input, not once per choice. */
  int prompt_tokens = 0;
  int cached_tokens = 0;
  /* Total over all choices. */
  int completion_tokens = 0;
  bool logprobs = false;
  /* Chat only: how many alternatives to publish. Completions uses the token list. */
  int top_logprobs = 0;
  /* VartSession::reasoning_model() of the model that ran. */
  bool reasoning_model = false;
  std::vector<GeneratedChoice> choices;
};

AdapterResponse json_response(const json& body, int status = 200) {
  AdapterResponse response;
  response.status = status;
  response.content_type = "application/json";
  response.body = body.dump(2, ' ', false, json::error_handler_t::replace);
  return response;
}

AdapterResponse error_response(
    const std::string& message,
    ErrorType type = ERROR_TYPE_INVALID_REQUEST,
    const std::string& param = "",
    const std::string& code = "") {
  const json fields = format_error_response(message, type);
  /* HTTP status carries the number. error.code is the OpenAI string code. */
  return api_error(fields.at("code").get<int>(), message, fields.at("type").get<std::string>(), param, code);
}

AdapterResponse model_not_found(const std::string& model) {
  return api_error(404, "The model `" + model + "` does not exist or you do not have access to it.",
                   "invalid_request_error", "", "model_not_found");
}

/* Anthropic error.type for an HTTP status. */
const char * anthropic_error_type(int status) {
  if (status == 401) return "authentication_error";
  if (status == 403) return "permission_error";
  if (status == 404) return "not_found_error";
  if (status == 413) return "request_too_large";
  if (status == 429) return "rate_limit_error";
  if (status == 503 || status == 529) return "overloaded_error";
  return status >= 500 ? "api_error" : "invalid_request_error";
}

json anthropic_error_json(int status, const std::string& message) {
  return {{"type", "error"}, {"error", {{"type", anthropic_error_type(status)}, {"message", message}}}};
}

/* The /v1/messages routes use Anthropic errors, so rewrite an OpenAI error body. Other bodies stay. */
AdapterResponse anthropic_errors(AdapterResponse response) {
  if (response.status < 400 || response.event_stream) return response;
  const json body = json::parse(response.body, nullptr, false);
  if (!body.is_object() || !body.contains("error") || !body.at("error").is_object()) return response;
  const json message = body.at("error").value("message", json());
  if (!message.is_string()) return response;
  return json_response(anthropic_error_json(response.status, message.get<std::string>()), response.status);
}

/* Map a handler exception to an OpenAI error. Call only inside a catch block.
 * A json::exception is a field the validators do not check; the log keeps the parser text. */
AdapterResponse exception_response(AppLogLevel log_level) {
  try {
    throw;
  } catch (const RequestError& ex) {
    return error_response(ex.what(), ERROR_TYPE_INVALID_REQUEST, ex.param, ex.code);
  } catch (const json::exception& ex) {
    APP_LOG(AppLogLevel::WARNING, log_level, "request field has an unexpected type: %s", ex.what());
    return error_response("Invalid type for a field in the request body.", ERROR_TYPE_INVALID_REQUEST, "",
                          "invalid_type");
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::ERROR, log_level, "request handler failed: %s", ex.what());
    return error_response("The server had an error while processing your request.", ERROR_TYPE_SERVER);
  }
}

/* OpenAI context_length_exceeded. param is "messages", "input" (responses), or "prompt" (completions). */
json exceed_context_body(const VartJobResult& result, const std::string& param) {
  std::string message;
  if (result.n_ctx > 0) {
    message = "This model's maximum context length is " + std::to_string(result.n_ctx) + " tokens. However, ";
  } else {
    message = "This model's maximum context length was exceeded. ";
  }
  if (result.n_ctx > 0 && result.n_prompt_tokens > 0) {
    message += "your " + param + " resulted in " + std::to_string(result.n_prompt_tokens) + " tokens. ";
  } else if (result.n_ctx > 0) {
    message += "your " + param + (param == "messages" ? " leave" : " leaves") + " no room for the completion. ";
  }
  message += "Please reduce the length of the " + param + ".";
  return {
    {"message", message},
    {"type", "invalid_request_error"},
    {"param", param},
    {"code", "context_length_exceeded"},
  };
}

void log_job_failure(AppLogLevel log_level, ErrorType type, const std::string& message);

VartJobResult failed_job(const VartCompletion& completion) {
  VartJobResult result;
  result.ok = false;
  result.error = completion.error;
  result.exceed_context = completion.exceed_context;
  result.n_prompt_tokens = completion.n_prompt_tokens;
  result.n_ctx = completion.n_ctx;
  return result;
}

AdapterResponse job_failure_response(AppLogLevel log_level, const VartJobResult& result,
                                     const std::string& prompt_param = "messages") {
  if (result.exceed_context) {
    APP_LOG(AppLogLevel::WARNING, log_level, "%s", result.error.c_str());
    return json_response({{"error", exceed_context_body(result, prompt_param)}}, 400);
  }
  log_job_failure(log_level, ERROR_TYPE_SERVER, result.error);
  return error_response(result.error, ERROR_TYPE_SERVER);
}

json parse_body(const AdapterRequest& req) {
  json body = json::parse(req.body, nullptr, false);
  if (body.is_discarded()) {
    throw RequestError("We could not parse the JSON body of your request. (HINT: This likely means you aren't using "
                       "your HTTP library correctly. The OpenAI API expects a JSON payload, but what was sent was "
                       "not valid JSON.)", "", "");
  }
  if (!body.is_object()) {
    throw RequestError(std::string("Invalid type for the request body: expected an object, but got ") +
                       json_type_name(body) + " instead.", "", "invalid_type");
  }
  return body;
}

std::string make_id(const char * prefix) {
  static std::atomic<uint64_t> counter{1};
  return std::string(prefix) + std::to_string(unix_now()) + "-" +
         std::to_string(counter.fetch_add(1));
}

std::string content_to_text(const json& content, const std::string& param, bool indexed, bool allow_refusal = false) {
  if (content.is_null()) return {};
  if (content.is_string()) return content.get<std::string>();
  if (!content.is_array()) invalid_type(param, content, "a string or an array");
  std::string text;
  for (size_t i = 0; i < content.size(); ++i) {
    const json& part = content.at(i);
    const std::string part_param = indexed ? param + "[" + std::to_string(i) + "]" : param;
    const auto field = [&](const char * name) { return indexed ? part_param + name : param; };
    if (part.is_string()) {
      text += part.get<std::string>();
      continue;
    }
    if (!part.is_object()) invalid_type(part_param, part, "an object");
    const std::string type = require_string(part, "type", field(".type"));
    if (type == "image_url" || type == "input_audio" || type == "file") {
      unsupported_value(field(".type"), type, "Only 'text' is supported.");
    }
    /* Only an assistant message may hold a refusal part. Its text is the reply. */
    if (type == "refusal" && allow_refusal) {
      text += require_string(part, "refusal", field(".refusal"));
      continue;
    }
    if (type != "text" && type != "input_text" && type != "output_text") {
      invalid_value(field(".type"), type, "'text', 'image_url', 'input_audio', 'file', and 'refusal'");
    }
    text += require_string(part, "text", field(".text"));
  }
  return text;
}

/* root is the client field named in errors.
 * indexed true: errors name the item, such as messages[1].role.
 * indexed false: errors name only root. Converted routes use this because the converter can add
 * or drop messages, so a message index would not match the client body. */
std::vector<VartChatMessage> parse_messages(const json& body, const std::string& root = "messages",
                                            bool indexed = true) {
  if (!body.contains("messages") || body.at("messages").is_null()) missing_param(root);
  const json& items = body.at("messages");
  if (!items.is_array()) invalid_type(root, items, "an array");
  if (items.empty()) {
    throw RequestError("Invalid '" + root + "': empty array. Expected an array with minimum length 1, but got an "
                       "empty array instead.", root, "empty_array");
  }

  std::vector<VartChatMessage> messages;
  for (size_t i = 0; i < items.size(); ++i) {
    const json& item = items.at(i);
    const std::string item_param = indexed ? root + "[" + std::to_string(i) + "]" : root;
    const auto field = [&](const char * name) { return indexed ? item_param + name : root; };
    if (!item.is_object()) invalid_type(item_param, item, "an object");
    std::string role = require_string(item, "role", field(".role"));
    if (role == "tool" || role == "function") {
      unsupported_value(field(".role"), item.at("role"), std::string("Supported values are: ") + k_chat_roles + ".");
    }
    if (role != "system" && role != "developer" && role != "user" && role != "assistant") {
      invalid_value(field(".role"), item.at("role"), k_chat_roles);
    }
    if (role == "developer") role = "system";
    if (item.contains("tool_calls")) unsupported_param(field(".tool_calls"));
    /* An assistant reasoning_content is the reasoning of an earlier reply. The prompt leaves it out. */
    if (item.contains("reasoning_content") && role != "assistant") unsupported_param(field(".reasoning_content"));

    const bool has_content = item.contains("content") && !item.at("content").is_null();
    if (!has_content && role != "assistant") missing_param(field(".content"));
    std::string content;
    if (has_content) content = content_to_text(item.at("content"), field(".content"), indexed, role == "assistant");
    if (role == "assistant" && !has_content && item.contains("refusal") && item.at("refusal").is_string()) {
      content = item.at("refusal").get<std::string>();
    }
    messages.push_back({std::move(role), std::move(content)});
  }
  return messages;
}

/* VartSession drops system turns and answers the last user turn. */
void require_user_turn(const std::vector<VartChatMessage>& messages, const std::string& param) {
  auto last = std::find_if(messages.rbegin(), messages.rend(),
                           [](const VartChatMessage& message) { return message.role != "system"; });
  if (last == messages.rend() || last->role != "user") {
    throw RequestError("Invalid '" + param + "': the last message that is not 'system' or 'developer' must have "
                       "role 'user'.", param, "invalid_value");
  }
}

std::vector<std::string> parse_stops(const json& body) {
  std::vector<std::string> stops;
  if (!body.contains("stop") || body.at("stop").is_null()) return stops;
  const json& stop = body.at("stop");
  if (stop.is_array() && stop.empty()) {
    throw RequestError("Invalid 'stop': empty array. Expected an array with minimum length 1, but got an empty "
                       "array instead.", "stop", "empty_array");
  }
  if (stop.is_string()) {
    stops.push_back(stop.get<std::string>());
  } else if (stop.is_array()) {
    for (size_t i = 0; i < stop.size(); ++i) {
      if (!stop.at(i).is_string()) invalid_type("stop[" + std::to_string(i) + "]", stop.at(i), "a string");
      stops.push_back(stop.at(i).get<std::string>());
    }
  } else {
    invalid_type("stop", stop, "a string or an array of strings");
  }
  return stops;
}

/* -1 (llama.cpp extension) means no limit. max_output_tokens comes from the responses route.
 * Legacy completions take 0 and default to 16, as in the OpenAI spec. */
int requested_max_tokens(const json& body, bool legacy) {
  const char * key = nullptr;
  for (const char * name : {"max_completion_tokens", "max_tokens", "max_output_tokens"}) {
    if (body.contains(name) && !body.at(name).is_null()) {
      key = name;
      break;
    }
  }
  if (!key) return legacy ? k_default_completion_tokens : -1;
  const json& value = body.at(key);
  if (!value.is_number_integer()) invalid_type(key, value, "an integer");
  const int max = std::numeric_limits<int>::max();
  if (value.is_number_unsigned() && value.get<uint64_t>() > static_cast<uint64_t>(max)) {
    out_of_range(key, value, "<= " + std::to_string(max), "integer");
  }
  const int64_t count = value.get<int64_t>();
  if (count == -1 && !legacy) return -1;
  const int64_t min = legacy ? 0 : 1;
  if (count < min) out_of_range(key, value, ">= " + std::to_string(min), "integer");
  if (count > max) out_of_range(key, value, "<= " + std::to_string(max), "integer");
  return static_cast<int>(count);
}

/* Optional decimal in [min, max]. min_open makes the lower bound exclusive. */
bool decimal_in_range(const json& body, const char * key, int min, bool min_open, int max, float& out) {
  if (!body.contains(key) || body.at(key).is_null()) return false;
  const json& value = body.at(key);
  if (!value.is_number()) invalid_type(key, value, "a decimal");
  const double number = value.get<double>();
  if (min_open ? number <= min : number < min) {
    out_of_range(key, value, (min_open ? "> " : ">= ") + std::to_string(min), "decimal");
  }
  if (number > max) out_of_range(key, value, "<= " + std::to_string(max), "decimal");
  out = static_cast<float>(number);
  return true;
}

/* Optional integer in [min, max]. */
bool integer_in_range(const json& body, const char * key, int64_t min, int64_t max, int64_t& out) {
  if (!body.contains(key) || body.at(key).is_null()) return false;
  const json& value = body.at(key);
  if (!value.is_number_integer()) invalid_type(key, value, "an integer");
  if (value.is_number_unsigned() && value.get<uint64_t>() > static_cast<uint64_t>(max)) {
    out_of_range(key, value, "<= " + std::to_string(max), "integer");
  }
  out = value.get<int64_t>();
  if (out < min) out_of_range(key, value, ">= " + std::to_string(min), "integer");
  if (out > max) out_of_range(key, value, "<= " + std::to_string(max), "integer");
  return true;
}

/* Chat completions: logprobs is a boolean, top_logprobs is 0..20. */
void parse_chat_logprobs(const json& body, VartRequestOptions& options) {
  options.logprobs = flag(body, "logprobs");
  if (!body.contains("top_logprobs") || body.at("top_logprobs").is_null()) return;
  if (!options.logprobs) {
    throw RequestError("Invalid 'top_logprobs': 'logprobs' must be true when 'top_logprobs' is set.",
                       "top_logprobs", "invalid_value");
  }
  int64_t count = 0;
  integer_in_range(body, "top_logprobs", 0, 20, count);
  options.top_logprobs = static_cast<int>(count);
}

/* Legacy completions: logprobs is an integer 0..5, the alternative count. */
void parse_completion_logprobs(const json& body, VartRequestOptions& options) {
  int64_t count = 0;
  if (!integer_in_range(body, "logprobs", 0, 5, count)) return;
  options.logprobs = true;
  options.top_logprobs = static_cast<int>(count);
}

/* Fields VartLlmContext samples with. Omitted fields keep the model config. */
VartRequestOptions request_options(const json& body, bool legacy_logprobs) {
  VartRequestOptions options;
  options.max_tokens = requested_max_tokens(body, legacy_logprobs);
  decimal_in_range(body, "temperature", 0, false, 2, options.temperature);
  /* VartLlmContext takes top_p in (0, 1]. A tiny value keeps only the most likely token, as top_p 0 does. */
  if (decimal_in_range(body, "top_p", 0, false, 1, options.top_p) && options.top_p == 0.0f) {
    options.top_p = k_min_top_p;
  }
  for (const char * key : {"presence_penalty", "frequency_penalty"}) {
    float penalty = 0;
    if (decimal_in_range(body, key, -2, false, 2, penalty) && penalty != 0) {
      unsupported_value(key, body.at(key), "Only the default (0) value is supported.");
    }
  }
  int64_t value = 0;
  if (integer_in_range(body, "top_k", 0, std::numeric_limits<int>::max(), value)) {
    options.top_k = static_cast<int>(value);
  }
  /* OpenAI takes any 64-bit seed. The sampler takes 32 bits, so the low 32 bits are used. */
  if (integer_in_range(body, "seed", std::numeric_limits<int64_t>::min(), std::numeric_limits<int64_t>::max(),
                       value)) {
    options.has_seed = true;
    options.seed = static_cast<uint32_t>(static_cast<uint64_t>(value));
  }
  if (legacy_logprobs) parse_completion_logprobs(body, options);
  else parse_chat_logprobs(body, options);
  return options;
}

void log_job_failure(AppLogLevel log_level, ErrorType type, const std::string& message) {
  if (type == ERROR_TYPE_UNAVAILABLE) {
    APP_LOG(AppLogLevel::WARNING, log_level, "VART queue rejected the request: %s", message.c_str());
  } else if (type == ERROR_TYPE_SERVER) {
    APP_LOG(AppLogLevel::ERROR, log_level, "VART request failed: %s", message.c_str());
  }
}

std::string requested_model(const json& body) {
  if (!body.contains("model") || body.at("model").is_null()) {
    throw RequestError("you must provide a model parameter", "", "");
  }
  if (!body.at("model").is_string()) invalid_type("model", body.at("model"), "a string");
  return body.at("model").get<std::string>();
}

/* Client field that holds the conversation, for error.param. */
struct InputField {
  const char * name;
  bool indexed;
};
const InputField k_chat_input{"messages", true};
const InputField k_responses_input{"input", false};
const InputField k_anthropic_input{"messages", false};

/* One input of POST /v1/completions. Token ids are turned into text on the worker. */
struct PromptInput {
  std::string text;
  std::vector<int64_t> ids;
  bool from_ids = false;
};

/* How a failure after the first stream event is written. */
enum class ErrorStyle { OpenAI, Anthropic, Responses };

struct PreparedRequest {
  std::string model;
  std::vector<VartChatMessage> messages;
  VartRequestOptions request;
  std::string input_param;
  ErrorStyle error_style = ErrorStyle::OpenAI;
  /* Choices per input. */
  int n = 1;
  /* Completions: each prompt runs as plain text, with no chat template. */
  std::vector<PromptInput> prompts;
  /* Completions: candidates per prompt, 0 when best_of is not used. */
  int best_of = 0;
  bool echo = false;
  /* Responses stream: the next event number. The error writer reads it after the job. */
  std::shared_ptr<int> sequence = std::make_shared<int>(0);
};

/* n was checked by reject_unsupported_request. */
int choice_count(const json& body) {
  if (!body.contains("n") || body.at("n").is_null()) return 1;
  return static_cast<int>(body.at("n").get<uint64_t>());
}

bool prepare_request(
    const json& body,
    const ModelCatalog& catalog,
    PreparedRequest& prepared,
    AdapterResponse& error,
    const std::vector<PromptInput> * prompts,
    bool allow_stream,
    bool legacy_logprobs = false,
    const InputField& input = k_chat_input) {
  reject_unsupported_request(body, allow_stream);
  check_common_fields(body);
  if (prompts) {
    prepared.input_param = "prompt";
    prepared.prompts = *prompts;
  } else {
    prepared.input_param = input.name;
    prepared.messages = parse_messages(body, input.name, input.indexed);
    require_user_turn(prepared.messages, input.name);
  }
  prepared.model = requested_model(body);
  if (!catalog.find(prepared.model)) {
    error = model_not_found(prepared.model);
    return false;
  }
  prepared.request = request_options(body, legacy_logprobs);
  prepared.request.stop = parse_stops(body);
  prepared.n = choice_count(body);
  return true;
}

/* The plain text of each completions prompt. Token ids are decoded with the model tokenizer. */
bool plain_prompts(const VartSession& session, const PreparedRequest& prepared, std::vector<std::string>& texts) {
  for (const PromptInput& prompt : prepared.prompts) {
    texts.emplace_back();
    if (!prompt.from_ids) {
      texts.back() = prompt.text;
    } else if (!session.decode_tokens(prompt.ids, texts.back())) {
      return false;
    }
  }
  return true;
}

/* One generation: the chat messages, or one plain-text prompt when text is set. */
VartCompletion run_once(VartSession& session, const PreparedRequest& prepared, const std::string * text,
                        const VartRequestOptions& options, const VartTokenCallback& on_token,
                        const VartCancelCallback& cancelled) {
  return text ? session.complete_raw(*text, options, on_token, cancelled)
              : session.complete(prepared.messages, options, on_token, cancelled);
}

/* Cumulative log probability of a choice, for best_of. */
double score_of(const std::vector<GeneratedToken>& tokens) {
  double score = 0.0;
  for (const GeneratedToken& token : tokens) score += token.logprob;
  return score;
}

int token_sum(int prompt, int completion);

/* Runs a prepared request on the worker, one generation per choice. Chat, responses, messages, completions. */
bool generate_prepared(
    const PreparedRequest& prepared,
    VartWorker& worker,
    GeneratedReply& reply,
    AdapterResponse& error,
    AppLogLevel log_level) {
  reply.model = prepared.model;
  reply.logprobs = prepared.request.logprobs;
  reply.top_logprobs = prepared.request.top_logprobs;
  bool accepted = false;
  /* Job registered on the worker. The callbacks are stored and passed to VartSession. */
  const VartJobResult result = worker.run(prepared.model, [&](VartSession& session) {
    const auto keep_going = [](const GeneratedToken&) { return true; };
    const auto cancelled = []() { return false; };
    reply.reasoning_model = session.reasoning_model();
    std::vector<std::string> texts;
    if (!prepared.prompts.empty() && !plain_prompts(session, prepared, texts)) {
      return VartJobResult{false, "Failed to decode the prompt tokens"};
    }
    const size_t inputs = prepared.prompts.empty() ? 1 : texts.size();
    const int candidates = prepared.best_of > 0 ? prepared.best_of : prepared.n;
    for (size_t input = 0; input < inputs; ++input) {
      const std::string * text = prepared.prompts.empty() ? nullptr : &texts[input];
      const std::string echoed = prepared.echo && text ? *text : std::string();
      std::vector<GeneratedChoice> pool;
      if (prepared.request.max_tokens == 0) {
        /* A reply of zero tokens needs no model run. */
        int tokens = 0;
        if (!text || !session.count_text_tokens(*text, tokens)) return VartJobResult{false, "Failed to count tokens"};
        reply.prompt_tokens = token_sum(reply.prompt_tokens, tokens);
        for (int c = 0; c < prepared.n; ++c) pool.push_back(GeneratedChoice{echoed, "length", 0, {}, 0.0});
      } else {
        for (int c = 0; c < candidates; ++c) {
          VartRequestOptions options = prepared.request;
          if (options.has_seed) options.seed += static_cast<uint32_t>(c);
          if (prepared.best_of > 0) options.logprobs = true;
          VartCompletion completion = run_once(session, prepared, text, options, keep_going, cancelled);
          if (!completion.ok) return failed_job(completion);
          if (c == 0) {
            reply.prompt_tokens = token_sum(reply.prompt_tokens, completion.prompt_tokens);
            if (input == 0) reply.cached_tokens = completion.cached_tokens;
          }
          reply.completion_tokens = token_sum(reply.completion_tokens, completion.completion_tokens);
          GeneratedChoice choice;
          choice.text = echoed + completion.text;
          choice.finish_reason = std::move(completion.finish_reason);
          choice.completion_tokens = completion.completion_tokens;
          choice.score = score_of(completion.tokens);
          choice.tokens = std::move(completion.tokens);
          pool.push_back(std::move(choice));
        }
        if (prepared.best_of > 0) {
          std::stable_sort(pool.begin(), pool.end(),
                           [](const GeneratedChoice& a, const GeneratedChoice& b) { return a.score > b.score; });
          pool.resize(static_cast<size_t>(prepared.n));
        }
      }
      for (GeneratedChoice& choice : pool) reply.choices.push_back(std::move(choice));
    }
    return VartJobResult{};
  }, accepted);
  if (!accepted) {
    log_job_failure(log_level, ERROR_TYPE_UNAVAILABLE, result.error);
    error = error_response(result.error, ERROR_TYPE_UNAVAILABLE);
    return false;
  }
  if (!result.ok) {
    error = job_failure_response(log_level, result, prepared.input_param);
    return false;
  }
  reply.id = make_id("chatcmpl-");
  return true;
}

/* Chat, responses and messages: validate the body, then generate. */
bool generate(
    const json& body,
    const ModelCatalog& catalog,
    VartWorker& worker,
    GeneratedReply& reply,
    AdapterResponse& error,
    AppLogLevel log_level,
    bool allow_stream = true,
    const InputField& input = k_chat_input) {
  PreparedRequest prepared;
  if (!prepare_request(body, catalog, prepared, error, nullptr, allow_stream, false, input)) return false;
  return generate_prepared(prepared, worker, reply, error, log_level);
}

int token_sum(int prompt, int completion) {
  if (prompt < 0) prompt = 0;
  if (completion < 0) completion = 0;
  if (prompt > std::numeric_limits<int>::max() - completion) return std::numeric_limits<int>::max();
  return prompt + completion;
}

int next_sequence(int& sequence) {
  if (sequence >= std::numeric_limits<int>::max()) return sequence;
  return sequence++;
}

std::time_t unix_now() {
  const std::time_t now = std::time(nullptr);
  return now == static_cast<std::time_t>(-1) ? 0 : now;
}

json usage_chat(const GeneratedReply& reply, int reasoning_tokens = 0) {
  return {
    {"prompt_tokens", reply.prompt_tokens},
    {"completion_tokens", reply.completion_tokens},
    {"total_tokens", token_sum(reply.prompt_tokens, reply.completion_tokens)},
    {"prompt_tokens_details", {
      {"cached_tokens", reply.cached_tokens},
      {"audio_tokens", 0},
    }},
    {"completion_tokens_details", {
      {"reasoning_tokens", reasoning_tokens},
      {"audio_tokens", 0},
      {"accepted_prediction_tokens", 0},
      {"rejected_prediction_tokens", 0},
    }},
  };
}

json utf8_bytes(const std::string& text) {
  json bytes = json::array();
  for (unsigned char ch : text) bytes.push_back(static_cast<int>(ch));
  return bytes;
}

/* alternative_limit is the chat top_logprobs count. The sampler may append the
   sampled token past that count; chat publishes only the requested number. */
json token_logprobs(const GeneratedToken& token, int) {
  /* Main's GeneratedToken carries the sampled logprob only, not alternatives. */
  return {
    {"token", token.text},
    {"logprob", token.logprob},
    {"bytes", utf8_bytes(token.text)},
    {"top_logprobs", json::array()},
  };
}

/* Chat logprobs object. refusal is always null. */
json chat_logprobs(json content) {
  return {{"content", std::move(content)}, {"refusal", nullptr}};
}

json completion_logprobs(const GeneratedReply& reply, const GeneratedChoice& choice) {
  if (!reply.logprobs) return nullptr;
  json content = json::array();
  for (const GeneratedToken& token : choice.tokens) {
    content.push_back(token_logprobs(token, reply.top_logprobs));
  }
  return chat_logprobs(std::move(content));
}

/* Legacy logprobs object of a list of tokens. */
json legacy_logprobs_of(const std::vector<GeneratedToken>& list) {
  json tokens = json::array();
  json token_logprobs = json::array();
  json top_logprobs = json::array();
  json text_offset = json::array();
  for (const GeneratedToken& token : list) {
    json alternatives = json::object();
    alternatives[token.text] = token.logprob;
    tokens.push_back(token.text);
    token_logprobs.push_back(token.logprob);
    top_logprobs.push_back(std::move(alternatives));
    text_offset.push_back(token.text_offset);
  }
  return {
    {"tokens", std::move(tokens)},
    {"token_logprobs", std::move(token_logprobs)},
    {"top_logprobs", std::move(top_logprobs)},
    {"text_offset", std::move(text_offset)},
  };
}

json legacy_completion_logprobs(const GeneratedReply& reply, const GeneratedChoice& choice) {
  if (!reply.logprobs) return nullptr;
  return legacy_logprobs_of(choice.tokens);
}

std::string sse_data(const json& value) {
  return "data: " + value.dump(-1, ' ', false, json::error_handler_t::replace) + "\n\n";
}

/* Error event of a stream that fails after the first event. code and param may be empty (null). */
std::string sse_error_event(ErrorStyle style, const std::string& message, const std::string& code = "server_error",
                            const std::string& param = "", int sequence = 0) {
  if (style == ErrorStyle::Anthropic) return "event: error\n" + sse_data(anthropic_error_json(500, message));
  const json code_value = code.empty() ? json(nullptr) : json(code);
  const json param_value = param.empty() ? json(nullptr) : json(param);
  if (style == ErrorStyle::Responses) {
    return "event: error\n" + sse_data({
      {"type", "error"}, {"code", code_value}, {"message", message}, {"param", param_value},
      {"sequence_number", sequence},
    });
  }
  return sse_data({
    {"error", {
      {"message", message},
      {"type", code == "context_length_exceeded" ? "invalid_request_error" : "server_error"},
      {"param", param_value},
      {"code", code == "server_error" ? json(nullptr) : code_value},
    }},
  });
}

/* True when the finish events must not be sent. on_done reports a real VART error. */
bool stream_failed(
    const std::shared_ptr<SseQueue>& queue,
    const VartCompletion& completion,
    VartJobResult& result) {
  if (queue->cancelled() || completion.error == "cancelled") {
    result = {};
    return true;
  }
  if (!completion.ok) {
    result = failed_job(completion);
    return true;
  }
  return false;
}

AdapterResponse open_stream(
    VartWorker& worker,
    const PreparedRequest& prepared,
    VartWorker::Job job,
    std::shared_ptr<SseQueue> queue,
    AppLogLevel log_level) {
  auto outcome = std::make_shared<VartJobResult>();
  const std::string input_param = prepared.input_param;
  const ErrorStyle style = prepared.error_style;
  const std::shared_ptr<int> sequence = prepared.sequence;
  /* Called by VartWorker after the stream job. Registered through worker.submit. */
  const auto on_done = [queue, outcome, log_level, input_param, style, sequence](const VartJobResult& result) {
    struct Finish {
      SseQueue * queue;
      ~Finish() { queue->finish(); }
    } finish{queue.get()};
    *outcome = result;
    /* Nothing was sent yet, so the caller can still answer with a status. */
    if (!result.ok && !queue->cancelled() && queue->started()) {
      if (result.exceed_context) {
        APP_LOG(AppLogLevel::WARNING, log_level, "%s", result.error.c_str());
        const json body = exceed_context_body(result, input_param);
        queue->push(sse_error_event(style, body.at("message").get<std::string>(), "context_length_exceeded",
                                    input_param, *sequence));
      } else {
        AppLogLevel level = log_level;
        log_job_failure(level, ERROR_TYPE_SERVER, result.error);
        queue->push(sse_error_event(style, result.error, "server_error", "", *sequence));
      }
    }
  };
  std::string message;
  if (!worker.submit(prepared.model, std::move(job), message, on_done)) {
    log_job_failure(log_level, ERROR_TYPE_UNAVAILABLE, message);
    return error_response(message, ERROR_TYPE_UNAVAILABLE);
  }
  if (!queue->wait_first() && !outcome->ok) {
    return job_failure_response(log_level, *outcome, input_param);
  }
  AdapterResponse response;
  response.event_stream = true;
  response.content_type = "text/event-stream; charset=utf-8";
  response.live = std::move(queue);
  return response;
}

/* A whole reply split into its <think> reasoning and the answer. */
struct SplitReply {
  std::string reasoning;
  std::string content;
  bool has_reasoning = false;
  int reasoning_tokens = 0;
};

SplitReply split_reply(const std::vector<GeneratedToken>& tokens, bool reasoning_model) {
  ReasoningSplit split(reasoning_model);
  SplitReply out;
  for (const GeneratedToken& token : tokens) split.add(token.text, out.reasoning, out.content);
  split.finish(out.reasoning, out.content);
  out.has_reasoning = split.has_reasoning();
  out.reasoning_tokens = split.reasoning_tokens();
  return out;
}

json chat_body(const GeneratedReply& reply) {
  json choices = json::array();
  int reasoning_tokens = 0;
  for (size_t i = 0; i < reply.choices.size(); ++i) {
    const GeneratedChoice& choice = reply.choices[i];
    const SplitReply split = split_reply(choice.tokens, reply.reasoning_model);
    reasoning_tokens = token_sum(reasoning_tokens, split.reasoning_tokens);
    json message = {
      {"role", "assistant"},
      {"content", split.content},
      {"refusal", nullptr},
    };
    if (split.has_reasoning) message["reasoning_content"] = split.reasoning;
    choices.push_back({
      {"index", i},
      {"message", std::move(message)},
      {"finish_reason", choice.finish_reason},
      {"logprobs", completion_logprobs(reply, choice)},
    });
  }
  return {
    {"id", reply.id},
    {"object", "chat.completion"},
    {"created", unix_now()},
    {"model", reply.model},
    {"choices", std::move(choices)},
    {"usage", usage_chat(reply, reasoning_tokens)},
  };
}

/* OpenAI model object. GET /v1/models lists it and GET /v1/models/{model} returns it. */
json model_entry(const CatalogModel& model, std::time_t created) {
  return {
    {"id", model.id},
    {"object", "model"},
    {"created", created},
    {"owned_by", "amd"},
  };
}

/* Optional boolean field. Missing or null uses fallback. */
bool flag_or(const json& body, const char * key, bool fallback) {
  return body.contains(key) && !body.at(key).is_null() ? flag(body, key) : fallback;
}

/* 404 for an id that is not in the store. */
AdapterResponse not_stored(const std::string& kind, const std::string& id) {
  return api_error(404, "No " + kind + " found with id '" + id + "'.", "invalid_request_error", "", "");
}

/* Response fields that echo the request. Missing request fields take the spec default. */
json response_echo(const json& input) {
  return {
    {"instructions", json_value(input, "instructions", json(nullptr))},
    {"max_output_tokens", json_value(input, "max_output_tokens", json(nullptr))},
    {"metadata", json_value(input, "metadata", json::object())},
    {"parallel_tool_calls", true},
    {"previous_response_id", json_value(input, "previous_response_id", json(nullptr))},
    {"reasoning", {{"effort", nullptr}, {"summary", nullptr}}},
    {"service_tier", "default"},
    {"store", flag_or(input, "store", true)},
    {"temperature", json_value(input, "temperature", 1.0)},
    {"text", json_value(input, "text", json({{"format", {{"type", "text"}}}}))},
    {"tool_choice", "none"},
    {"tools", json::array()},
    {"top_p", json_value(input, "top_p", 1.0)},
    {"truncation", "disabled"},
  };
}

json response_usage(int input_tokens, int cached_tokens, int output_tokens, int reasoning_tokens = 0) {
  return {
    {"input_tokens", input_tokens},
    {"input_tokens_details", {{"cached_tokens", cached_tokens}}},
    {"output_tokens", output_tokens},
    {"output_tokens_details", {{"reasoning_tokens", reasoning_tokens}}},
    {"total_tokens", token_sum(input_tokens, output_tokens)},
  };
}

/* Reasoning output item. The text is in content as reasoning_text, as vLLM returns it. summary stays empty. */
json reasoning_item(const std::string& id, const std::string& text, const std::string& status = "completed") {
  json content = json::array();
  if (status == "completed") content.push_back({{"type", "reasoning_text"}, {"text", text}});
  return {
    {"id", id},
    {"type", "reasoning"},
    {"summary", json::array()},
    {"content", std::move(content)},
    {"status", status},
  };
}

json message_item(const std::string& id, const std::string& text) {
  const json part = {{"type", "output_text"}, {"text", text}, {"annotations", json::array()}};
  return {
    {"id", id},
    {"type", "message"},
    {"status", "completed"},
    {"role", "assistant"},
    {"content", json::array({part})},
  };
}

/* Reasoning item first, when the reply has one, then the message. */
json response_output(const std::string& reasoning_id, const std::string& message_id, const SplitReply& split) {
  json output = json::array();
  if (split.has_reasoning) output.push_back(reasoning_item(reasoning_id, split.reasoning));
  output.push_back(message_item(message_id, split.content));
  return output;
}

/* A Response object. usage is left out when null, as in the spec. */
json response_object(const json& input, const std::string& id, std::time_t created_at, const std::string& status,
                     const std::string& model, const json& output, const std::string& text, const json& usage,
                     bool incomplete) {
  json object = response_echo(input);
  object["id"] = id;
  object["object"] = "response";
  object["created_at"] = created_at;
  object["status"] = status;
  object["model"] = model;
  object["output"] = output;
  object["output_text"] = text;
  object["error"] = nullptr;
  object["incomplete_details"] = incomplete ? json({{"reason", "max_output_tokens"}}) : json(nullptr);
  if (!usage.is_null()) object["usage"] = usage;
  return object;
}

/* Input items of a stored response. A string input is one user message. */
json input_items(const json& input) {
  json messages = json::array();
  if (input.is_string()) {
    messages.push_back({{"role", "user"}, {"content", input}});
  } else if (input.is_array()) {
    messages = input;
  }
  json items = json::array();
  for (const json& message : messages) {
    json content = message.value("content", json::array());
    if (content.is_string()) {
      const json part = {{"type", "input_text"}, {"text", content}};
      content = json::array({part});
    }
    items.push_back({
      {"id", make_id("msg_")},
      {"type", "message"},
      {"status", "completed"},
      {"role", message.value("role", "user")},
      {"content", content},
    });
  }
  return items;
}

/* transcript is the input of this turn. The reply is added, so the next turn can replay it. */
void keep_response(ObjectStore& store, const std::string& id, const json& object, const json& items,
                   std::vector<VartChatMessage> transcript, const std::string& text) {
  transcript.push_back({"assistant", text});
  store.put(id, StoredObject{object, items, std::move(transcript)});
}

} // namespace

AdapterResponse api_error(int status, const std::string& message, const std::string& type,
                          const std::string& param, const std::string& code) {
  json error = {
    {"message", message},
    {"type", type},
    {"param", param.empty() ? json(nullptr) : json(param)},
    {"code", code.empty() ? json(nullptr) : json(code)},
  };
  return json_response({{"error", error}}, status);
}

AdapterResponse anthropic_api_error(int status, const std::string& message) {
  return json_response(anthropic_error_json(status, message), status);
}

ApiParser::ApiParser(AppLogLevel log_level, ModelCatalog& catalog, VartSession& session, size_t queue_size)
  : log_level_(log_level),
    catalog_(catalog),
    worker_(session, catalog, log_level, queue_size),
    responses_store_(std::make_shared<ObjectStore>()),
    chat_store_(std::make_shared<ObjectStore>()) {}

void ApiParser::start(VartWorker::StatusCallback status_callback) {
  worker_.start(std::move(status_callback));
}

AdapterResponse ApiParser::models(const AdapterRequest &) {
  json data = json::array();
  for (const CatalogModel& model : catalog_.models()) {
    data.push_back(model_entry(model, catalog_.created()));
  }
  return json_response({{"object", "list"}, {"data", std::move(data)}});
}

/* API layer. Registered in main.cpp: GET /v1/models/{model} and /models/{model}. */
AdapterResponse ApiParser::model(const AdapterRequest& req) {
  const CatalogModel * entry = catalog_.find(req.path_tail);
  if (!entry) {
    return api_error(404, "The model '" + req.path_tail + "' does not exist", "invalid_request_error", "model",
                     "model_not_found");
  }
  return json_response(model_entry(*entry, catalog_.created()));
}

/* API layer. Registered in main.cpp: POST /v1/chat/completions and /chat/completions.
 * Runs VartSession::complete() on the worker thread. */
AdapterResponse ApiParser::chat(const AdapterRequest& req) {
  try {
    const json body = parse_body(req);
    limit_stop_count(body);
    if (!flag(body, "stream")) {
      GeneratedReply reply;
      AdapterResponse error;
      if (!generate(body, catalog_, worker_, reply, error, log_level_)) return error;
      json object = chat_body(reply);
      if (flag(body, "store")) chat_store_->put(reply.id, StoredObject{object, json(), {}});
      return json_response(object);
    }

    PreparedRequest prepared;
    AdapterResponse error;
    if (!prepare_request(body, catalog_, prepared, error, nullptr, true)) return error;
    const std::string id = make_id("chatcmpl-");
    const bool include_usage = body.contains("stream_options") &&
      json_value(body.at("stream_options"), "include_usage", false);
    auto queue = std::make_shared<SseQueue>();
    auto job = [prepared, id, include_usage, queue](VartSession& session) {
      const auto created = unix_now();
      /* With include_usage every chunk has a usage key: null, then the totals in the last chunk. */
      auto chunk = [&](int index, const json& delta, const json& finish, const json& logprobs = nullptr,
                       const json& usage = nullptr) {
        json value = {
          {"id", id},
          {"object", "chat.completion.chunk"},
          {"created", created},
          {"model", prepared.model},
          {"choices", json::array()},
        };
        if (!delta.is_null() || !finish.is_null()) {
          value["choices"].push_back({
            {"index", index},
            {"delta", delta.is_null() ? json::object() : delta},
            {"finish_reason", finish},
            {"logprobs", logprobs},
          });
        }
        if (include_usage) value["usage"] = usage;
        queue->push(sse_data(value));
      };
      GeneratedReply totals;
      int reasoning_tokens = 0;
      /* The choices stream one after another. Each has its own index. */
      for (int index = 0; index < prepared.n; ++index) {
        bool opened = false;
        auto open = [&]() {
          if (opened) return;
          opened = true;
          chunk(index, {{"role", "assistant"}, {"content", ""}}, nullptr);
        };
        ReasoningSplit split(session.reasoning_model());
        /* Tokens whose text the split still holds keep their logprobs here until that text is sent. */
        json pending = json::array();
        auto take_logprobs = [&]() {
          if (!prepared.request.logprobs || pending.empty()) return json(nullptr);
          json logprobs = chat_logprobs(std::move(pending));
          pending = json::array();
          return logprobs;
        };
        /* logprobs goes on the last chunk of the piece. */
        auto send = [&](const std::string& reasoning, const std::string& content) {
          if (!reasoning.empty()) {
            chunk(index, {{"reasoning_content", reasoning}}, nullptr,
                  content.empty() ? take_logprobs() : json(nullptr));
          }
          if (!content.empty()) chunk(index, {{"content", content}}, nullptr, take_logprobs());
        };
        /* Token callback registered with VartSession::complete for this SSE response. */
        const auto on_token = [&](const GeneratedToken& token) {
          if (queue->cancelled()) return false;
          if (prepared.request.logprobs) pending.push_back(token_logprobs(token, prepared.request.top_logprobs));
          if (!token.text.empty()) open();
          std::string reasoning;
          std::string content;
          split.add(token.text, reasoning, content);
          send(reasoning, content);
          return !queue->cancelled();
        };
        const auto cancelled = [queue]() { return queue->cancelled(); };
        VartRequestOptions options = prepared.request;
        if (options.has_seed) options.seed += static_cast<uint32_t>(index);
        const VartCompletion completion = session.complete(prepared.messages, options, on_token, cancelled);
        VartJobResult failed;
        if (stream_failed(queue, completion, failed)) return failed;
        open();
        std::string reasoning;
        std::string content;
        split.finish(reasoning, content);
        send(reasoning, content);
        reasoning_tokens = token_sum(reasoning_tokens, split.reasoning_tokens());
        chunk(index, json::object(), completion.finish_reason, take_logprobs());
        if (index == 0) {
          totals.prompt_tokens = completion.prompt_tokens;
          totals.cached_tokens = completion.cached_tokens;
        }
        totals.completion_tokens = token_sum(totals.completion_tokens, completion.completion_tokens);
      }
      if (include_usage) chunk(0, nullptr, nullptr, nullptr, usage_chat(totals, reasoning_tokens));
      queue->push("data: [DONE]\n\n");
      return VartJobResult{};
    };
    return open_stream(worker_, prepared, std::move(job), std::move(queue), log_level_);
  } catch (const std::exception&) {
    return exception_response(log_level_);
  }
}

/* API layer. Registered in main.cpp: POST /v1/responses and /responses.
 * Converted to chat messages, then VartSession::complete() on the worker. */
AdapterResponse ApiParser::responses(const AdapterRequest& req) {
  try {
    json input = parse_body(req);
    const bool stream = flag(input, "stream");
    reject_unsupported_responses(input);
    check_common_fields(input);
    const bool store = flag_or(input, "store", true);
    json body = convert_responses_to_chat(input);
    if (!body.contains("model") && input.contains("model")) body["model"] = input.at("model");
    if (input.contains("max_output_tokens")) {
      body.erase("max_tokens");
      body["max_output_tokens"] = input.at("max_output_tokens");
    }

    /* The stored turns come first. VartSession drops system turns and replays only the new user text when the
     * cache does not match, so older assistant turns may not reach the model. */
    const json previous = json_value(input, "previous_response_id", json(nullptr));
    if (!previous.is_null()) {
      if (!previous.is_string()) invalid_type("previous_response_id", previous, "a string");
      StoredObject earlier;
      if (!responses_store_->get(previous.get<std::string>(), earlier)) {
        throw RequestError("Previous response with id '" + previous.get<std::string>() + "' not found.",
                           "previous_response_id", "");
      }
      json merged = json::array();
      for (const VartChatMessage& message : earlier.transcript) {
        merged.push_back({{"role", message.role}, {"content", message.content}});
      }
      for (const json& message : body.at("messages")) merged.push_back(message);
      body["messages"] = merged;
    }
    const std::vector<VartChatMessage> transcript = parse_messages(body, k_responses_input.name, false);
    const json items = input_items(input.at("input"));
    const std::string response_id = make_id("resp_");
    const std::string reasoning_id = make_id("rs_");
    const std::string message_id = make_id("msg_");
    const std::time_t created_at = unix_now();

    if (!stream) {
      GeneratedReply reply;
      AdapterResponse error;
      if (!generate(body, catalog_, worker_, reply, error, log_level_, true, k_responses_input)) {
        return error;
      }
      const GeneratedChoice& choice = reply.choices.at(0);
      const SplitReply split = split_reply(choice.tokens, reply.reasoning_model);
      const bool incomplete = choice.finish_reason == "length";
      const json object = response_object(
        input, response_id, created_at, incomplete ? "incomplete" : "completed", reply.model,
        response_output(reasoning_id, message_id, split), split.content,
        response_usage(reply.prompt_tokens, reply.cached_tokens, reply.completion_tokens, split.reasoning_tokens),
        incomplete);
      if (store) keep_response(*responses_store_, response_id, object, items, transcript, split.content);
      return json_response(object);
    }

    PreparedRequest prepared;
    AdapterResponse error;
    if (!prepare_request(body, catalog_, prepared, error, nullptr, true, false, k_responses_input)) return error;
    prepared.error_style = ErrorStyle::Responses;
    auto queue = std::make_shared<SseQueue>();
    auto response_store = responses_store_;
    auto job = [prepared, input, items, transcript, store, response_store, response_id, reasoning_id, message_id,
                created_at, queue](VartSession& session) {
      int& sequence = *prepared.sequence;
      sequence = 1;
      auto push = [&](const std::string& type, json event) {
        event["type"] = type;
        event["sequence_number"] = next_sequence(sequence);
        queue->push("event: " + type + "\n" + sse_data(event));
      };
      bool opened = false;
      auto open = [&]() {
        if (opened) return;
        opened = true;
        const json created = response_object(input, response_id, created_at, "in_progress", prepared.model,
                                             json::array(), "", nullptr, false);
        queue->push("event: response.created\n" + sse_data({
          {"type", "response.created"}, {"sequence_number", 0}, {"response", created}}));
        push("response.in_progress", {{"response", created}});
      };
      /* The reasoning item, when there is one, is output 0 and the message follows it. */
      ReasoningSplit split(session.reasoning_model());
      SplitReply text;
      bool reasoning_open = false;
      bool reasoning_done = false;
      bool message_open = false;
      auto message_index = [&]() { return reasoning_open ? 1 : 0; };
      auto open_reasoning = [&]() {
        if (reasoning_open) return;
        reasoning_open = true;
        push("response.output_item.added", {
          {"output_index", 0}, {"item", reasoning_item(reasoning_id, "", "in_progress")},
        });
        push("response.content_part.added", {
          {"item_id", reasoning_id}, {"output_index", 0}, {"content_index", 0},
          {"part", {{"type", "reasoning_text"}, {"text", ""}}},
        });
      };
      auto close_reasoning = [&]() {
        if (!reasoning_open || reasoning_done) return;
        reasoning_done = true;
        const json item = reasoning_item(reasoning_id, text.reasoning);
        push("response.reasoning_text.done", {
          {"item_id", reasoning_id}, {"output_index", 0}, {"content_index", 0}, {"text", text.reasoning},
        });
        push("response.content_part.done", {
          {"item_id", reasoning_id}, {"output_index", 0}, {"content_index", 0}, {"part", item.at("content").at(0)},
        });
        push("response.output_item.done", {{"output_index", 0}, {"item", item}});
      };
      auto open_message = [&]() {
        if (message_open) return;
        if (split.has_reasoning()) open_reasoning();
        close_reasoning();
        message_open = true;
        push("response.output_item.added", {
          {"output_index", message_index()},
          {"item", {
            {"id", message_id}, {"type", "message"}, {"status", "in_progress"},
            {"role", "assistant"}, {"content", json::array()},
          }},
        });
        push("response.content_part.added", {
          {"item_id", message_id}, {"output_index", message_index()}, {"content_index", 0},
          {"part", {{"type", "output_text"}, {"text", ""}, {"annotations", json::array()}}},
        });
      };
      auto send = [&](const std::string& reasoning, const std::string& content) {
        if (!reasoning.empty()) {
          open_reasoning();
          text.reasoning += reasoning;
          push("response.reasoning_text.delta", {
            {"item_id", reasoning_id}, {"output_index", 0}, {"content_index", 0}, {"delta", reasoning},
          });
        }
        if (!content.empty()) {
          open_message();
          text.content += content;
          push("response.output_text.delta", {
            {"item_id", message_id}, {"output_index", message_index()}, {"content_index", 0},
            {"delta", content}, {"logprobs", json::array()},
          });
        }
      };
      /* Token callback registered with VartSession::complete for this SSE response. */
      const auto on_token = [&](const GeneratedToken& token) {
        if (queue->cancelled()) return false;
        if (!token.text.empty()) open();
        std::string reasoning;
        std::string content;
        split.add(token.text, reasoning, content);
        send(reasoning, content);
        return !queue->cancelled();
      };
      const auto cancelled = [queue]() { return queue->cancelled(); };
      const VartCompletion completion =
        session.complete(prepared.messages, prepared.request, on_token, cancelled);
      VartJobResult failed;
      if (stream_failed(queue, completion, failed)) return failed;
      open();
      std::string reasoning;
      std::string content;
      split.finish(reasoning, content);
      send(reasoning, content);
      open_message();
      text.has_reasoning = split.has_reasoning();
      text.reasoning_tokens = split.reasoning_tokens();
      const bool incomplete = completion.finish_reason == "length";
      const json item = message_item(message_id, text.content);
      push("response.output_text.done", {
        {"item_id", message_id}, {"output_index", message_index()}, {"content_index", 0},
        {"text", text.content}, {"logprobs", json::array()},
      });
      push("response.content_part.done", {
        {"item_id", message_id}, {"output_index", message_index()}, {"content_index", 0},
        {"part", item.at("content").at(0)},
      });
      push("response.output_item.done", {{"output_index", message_index()}, {"item", item}});
      const json response = response_object(
        input, response_id, created_at, incomplete ? "incomplete" : "completed", prepared.model,
        response_output(reasoning_id, message_id, text), text.content,
        response_usage(completion.prompt_tokens, completion.cached_tokens, completion.completion_tokens,
                       text.reasoning_tokens),
        incomplete);
      if (store) keep_response(*response_store, response_id, response, items, transcript, text.content);
      const std::string event = incomplete ? "response.incomplete" : "response.completed";
      queue->push("event: " + event + "\n" + sse_data({
        {"type", event},
        {"sequence_number", next_sequence(sequence)},
        {"response", response},
      }));
      return VartJobResult{};
    };
    return open_stream(worker_, prepared, std::move(job), std::move(queue), log_level_);
  } catch (const std::exception&) {
    return exception_response(log_level_);
  }
}

/* GET /v1/responses/{id} and GET /v1/responses/{id}/input_items. */
AdapterResponse ApiParser::stored_response(const AdapterRequest& req) {
  const std::string& tail = req.path_tail;
  const size_t slash = tail.find('/');
  const std::string id = tail.substr(0, slash);
  StoredObject item;
  const bool items_route = slash != std::string::npos && tail.substr(slash) == "/input_items";
  if (!responses_store_->get(id, item) || (slash != std::string::npos && !items_route)) {
    return not_stored("response", tail);
  }
  if (slash == std::string::npos) return json_response(item.object);
  const json& items = item.items;
  return json_response({
    {"object", "list"},
    {"data", items},
    {"first_id", items.empty() ? json(nullptr) : items.front().at("id")},
    {"last_id", items.empty() ? json(nullptr) : items.back().at("id")},
    {"has_more", false},
  });
}

/* DELETE /v1/responses/{id}. */
AdapterResponse ApiParser::delete_response(const AdapterRequest& req) {
  if (!responses_store_->erase(req.path_tail)) return not_stored("response", req.path_tail);
  return json_response({{"id", req.path_tail}, {"object", "response"}, {"deleted", true}});
}

/* GET /v1/chat/completions/{id}. */
AdapterResponse ApiParser::stored_chat(const AdapterRequest& req) {
  StoredObject item;
  if (!chat_store_->get(req.path_tail, item)) return not_stored("chat completion", req.path_tail);
  return json_response(item.object);
}

/* DELETE /v1/chat/completions/{id}. */
AdapterResponse ApiParser::delete_chat(const AdapterRequest& req) {
  if (!chat_store_->erase(req.path_tail)) return not_stored("chat completion", req.path_tail);
  return json_response({{"object", "chat.completion.deleted"}, {"id", req.path_tail}, {"deleted", true}});
}

/* GET /v1/chat/completions. Stored completions only; the list is newest first. */
AdapterResponse ApiParser::list_chats(const AdapterRequest &) {
  const json data = chat_store_->objects();
  return json_response({
    {"object", "list"},
    {"data", data},
    {"first_id", data.empty() ? json(nullptr) : data.front().at("id")},
    {"last_id", data.empty() ? json(nullptr) : data.back().at("id")},
    {"has_more", false},
  });
}

/* API layer. Registered in main.cpp: POST /v1/messages and /messages.
 * Converted to chat messages, then VartSession::complete() on the worker. */
AdapterResponse ApiParser::messages(const AdapterRequest& req) {
  return anthropic_errors(messages_impl(req));
}

AdapterResponse ApiParser::messages_impl(const AdapterRequest& req) {
  try {
    const json input = parse_body(req);
    const bool stream = flag(input, "stream");
    reject_unsupported_anthropic(input);
    json body = convert_anthropic_to_chat(input);
    if (input.contains("model")) body["model"] = input.at("model");
    if (!stream) {
      GeneratedReply reply;
      AdapterResponse error;
      if (!generate(body, catalog_, worker_, reply, error, log_level_, true, k_anthropic_input)) {
        return error;
      }
      const GeneratedChoice& choice = reply.choices.at(0);
      const std::string id = make_id("msg_");
      const std::string stop_reason = choice.finish_reason == "length" ? "max_tokens" : "end_turn";
      /* thinking is disabled, so the reasoning is not returned. */
      const SplitReply split = split_reply(choice.tokens, reply.reasoning_model);
      return json_response({
        {"id", id},
        {"type", "message"},
        {"role", "assistant"},
        {"model", reply.model},
        {"content", json::array({{{"type", "text"}, {"text", split.content}}})},
        {"stop_reason", stop_reason},
        {"stop_sequence", nullptr},
        {"usage", {
          {"input_tokens", reply.prompt_tokens},
          {"output_tokens", reply.completion_tokens},
        }},
      });
    }

    PreparedRequest prepared;
    AdapterResponse error;
    if (!prepare_request(body, catalog_, prepared, error, nullptr, true, false, k_anthropic_input)) return error;
    prepared.error_style = ErrorStyle::Anthropic;
    const std::string id = make_id("msg_");
    auto queue = std::make_shared<SseQueue>();
    auto job = [prepared, id, queue](VartSession& session) {
      int prompt_tokens = 0;
      if (!session.count_tokens(prepared.messages, prompt_tokens)) prompt_tokens = 0;
      bool opened = false;
      auto open = [&]() {
        if (opened) return;
        opened = true;
        queue->push("event: message_start\n" + sse_data({
          {"type", "message_start"},
          {"message", {
            {"id", id}, {"type", "message"}, {"role", "assistant"},
            {"model", prepared.model}, {"content", json::array()},
            {"stop_reason", nullptr}, {"stop_sequence", nullptr},
            {"usage", {{"input_tokens", prompt_tokens}, {"output_tokens", 0}}},
          }},
        }));
        queue->push("event: content_block_start\n" + sse_data({
          {"type", "content_block_start"}, {"index", 0},
          {"content_block", {{"type", "text"}, {"text", ""}}},
        }));
      };
      /* thinking is disabled, so only the answer is sent. */
      ReasoningSplit split(session.reasoning_model());
      auto send = [&](const std::string& content) {
        if (content.empty()) return;
        queue->push("event: content_block_delta\n" + sse_data({
          {"type", "content_block_delta"}, {"index", 0},
          {"delta", {{"type", "text_delta"}, {"text", content}}},
        }));
      };
      /* Token callback registered with VartSession::complete for this SSE response. */
      const auto on_token = [&](const GeneratedToken& token) {
        if (queue->cancelled()) return false;
        if (!token.text.empty()) open();
        std::string reasoning;
        std::string content;
        split.add(token.text, reasoning, content);
        send(content);
        return !queue->cancelled();
      };
      const auto cancelled = [queue]() { return queue->cancelled(); };
      const VartCompletion completion =
        session.complete(prepared.messages, prepared.request, on_token, cancelled);
      VartJobResult failed;
      if (stream_failed(queue, completion, failed)) return failed;
      open();
      std::string reasoning;
      std::string content;
      split.finish(reasoning, content);
      send(content);
      const std::string stop_reason = completion.finish_reason == "length" ? "max_tokens" : "end_turn";
      queue->push("event: content_block_stop\n" + sse_data({
        {"type", "content_block_stop"}, {"index", 0}}));
      queue->push("event: message_delta\n" + sse_data({
        {"type", "message_delta"},
        {"delta", {{"stop_reason", stop_reason}, {"stop_sequence", nullptr}}},
        {"usage", {{"output_tokens", completion.completion_tokens}}},
      }));
      queue->push("event: message_stop\n" + sse_data({{"type", "message_stop"}}));
      return VartJobResult{};
    };
    return open_stream(worker_, prepared, std::move(job), std::move(queue), log_level_);
  } catch (const std::exception&) {
    return exception_response(log_level_);
  }
}

AdapterResponse ApiParser::count_tokens(const AdapterRequest& req) {
  return anthropic_errors(count_tokens_impl(req));
}

AdapterResponse ApiParser::count_tokens_impl(const AdapterRequest& req) {
  try {
    const json input = parse_body(req);
    reject_unsupported_anthropic(input);
    json body = convert_anthropic_to_chat(input);
    if (input.contains("model")) body["model"] = input.at("model");
    reject_unsupported_request(body, false);
    const std::vector<VartChatMessage> messages =
      parse_messages(body, k_anthropic_input.name, k_anthropic_input.indexed);
    const std::string model = requested_model(body);
    const CatalogModel * config = catalog_.find(model);
    if (!config) return model_not_found(model);
    int tokens = 0;
    bool accepted = false;
    /* Job registered on the worker. Calls VartSession::count_tokens. */
    const VartJobResult result = worker_.run(config->id, [&](VartSession& session) {
      if (!session.count_tokens(messages, tokens)) {
        return VartJobResult{false, "Failed to count tokens"};
      }
      return VartJobResult{};
    }, accepted);
    if (!accepted) {
      log_job_failure(log_level_, ERROR_TYPE_UNAVAILABLE, result.error);
      return error_response(result.error, ERROR_TYPE_UNAVAILABLE);
    }
    if (!result.ok) {
      log_job_failure(log_level_, ERROR_TYPE_SERVER, result.error);
      return error_response(result.error, ERROR_TYPE_SERVER);
    }
    return json_response({{"input_tokens", tokens}});
  } catch (const std::exception&) {
    return exception_response(log_level_);
  }
}

namespace {

/* Completions prompt. A string or a list of strings is text. A list of integers is one token-id prompt,
 * and a list of integer lists is one token-id prompt each. Null is the spec default. */
std::vector<PromptInput> parse_prompts(const json& body) {
  if (!body.contains("prompt")) missing_param("prompt");
  const json& value = body.at("prompt");
  if (value.is_null()) return {PromptInput{"<|endoftext|>", {}, false}};
  if (value.is_string()) return {PromptInput{value.get<std::string>(), {}, false}};
  if (!value.is_array()) {
    invalid_type("prompt", value, "a string, an array of strings, an array of tokens, or an array of token arrays");
  }
  if (value.empty()) {
    throw RequestError("Invalid 'prompt': empty array. Expected an array with minimum length 1, but got an empty "
                       "array instead.", "prompt", "empty_array");
  }
  const auto token_ids = [](const json& array, const std::string& param) {
    PromptInput input;
    input.from_ids = true;
    for (size_t i = 0; i < array.size(); ++i) {
      if (!array.at(i).is_number_integer()) invalid_type(param + "[" + std::to_string(i) + "]", array.at(i), "an integer");
      input.ids.push_back(array.at(i).get<int64_t>());
    }
    return input;
  };
  if (value.at(0).is_number()) return {token_ids(value, "prompt")};
  std::vector<PromptInput> prompts;
  for (size_t i = 0; i < value.size(); ++i) {
    const json& item = value.at(i);
    const std::string param = "prompt[" + std::to_string(i) + "]";
    if (item.is_string()) {
      prompts.push_back(PromptInput{item.get<std::string>(), {}, false});
    } else if (item.is_array()) {
      prompts.push_back(token_ids(item, param));
    } else {
      invalid_type(param, item, "a string or an array of tokens");
    }
  }
  return prompts;
}

/* One text_completion chunk holding one choice. */
json text_choice(int index, const std::string& text, const json& logprobs, const json& finish) {
  json choice = {{"text", text}, {"index", index}, {"logprobs", logprobs}, {"finish_reason", finish}};
  return json::array({choice});
}

/* Streams one completions request. Each choice runs in turn, as in the chat stream. */
VartWorker::Job completion_stream_job(const PreparedRequest& prepared, const std::string& id, bool include_usage,
                                      const std::shared_ptr<SseQueue>& queue) {
  return [prepared, id, include_usage, queue](VartSession& session) {
    const auto created = unix_now();
    const auto chunk = [&](const json& choices, const json& usage = nullptr) {
      json value = {
        {"id", id}, {"object", "text_completion"}, {"created", created},
        {"model", prepared.model}, {"choices", choices},
      };
      if (include_usage) value["usage"] = usage;
      queue->push(sse_data(value));
    };
    std::vector<std::string> texts;
    if (!plain_prompts(session, prepared, texts)) return VartJobResult{false, "Failed to decode the prompt tokens"};
    const std::string& text = texts.at(0);
    int prompt_tokens = 0;
    int cached_tokens = 0;
    int completion_tokens = 0;
    if (prepared.request.max_tokens == 0) {
      if (!session.count_text_tokens(text, prompt_tokens)) return VartJobResult{false, "Failed to count tokens"};
      for (int index = 0; index < prepared.n; ++index) {
        if (prepared.echo) chunk(text_choice(index, text, nullptr, nullptr));
        chunk(text_choice(index, "", nullptr, "length"));
      }
    } else {
      for (int index = 0; index < prepared.n; ++index) {
        if (prepared.echo) chunk(text_choice(index, text, nullptr, nullptr));
        VartRequestOptions options = prepared.request;
        if (options.has_seed) options.seed += static_cast<uint32_t>(index);
        const auto on_token = [&](const GeneratedToken& token) {
          if (queue->cancelled()) return false;
          if (!token.text.empty()) {
            const json logprobs = prepared.request.logprobs ? legacy_logprobs_of({token}) : json(nullptr);
            chunk(text_choice(index, token.text, logprobs, nullptr));
          }
          return !queue->cancelled();
        };
        const auto cancelled = [queue]() { return queue->cancelled(); };
        const VartCompletion completion = session.complete_raw(text, options, on_token, cancelled);
        VartJobResult failed;
        if (stream_failed(queue, completion, failed)) return failed;
        if (index == 0) {
          prompt_tokens = completion.prompt_tokens;
          cached_tokens = completion.cached_tokens;
        }
        completion_tokens = token_sum(completion_tokens, completion.completion_tokens);
        chunk(text_choice(index, "", nullptr, completion.finish_reason));
      }
    }
    if (include_usage) {
      GeneratedReply totals;
      totals.prompt_tokens = prompt_tokens;
      totals.cached_tokens = cached_tokens;
      totals.completion_tokens = completion_tokens;
      chunk(json::array(), usage_chat(totals));
    }
    queue->push("data: [DONE]\n\n");
    return VartJobResult{};
  };
}

}  // namespace

/* API layer. Registered in main.cpp: POST /v1/completions and /completions.
 * Each prompt runs as plain text, with no chat template, on the worker. */
AdapterResponse ApiParser::completions(const AdapterRequest& req) {
  try {
    json body = parse_body(req);
    limit_stop_count(body);
    const std::vector<PromptInput> prompts = parse_prompts(body);
    if (body.contains("suffix") && !body.at("suffix").is_null()) unsupported_param("suffix");
    const bool stream = flag(body, "stream");
    if (stream && prompts.size() > 1) {
      unsupported_value("prompt", body.at("prompt"), "Only one prompt is supported when 'stream' is true.");
    }
    PreparedRequest prepared;
    AdapterResponse error;
    if (!prepare_request(body, catalog_, prepared, error, &prompts, true, true)) return error;
    prepared.echo = flag(body, "echo");
    int64_t best_of = 1;
    if (integer_in_range(body, "best_of", 0, 20, best_of) && best_of > 1) {
      if (best_of <= prepared.n) {
        throw RequestError("Invalid 'best_of': must be greater than 'n'.", "best_of", "invalid_value");
      }
      if (stream) {
        throw RequestError("Invalid 'best_of': streaming is not supported with 'best_of'.", "best_of",
                           "invalid_value");
      }
      prepared.best_of = static_cast<int>(best_of);
    }

    if (stream) {
      const std::string id = make_id("cmpl-");
      const bool include_usage = body.contains("stream_options") &&
        json_value(body.at("stream_options"), "include_usage", false);
      auto queue = std::make_shared<SseQueue>();
      auto job = completion_stream_job(prepared, id, include_usage, queue);
      return open_stream(worker_, prepared, std::move(job), std::move(queue), log_level_);
    }

    GeneratedReply reply;
    if (!generate_prepared(prepared, worker_, reply, error, log_level_)) return error;
    json choices = json::array();
    for (size_t i = 0; i < reply.choices.size(); ++i) {
      const GeneratedChoice& choice = reply.choices[i];
      choices.push_back({
        {"text", choice.text}, {"index", i},
        {"logprobs", legacy_completion_logprobs(reply, choice)}, {"finish_reason", choice.finish_reason},
      });
    }
    return json_response({
      {"id", make_id("cmpl-")},
      {"object", "text_completion"},
      {"created", unix_now()},
      {"model", reply.model},
      {"choices", std::move(choices)},
      {"usage", usage_chat(reply)},
    });
  } catch (const std::exception&) {
    return exception_response(log_level_);
  }
}

AdapterResponse ApiParser::unsupported(const AdapterRequest &) {
  return error_response("This endpoint requires a model capability not provided by vart_llm");
}
