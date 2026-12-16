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
 * @file http_adapter.cpp
 * @brief HTTP adapter in front of the cpp-httplib copy from llama.cpp.
 */

#include "http_adapter.hpp"

#include "api_parser.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <sstream>
#include <utility>

#if VART_LLM_HTTP_TRACE
#include <nlohmann/json.hpp>
#endif

#include "httplib.h"

constexpr int k_stream_poll_ms = 200;

thread_local int64_t g_socket_read_ns = 0;

int64_t steady_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void clear_socket_read() { g_socket_read_ns = 0; }

/* Headers are parsed. httplib reads the POST body after pre_routing returns. */
void note_socket_read() { g_socket_read_ns = steady_ns(); }

void log_socket_time(AppLogLevel log_level, int64_t start_ns) {
  if (start_ns <= 0) return;
  clear_socket_read();
  const double seconds = static_cast<double>(steady_ns() - start_ns) / 1.0e9;
  APP_LOG(AppLogLevel::TIME, log_level,
          "server %.3f s: from the request headers received until the response is written to the socket",
          seconds);
}

void SseQueue::push(std::string chunk) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    chunks_.push_back(std::move(chunk));
    started_ = true;
  }
  cv_.notify_one();
}

void SseQueue::finish() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    finished_ = true;
  }
  cv_.notify_all();
}

void SseQueue::cancel() {
  cancelled_.store(true);
  cv_.notify_all();
}

bool SseQueue::cancelled() const { return cancelled_.load(); }

bool SseQueue::finished() const {
  std::lock_guard<std::mutex> lock(mu_);
  return finished_;
}

bool SseQueue::started() const {
  std::lock_guard<std::mutex> lock(mu_);
  return started_;
}

bool SseQueue::wait_first() {
  std::unique_lock<std::mutex> lock(mu_);
  cv_.wait(lock, [this] { return finished_ || !chunks_.empty(); });
  return !chunks_.empty();
}

SseQueue::Pop SseQueue::pop(std::string& chunk) {
  std::unique_lock<std::mutex> lock(mu_);
  const bool ready = cv_.wait_for(lock, std::chrono::milliseconds(k_stream_poll_ms), [this] {
    return finished_ || !chunks_.empty();
  });
  if (!chunks_.empty()) {
    chunk = std::move(chunks_.front());
    chunks_.pop_front();
    return Pop::Chunk;
  }
  return (ready || finished_) ? Pop::Done : Pop::Wait;
}

void SseQueue::note_written(const std::string& chunk) {
  std::lock_guard<std::mutex> lock(mu_);
  written_ += chunk;
}

std::string SseQueue::written() const {
  std::lock_guard<std::mutex> lock(mu_);
  return written_;
}

namespace {
constexpr size_t k_max_body_bytes = 8 * 1024 * 1024;
constexpr size_t k_http_threads = 6;
#if VART_LLM_HTTP_TRACE
constexpr const char* k_http_trace_path = "/tmp/vart_llm_http_trace.log";
#endif

char ascii_lower(unsigned char ch) {
  if (ch >= 'A' && ch <= 'Z') return static_cast<char>(ch - 'A' + 'a');
  return static_cast<char>(ch);
}

std::string lower_copy(std::string value) {
  for (char& ch : value) ch = ascii_lower(static_cast<unsigned char>(ch));
  return value;
}

std::string json_escape(const std::string& text) {
  std::string out;
  out.reserve(text.size());
  for (unsigned char ch : text) {
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      default:
        if (ch < 0x20) {
          char escaped[8];
          const int wrote = std::snprintf(escaped, sizeof(escaped), "\\u%04x", ch);
          if (wrote > 0 && static_cast<size_t>(wrote) < sizeof(escaped)) out += escaped;
        } else {
          out += static_cast<char>(ch);
        }
        break;
    }
  }
  return out;
}

