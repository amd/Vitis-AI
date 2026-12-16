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
 * @file http_adapter.hpp
 * @brief HTTP adapter in front of the cpp-httplib copy from llama.cpp.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "common/app_logger.hpp"

/* Header dump is compiled in unless the build sets VART_LLM_HTTP_TRACE=0. */
#ifndef VART_LLM_HTTP_TRACE
#define VART_LLM_HTTP_TRACE 1
#endif

/**
 * @brief SSE chunks produced while the HTTP thread writes them.
 *
 * push() does not block. cancel() tells the producer to stop.
 */
class SseQueue {
 public:
  enum class Pop {
    Chunk,
    Wait,
    Done,
  };

  void push(std::string chunk);
  void finish();
  void cancel();
  bool cancelled() const;
  bool finished() const;
  /** @brief True once any chunk was pushed. */
  bool started() const;
  /**
   * @brief Block until the first chunk is ready or the producer finished.
   * @return false when the producer finished without writing anything.
   */
  bool wait_first();
  /** @brief Wait briefly so a closed client is noticed between tokens. */
  Pop pop(std::string& chunk);
  void note_written(const std::string& chunk);
  std::string written() const;

 private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::string> chunks_;
  bool finished_ = false;
  bool started_ = false;
  std::atomic<bool> cancelled_{false};
  std::string written_;
};

/**
 * @struct AdapterRequest
 * @brief One parsed HTTP request.
 */
struct AdapterRequest {
  std::string method;
  std::string path;
  std::string query;
  std::string version;
  std::map<std::string, std::string> headers;
  std::string body;
  /* Decoded path after the prefix of a route added with add_prefix_route. Empty for other routes. */
  std::string path_tail;
};

/**
 * @struct AdapterResponse
 * @brief One HTTP response written back to the client.
 */
struct AdapterResponse {
  int status;
  std::string content_type;
  std::string body;
  /* When true, body is ignored. events holds a finished SSE body.
     live is set when chunks arrive while generation is still running. */
  bool event_stream;
  std::vector<std::string> events;
  std::shared_ptr<SseQueue> live;

  AdapterResponse() : status(200), content_type("application/json"), body(), event_stream(false) {}
};

/**
 * @brief Adapts httplib::Server to AdapterRequest and AdapterResponse.
 */
class HttpAdapter {
 public:
  using Handler = std::function<AdapterResponse(const AdapterRequest&)>;

  /**
   * @brief Create an adapter that listens on @p port.
   * @param port TCP port.
   * @param log_level Application log level passed to APP_LOG.
   */
  HttpAdapter(int port, AppLogLevel log_level);
  ~HttpAdapter();

  /**
   * @brief Register an exact method and path.
   *        Called from main.cpp. serve() registers the stored handler on httplib.
   * @param method HTTP method, for example "POST".
   * @param path Request path, for example "/v1/chat/completions".
   * @param handler Function that builds the response.
   */
  void add_route(const std::string& method, const std::string& path, Handler handler);

  /**
   * @brief Register a method and a path prefix, for example "/v1/models/".
   *        The route matches a longer path. The rest of the path is passed in AdapterRequest::path_tail.
   * @param method HTTP method, for example "GET".
   * @param prefix Path prefix without regex characters.
   * @param handler Function that builds the response.
   */
  void add_prefix_route(const std::string& method, const std::string& prefix, Handler handler);

  /**
   * @brief Record that the VART runner finished loading.
   *        Called from the worker status lambda registered in main.cpp.
   * @param model OpenAI model id included in GET /health.
   */
  void set_ready(const std::string& model);
  void set_loading(const std::string& model);
  void set_busy(const std::string& model);
  void set_load_failed(const std::string& error);

  /**
   * @brief Require one of @p keys on every request except /health and /v1/health.
   * The key is read from "Authorization" (an optional "Bearer " prefix) or from
   * "X-Api-Key", matching llama.cpp. An empty list disables the check. Call
   * before serve().
   */
  void set_api_keys(std::vector<std::string> keys);

  /**
   * @brief Append each request and response to /tmp/vart_llm_http_trace.log.
   * Authorization and X-Api-Key values are written as XXXXX. Does nothing
   * when VART_LLM_HTTP_TRACE is 0.
   */
  void set_http_trace(bool enabled);

  /**
   * @brief Listen until the process is stopped.
   * @return false if the listen socket cannot be created.
   */
  bool serve();

 private:
  /** @brief JSON body describing idle, busy, or the last worker error. */
  std::string status_json() const;

  /** @brief Find a handler registered for this method and path, exact or by prefix. */
  Handler find_route(const std::string& method, const std::string& path) const;

  /** @brief Log one exchange. */
  void note_exchange(const AdapterRequest& request, const AdapterResponse& response) const;

  class Impl;
  std::unique_ptr<Impl> impl;
  int port;
  AppLogLevel log_level;
  std::map<std::string, Handler> routes;
  std::map<std::string, Handler> prefix_routes;
  std::vector<std::string> api_keys;
  bool http_trace;
  mutable std::mutex status_mu;
  bool busy;
  bool ready;
  bool loading;
  std::string model_name;
  std::string loading_model_name;
  std::chrono::steady_clock::time_point started;
  std::string last_error;
};
