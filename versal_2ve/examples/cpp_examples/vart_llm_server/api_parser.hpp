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
 * @file api_parser.hpp
 * @brief Map OpenAI HTTP requests onto the VART worker.
 */

#pragma once

#include "http_adapter.hpp"
#include "model_catalog.hpp"
#include "vart_session.hpp"
#include "vart_worker.hpp"

#include <cstddef>
#include <memory>
#include <string>

AdapterResponse api_error(int status, const std::string& message, const std::string& type,
                          const std::string& param, const std::string& code = "");

/* Error object for the /v1/messages routes: {"type":"error","error":{"type","message"}}. */
AdapterResponse anthropic_api_error(int status, const std::string& message);

class ObjectStore;

class ApiParser {
 public:
  ApiParser(AppLogLevel log_level, ModelCatalog& catalog, VartSession& session, size_t queue_size);

  /* Called from main.cpp. The callback is the worker status lambda. */
  void start(VartWorker::StatusCallback status_callback);
  AdapterResponse models(const AdapterRequest& req);
  AdapterResponse model(const AdapterRequest& req);
  AdapterResponse chat(const AdapterRequest& req);
  AdapterResponse responses(const AdapterRequest& req);
  AdapterResponse messages(const AdapterRequest& req);
  AdapterResponse count_tokens(const AdapterRequest& req);
  AdapterResponse completions(const AdapterRequest& req);
  AdapterResponse unsupported(const AdapterRequest& req);
  /* Stored objects: GET and DELETE by id, and the chat completion list. */
  AdapterResponse stored_response(const AdapterRequest& req);
  AdapterResponse delete_response(const AdapterRequest& req);
  AdapterResponse stored_chat(const AdapterRequest& req);
  AdapterResponse delete_chat(const AdapterRequest& req);
  AdapterResponse list_chats(const AdapterRequest& req);

 private:
  /* messages and count_tokens rewrite the errors of these two into the Anthropic shape. */
  AdapterResponse messages_impl(const AdapterRequest& req);
  AdapterResponse count_tokens_impl(const AdapterRequest& req);

  AppLogLevel log_level_;
  ModelCatalog& catalog_;
  VartWorker worker_;
  std::shared_ptr<ObjectStore> responses_store_;
  std::shared_ptr<ObjectStore> chat_store_;
};