/* Compare every byte so the time does not show how much of the key matched. */
bool key_matches(const std::string& given, const std::string& expected) {
  unsigned char diff = given.size() != expected.size() ? 1 : 0;
  const size_t count = std::min(given.size(), expected.size());
  for (size_t i = 0; i < count; ++i) {
    const auto left = static_cast<unsigned char>(given[i]);
    const auto right = static_cast<unsigned char>(expected[i]);
    diff = static_cast<unsigned char>(diff | (left ^ right));
  }
  return diff == 0;
}

/* The key from Authorization or X-Api-Key. Empty when no key is sent. */
std::string request_key(const httplib::Request& request) {
  std::string given = request.get_header_value("Authorization");
  if (given.empty()) given = request.get_header_value("X-Api-Key");

  /* The auth scheme name is case-insensitive (RFC 7235). httplib trims the space after a bare "Bearer". */
  static const std::string prefix = "bearer ";
  std::string scheme = given.substr(0, prefix.size());
  for (char& ch : scheme) ch = ascii_lower(static_cast<unsigned char>(ch));
  if (scheme == prefix) return given.substr(prefix.size());
  if (scheme == "bearer") return "";
  return given;
}

/* The /v1/messages routes answer with Anthropic error objects. */
bool is_anthropic_path(const std::string& path) {
  for (const char * root : {"/v1/messages", "/messages"}) {
    const std::string prefix = root;
    if (path == prefix || path.rfind(prefix + "/", 0) == 0) return true;
  }
  return false;
}

/* Rule copied from llama.cpp tools/server/server-http.cpp middleware_validate_api_key. */
bool api_key_valid(const httplib::Request& request, const std::vector<std::string>& keys) {
  if (keys.empty() || request.path == "/health" || request.path == "/v1/health") return true;

  const std::string given = request_key(request);
  unsigned valid = 0;
  for (const std::string& key : keys) valid |= key_matches(given, key) ? 1u : 0u;
  return valid != 0;
}

AdapterRequest make_request(const httplib::Request& source, const std::string& method) {
  AdapterRequest request;
  request.method = method;
  request.path = source.path;
  request.version = source.version;
  request.body = source.body;

  const size_t query = source.target.find('?');
  if (query != std::string::npos) request.query = source.target.substr(query + 1);
  for (const auto& header : source.headers) {
    request.headers[lower_copy(header.first)] = header.second;
  }
  return request;
}

std::string response_text(const AdapterResponse& response) {
  if (!response.event_stream) return response.body;
  std::string text;
  for (const std::string& event : response.events) text += event;
  return text;
}

#if VART_LLM_HTTP_TRACE
std::string pretty_json_text(const std::string& text) {
  const auto begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) return text;
  const char first = text[begin];
  if (first != '{' && first != '[') return text;
  try {
    return nlohmann::ordered_json::parse(text).dump(2);
  } catch (const std::exception&) {
    return text;
  }
}

std::string pretty_payload(const std::string& body) {
  const auto begin = body.find_first_not_of(" \t\r\n");
  if (begin != std::string::npos && (body[begin] == '{' || body[begin] == '[')) {
    return pretty_json_text(body);
  }

  std::string out;
  size_t i = 0;
  while (i < body.size()) {
    const size_t end = body.find('\n', i);
    const size_t line_end = end == std::string::npos ? body.size() : end;
    std::string line = body.substr(i, line_end - i);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    static const std::string prefix = "data:";
    if (line.compare(0, prefix.size(), prefix) == 0) {
      std::string rest = line.substr(prefix.size());
      if (!rest.empty() && rest.front() == ' ') rest.erase(rest.begin());
      const std::string pretty = pretty_json_text(rest);
      if (pretty.find('\n') != std::string::npos) {
        out += "data:\n";
        out += pretty;
        out += '\n';
      } else {
        out += line;
        out += '\n';
      }
    } else if (!line.empty()) {
      out += line;
      out += '\n';
    }
    if (end == std::string::npos) break;
    i = end + 1;
  }
  return out;
}

bool secret_header(const std::string& name) {
  std::string lower(name.size(), '\0');
  for (size_t i = 0; i < name.size(); ++i) {
    lower[i] = ascii_lower(static_cast<unsigned char>(name[i]));
  }
  return lower == "authorization" || lower == "x-api-key" || lower == "proxy-authorization";
}

void append_http_trace(const httplib::Request& request, const httplib::Response& response) {
  std::ostringstream out;
  out << "--> " << request.method << " " << request.target;
  if (!request.version.empty()) out << " " << request.version;
  out << "\n";
  for (const auto& header : request.headers) {
    out << header.first << ": " << (secret_header(header.first) ? "XXXXX" : header.second) << "\n";
  }
  if (!request.body.empty()) out << "\n" << pretty_payload(request.body) << "\n";

  out << "\n<-- " << response.version << " " << response.status << " "
      << httplib::status_message(response.status) << "\n";
  for (const auto& header : response.headers) {
    out << header.first << ": " << header.second << "\n";
  }
  const std::string* streamed = response.user_data.get<std::string>("http-trace-body");
  const std::string& body = (streamed != nullptr && !streamed->empty()) ? *streamed : response.body;
  if (!body.empty()) out << "\n" << pretty_payload(body) << "\n";
  out << "\n";

  std::lock_guard<std::mutex> lock(g_log_mutex);
  std::ofstream file(k_http_trace_path, std::ios::app);
  if (file) file << out.str();
}
#endif

void append_stream_trace(const std::string& body) {
#if VART_LLM_HTTP_TRACE
  std::lock_guard<std::mutex> lock(g_log_mutex);
  std::ofstream file(k_http_trace_path, std::ios::app);
  if (file) file << pretty_payload(body) << "\n";
#else
  (void)body;
#endif
}

void write_response(AdapterResponse response, httplib::Response& target, AppLogLevel log_level, bool http_trace) {
  target.status = response.status;
  if (response.live) {
    struct LiveState {
      std::shared_ptr<SseQueue> queue;
      AppLogLevel log_level;
      bool http_trace;
      std::atomic<bool> reported{false};
    };
    auto state = std::make_shared<LiveState>();
    state->queue = std::move(response.live);
    state->log_level = log_level;
    state->http_trace = http_trace;
    const int64_t start_ns = g_socket_read_ns;
    auto report = [state](bool closed) {
      if (state->reported.exchange(true)) return;
      if (closed) APP_LOG(AppLogLevel::WARNING, state->log_level, "client closed the stream");
      const std::string body = state->queue->written();
      if (body.empty()) return;
      APP_LOG(AppLogLevel::DEBUG, state->log_level, "response body: %s", body.c_str());
      if (state->http_trace) append_stream_trace(body);
    };

    target.set_header("Cache-Control", "no-cache");
    target.set_header("X-Accel-Buffering", "no");
    target.set_chunked_content_provider(
        "text/event-stream; charset=utf-8",
        [state, report, start_ns](size_t, httplib::DataSink& sink) {
          std::string chunk;
          switch (state->queue->pop(chunk)) {
            case SseQueue::Pop::Wait:
              if (sink.is_writable()) return true;
              state->queue->cancel();
              report(true);
              log_socket_time(state->log_level, start_ns);
              return false;
            case SseQueue::Pop::Done:
              report(false);
              sink.done();
              log_socket_time(state->log_level, start_ns);
              return false;
            case SseQueue::Pop::Chunk:
              break;
          }
          if (!chunk.empty() && !sink.write(chunk.data(), chunk.size())) {
            state->queue->cancel();
            report(true);
            log_socket_time(state->log_level, start_ns);
            return false;
          }
          state->queue->note_written(chunk);
          return true;
        },
        [state, report](bool) {
          if (state->queue->finished()) return;
          state->queue->cancel();
          report(true);
        });
    return;
  }

  if (!response.event_stream) {
    if (response.body.empty()) {
      target.set_content("", response.content_type);
      log_socket_time(log_level, g_socket_read_ns);
      return;
    }
    const int64_t start_ns = g_socket_read_ns;
    auto body = std::make_shared<std::string>(std::move(response.body));
    target.set_content_provider(
        body->size(), response.content_type,
        [body, start_ns, log_level](size_t offset, size_t length, httplib::DataSink& sink) {
          if (offset > body->size()) return false;
          const size_t n = std::min(length, body->size() - offset);
          const bool wrote = n == 0 || sink.write(body->data() + offset, n);
          if (!wrote || offset + n >= body->size()) log_socket_time(log_level, start_ns);
          return wrote;
        });
    return;
  }

  struct StreamState {
    std::vector<std::string> chunks;
    size_t index = 0;
  };

  std::string trace_body;
  for (const std::string& event : response.events) trace_body += event;
  target.user_data.set("http-trace-body", std::move(trace_body));
  target.set_header("Cache-Control", "no-cache");
  target.set_header("X-Accel-Buffering", "no");
  auto state = std::make_shared<StreamState>();
  state->chunks = std::move(response.events);
  const int64_t start_ns = g_socket_read_ns;
  target.set_chunked_content_provider(
      "text/event-stream; charset=utf-8",
      [state = std::move(state), log_level, start_ns](size_t, httplib::DataSink& sink) {
        if (state->index >= state->chunks.size()) {
          sink.done();
          log_socket_time(log_level, start_ns);
          return false;
        }
        const std::string& chunk = state->chunks[state->index++];
        if (!chunk.empty() && !sink.write(chunk.data(), chunk.size())) {
          APP_LOG(AppLogLevel::WARNING, log_level, "client closed the stream");
          log_socket_time(log_level, start_ns);
          return false;
        }
        const bool has_next = state->index < state->chunks.size();
        if (!has_next) {
          sink.done();
          log_socket_time(log_level, start_ns);
        }
        return has_next;
      });
}
}  // namespace

class HttpAdapter::Impl {
 public:
  httplib::Server http;
};

HttpAdapter::HttpAdapter(int port, AppLogLevel log_level)
    : impl(new Impl()),
      port(port),
      log_level(log_level),
      http_trace(false),
      busy(false),
      ready(false),
      loading(false) {}

HttpAdapter::~HttpAdapter() = default;

void HttpAdapter::set_ready(const std::string& model) {
  std::lock_guard<std::mutex> lock(status_mu);
  busy = false;
  ready = true;
  loading = false;
  model_name = model;
  loading_model_name.clear();
  last_error.clear();
}

void HttpAdapter::set_loading(const std::string& model) {
  std::lock_guard<std::mutex> lock(status_mu);
  busy = false;
  ready = false;
  loading = true;
  loading_model_name = model;
  last_error.clear();
}

void HttpAdapter::set_busy(const std::string& model) {
  std::lock_guard<std::mutex> lock(status_mu);
  ready = true;
  loading = false;
  model_name = model;
  loading_model_name.clear();
  busy = true;
  started = std::chrono::steady_clock::now();
}

void HttpAdapter::set_load_failed(const std::string& error) {
  std::lock_guard<std::mutex> lock(status_mu);
  busy = false;
  ready = false;
  loading = false;
  model_name.clear();
  loading_model_name.clear();
  last_error = error;
}

void HttpAdapter::add_route(const std::string& method, const std::string& path, Handler handler) {
  routes[method + " " + path] = std::move(handler);
}

void HttpAdapter::add_prefix_route(const std::string& method, const std::string& prefix, Handler handler) {
  prefix_routes[method + " " + prefix] = std::move(handler);
}

void HttpAdapter::set_http_trace(bool enabled) {
#if VART_LLM_HTTP_TRACE
  http_trace = enabled;
  if (enabled) {
    APP_LOG(AppLogLevel::INFO, log_level, "HTTP trace file %s", k_http_trace_path);
  }
#else
  (void)enabled;
#endif
}

void HttpAdapter::note_exchange(const AdapterRequest& request, const AdapterResponse& response) const {
  const std::string text = response_text(response);
  const std::string target = request.query.empty() ? request.path : request.path + "?" + request.query;
  APP_LOG(AppLogLevel::DEBUG, log_level, "request %s %s", request.method.c_str(), target.c_str());
  if (!request.body.empty()) {
    APP_LOG(AppLogLevel::DEBUG, log_level, "request body: %s", request.body.c_str());
  }
  APP_LOG(AppLogLevel::DEBUG, log_level, "response %d", response.status);
  if (!text.empty()) {
    APP_LOG(AppLogLevel::DEBUG, log_level, "response body: %s", text.c_str());
  }
  if (static_cast<int>(log_level) >= static_cast<int>(AppLogLevel::INFO)) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    const int wrote = std::fputc('\n', stdout);
    const int flushed = std::fflush(stdout);
    if (wrote == EOF || flushed == EOF) return;
  }
}

void HttpAdapter::set_api_keys(std::vector<std::string> keys) { api_keys = std::move(keys); }

std::string HttpAdapter::status_json() const {
  std::lock_guard<std::mutex> lock(status_mu);
  std::ostringstream out;
  out << "{\"status\":\"" << (loading ? "loading" : busy ? "busy" : "idle") << "\""
      << ",\"ready\":" << (ready ? "true" : "false");
  if (!model_name.empty()) out << ",\"model\":\"" << json_escape(model_name) << "\"";
  if (!loading_model_name.empty()) {
    out << ",\"loading_model\":\"" << json_escape(loading_model_name) << "\"";
  }
  if (busy) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - started);
    out << ",\"running_for_sec\":" << elapsed.count();
  } else if (!last_error.empty()) {
    out << ",\"last_error\":\"" << json_escape(last_error) << "\"";
  }
  out << "}\n";
  return out.str();
}

HttpAdapter::Handler HttpAdapter::find_route(const std::string& method, const std::string& path) const {
  const std::string key = method + " " + path;
  const auto it = routes.find(key);
  if (it != routes.end()) return it->second;
  /* Same rule as the prefix pattern in serve(). httplib does not apply a regex route to a longer path. */
  if (path.size() > CPPHTTPLIB_REGEX_ROUTE_PATH_MAX_LENGTH) return Handler{};
  for (const auto& route : prefix_routes) {
    if (key.size() > route.first.size() && key.compare(0, route.first.size(), route.first) == 0) {
      return route.second;
    }
  }
  return Handler{};
}

bool HttpAdapter::serve() {
  httplib::Server& http = impl->http;
  http.set_default_headers({{"Server", "VART Llm Server"}});
#if VART_LLM_HTTP_TRACE
  /* httplib access log. Registered on the HTTP server; writes the trace file. */
  http.set_logger([this](const httplib::Request& request, const httplib::Response& response) {
    if (!http_trace) return;
    append_http_trace(request, response);
  });
#endif
  http.set_payload_max_length(k_max_body_bytes);
  /* httplib asks this for its worker pool. */
  http.new_task_queue = [] { return new httplib::ThreadPool(k_http_threads); };

  /* Uncaught handler exception. Registered on httplib; returns HTTP 500. */
  http.set_exception_handler([this](const httplib::Request&, httplib::Response& response,
                                      const std::exception_ptr& error) {
    std::string message = "Unknown exception";
    try {
      if (error) std::rethrow_exception(error);
    } catch (const std::exception& exception) {
      message = exception.what();
    }
    APP_LOG(AppLogLevel::ERROR, log_level, "HTTP handler failed: %s", message.c_str());
    write_response(api_error(500, message, "server_error", ""), response, log_level, http_trace);
  });

  /* Unknown URL. Registered on httplib; runs before the route table. */
  http.set_error_handler([this](const httplib::Request& request, httplib::Response& response) {
    if (response.status != 404 || find_route(request.method, request.path)) {
      return httplib::Server::HandlerResponse::Unhandled;
    }
    const AdapterRequest converted = make_request(request, request.method);
    /* OpenAI text for a path or method it does not serve. */
    AdapterResponse result =
        api_error(404, "Invalid URL (" + request.method + " " + request.path + ")", "invalid_request_error", "");
    note_exchange(converted, result);
    write_response(std::move(result), response, log_level, http_trace);
    return httplib::Server::HandlerResponse::Handled;
  });

  /* API key check. Registered on httplib; runs before every route except when the key matches. */
  http.set_pre_routing_handler([this](const httplib::Request& request, httplib::Response& response) {
    clear_socket_read();
    if (request.method == "POST") note_socket_read();
    if (api_key_valid(request, api_keys)) return httplib::Server::HandlerResponse::Unhandled;
    APP_LOG(AppLogLevel::WARNING, log_level, "unauthorized: Invalid API Key");
    const AdapterRequest converted = make_request(request, request.method);
    /* OpenAI 401: type invalid_request_error. A wrong key has code invalid_api_key
       and is not echoed. WWW-Authenticate is set before the body. */
    response.set_header("WWW-Authenticate", "Bearer");
    const bool key_given = !request_key(request).empty();
    AdapterResponse result;
    if (is_anthropic_path(request.path)) {
      result = anthropic_api_error(401, key_given ? "invalid x-api-key" : "x-api-key header is required");
    } else if (key_given) {
      result = api_error(401, "Incorrect API key provided: XXXXX", "invalid_request_error", "", "invalid_api_key");
    } else {
      result = api_error(401, "You didn't provide an API key. You need to provide your API key in an Authorization "
                              "header using Bearer auth (i.e. Authorization: Bearer YOUR_KEY).",
                         "invalid_request_error", "", "");
    }
    note_exchange(converted, result);
    write_response(std::move(result), response, log_level, http_trace);
    return httplib::Server::HandlerResponse::Handled;
  });

  /* Health is registered on httplib here, not through add_route, so it skips the API key check. */
  const auto health = [this](const httplib::Request& request, httplib::Response& response) {
    AdapterResponse result;
    result.body = status_json();
    note_exchange(make_request(request, request.method), result);
    write_response(std::move(result), response, log_level, http_trace);
  };
  http.Get("/health", health);
  http.Get("/v1/health", health);

  const auto add = [this, &http](const std::string& key, const Handler& handler, bool prefix) {
    const size_t separator = key.find(' ');
    const std::string method = key.substr(0, separator);
    const std::string path = key.substr(separator + 1);
    const size_t prefix_size = path.size();
    /* One httplib callback per route added by main.cpp. It calls that route's lambda. */
    const auto callback = [this, method, handler, prefix, prefix_size](const httplib::Request& request,
                                                                       httplib::Response& response) {
      AdapterRequest converted = make_request(request, method);
      if (prefix) converted.path_tail = request.path.substr(prefix_size);
      AdapterResponse result;
      try {
        result = handler(converted);
      } catch (const std::exception& exception) {
        result = is_anthropic_path(request.path) ? anthropic_api_error(500, exception.what())
                                                 : api_error(500, exception.what(), "server_error", "");
      }
      note_exchange(converted, result);
      write_response(std::move(result), response, log_level, http_trace);
    };

    /* find_route() matches prefix routes the same way. httplib decodes %2F before matching, so the tail can hold '/'. */
    const std::string pattern = prefix ? path + "([\\s\\S]+)" : path;
    if (method == "GET") {
      http.Get(pattern, callback);
    } else if (method == "POST") {
      http.Post(pattern, callback);
    } else if (method == "DELETE") {
      http.Delete(pattern, callback);
    }
  };
  for (const auto& route : routes) add(route.first, route.second, false);
  for (const auto& route : prefix_routes) add(route.first, route.second, true);

  APP_LOG(AppLogLevel::INFO, log_level, "listening on 0.0.0.0:%d", port);
  if (http.listen("0.0.0.0", port)) return true;
  APP_LOG(AppLogLevel::ERROR, log_level, "failed to listen on 0.0.0.0:%d", port);
  return false;
}
