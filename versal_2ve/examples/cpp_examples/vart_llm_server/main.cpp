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
 * @file main.cpp
 * @brief OpenAI-compatible HTTP server in front of vart_llm JSON configs.
 *
 * --config lists VART JSON configs and selects the default model. GET
 * /v1/models advertises every listed model and GET /v1/models/{model} returns
 * one of them. One runner is resident at a time.
 *
 * Usage:
 *   vart_llm_server --config <server.json> [--port <N>] [--log-level <N>]
 *                   [--api-key <k1,k2>] [--api-key-file <file>]
 *                   [--http-trace]
 *
 * With API keys, /health and /v1/health are public. Every other route needs
 * one key in "Authorization". VART_LLM_API_KEY and VART_LLM_API_KEY_FILE
 * are used when the options are not set. No key means no check.
 */

#include "http_adapter.hpp"
#include "model_catalog.hpp"
#include "api_parser.hpp"
#include "vart_session.hpp"

#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include <boost/program_options.hpp>

#include "common/app_logger.hpp"

namespace po = boost::program_options;

namespace {
/**
 * @enum vart_app_status
 * @brief Status returned by this application.
 * - SUCCESS: the server ran until it was stopped.
 * - FAILURE: command-line parsing or socket setup failed.
 */
enum class vart_app_status : int { SUCCESS = 0, FAILURE = 1 };

struct ServerOptions {
  int port;
  int log_level;
  std::string config_path;
  std::string api_key;
  std::string api_key_file;
  bool http_trace;

  ServerOptions() : port(8000), log_level(static_cast<int>(AppLogLevel::INFO)), http_trace(false) {}
};

/* Splits "a,b" and handles "quoted, fields". */
std::vector<std::string> parse_csv_row(const std::string& input) {
  std::vector<std::string> fields;
  std::string field;
  bool in_quotes = false;

  for (size_t i = 0; i < input.length(); ++i) {
    char ch = input[i];

    if (ch == '"') {
      if (!in_quotes) {
        if (!field.empty()) {
          field += '"';
        } else {
          in_quotes = true;
        }
      } else {
        if (i + 1 < input.length() && input[i + 1] == '"') {
          field += '"';
          ++i;
        } else {
          in_quotes = false;
        }
      }
    } else if (ch == ',') {
      if (in_quotes) {
        field += ',';
      } else {
        fields.push_back(std::move(field));
        field.clear();
      }
    } else {
      field += ch;
    }
  }

  fields.push_back(std::move(field));
  return fields;
}

std::string trim_key(const std::string& text) {
  const size_t first = text.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return {};
  const size_t last = text.find_last_not_of(" \t\r\n");
  return text.substr(first, last - first + 1);
}

/* Keys from --api-key (comma list) plus --api-key-file (one per line, # comments). */
bool load_api_keys(const ServerOptions& opt, std::vector<std::string>& keys) {
  std::string key_list = opt.api_key;
  if (key_list.empty()) {
    const char* env_key = std::getenv("VART_LLM_API_KEY");
    if (env_key) key_list = env_key;
  }
  for (const std::string& field : parse_csv_row(key_list)) {
    const std::string key = trim_key(field);
    if (!key.empty()) keys.push_back(key);
  }

  std::string key_file = opt.api_key_file;
  if (key_file.empty()) {
    const char* env_file = std::getenv("VART_LLM_API_KEY_FILE");
    if (env_file) key_file = env_file;
  }
  if (!key_file.empty()) {
    std::ifstream file(key_file);
    if (!file) {
      APP_LOG(AppLogLevel::ERROR, AppLogLevel::ERROR, "Failed to open API key file '%s'", key_file.c_str());
      return false;
    }
    std::string line;
    while (std::getline(file, line)) {
      const std::string key = trim_key(line);
      if (!key.empty() && key[0] != '#') keys.push_back(key);
    }
  }
  /* A key source that holds no key must not turn the check off. */
  if (keys.empty() && (!key_list.empty() || !key_file.empty())) {
    APP_LOG(AppLogLevel::ERROR, AppLogLevel::ERROR, "API key is configured but no key was read");
    return false;
  }
  return true;
}
}  // namespace

/**
 * @brief Parse command-line options.
 * @param argc Argument count.
 * @param argv Argument vector.
 * @param opt Parsed options.
 * @param desc Option description, printed for --help and on error.
 * @return SUCCESS, or FAILURE when parsing fails. --help prints usage and
 *         exits the process.
 */
vart_app_status parse_options(int argc, char* argv[], ServerOptions& opt, po::options_description& desc) {
  try {
    po::variables_map vm;
    po::store(po::command_line_parser(argc, argv).options(desc).run(), vm);
    if (vm.count("help")) {
      std::cout << desc << std::endl;
      std::exit(static_cast<int>(vart_app_status::SUCCESS));
    }
    po::notify(vm);
    if (opt.port <= 0 || opt.port > 65535) {
      APP_LOG(AppLogLevel::ERROR, AppLogLevel::ERROR, "--port must be in [1, 65535]");
      return vart_app_status::FAILURE;
    }
    if (opt.log_level < 0 || opt.log_level > static_cast<int>(AppLogLevel::TIME)) {
      APP_LOG(AppLogLevel::ERROR, AppLogLevel::ERROR, "--log-level must be in [0, 7]");
      return vart_app_status::FAILURE;
    }
    if (opt.config_path.empty()) {
      APP_LOG(AppLogLevel::ERROR, AppLogLevel::ERROR, "--config is required");
      return vart_app_status::FAILURE;
    }
    return vart_app_status::SUCCESS;
  } catch (const po::error& ex) {
    APP_LOG(AppLogLevel::ERROR, AppLogLevel::ERROR, "%s", ex.what());
    return vart_app_status::FAILURE;
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::ERROR, AppLogLevel::ERROR, "%s", ex.what());
    return vart_app_status::FAILURE;
  }
}

int main(int argc, char* argv[]) try {
  ServerOptions opt;
  po::options_description desc(
      "\nvart_llm_server — OpenAI-compatible chat server for a VART model catalog."
      "\n\nAllowed options");
  desc.add_options()("help,h", "Print help message")(
      "port,p", po::value<int>(&opt.port)->default_value(8000), "TCP port to listen on")(
      "config", po::value<std::string>(&opt.config_path)->required(),
      "Server JSON config. The first models[] entry with default true is loaded at startup")(
      "log-level,l", po::value<int>(&opt.log_level)->default_value(static_cast<int>(AppLogLevel::INFO)),
      "Application log level: 0 NONE, 1 ERROR, 2 WARNING, 3 RESULT, 4 FIXME, 5 INFO, 6 DEBUG, "
      "7 TIME (timing lines only)")(
      "api-key", po::value<std::string>(&opt.api_key)->default_value(""),
      "API key for authentication, several keys as a comma-separated list (default: none). "
      "Falls back to VART_LLM_API_KEY")(
      "api-key-file", po::value<std::string>(&opt.api_key_file)->default_value(""),
      "File with API keys, one per line; lines starting with # are comments. "
      "Falls back to VART_LLM_API_KEY_FILE");
#if VART_LLM_HTTP_TRACE
  desc.add_options()("http-trace", po::bool_switch(&opt.http_trace),
                     "Append each request and response, with HTTP headers and pretty JSON, "
                     "to /tmp/vart_llm_http_trace.log. Authorization "
                     "values are written as XXXXX. The file is append-only and is not rotated.");
#endif

  if (parse_options(argc, argv, opt, desc) != vart_app_status::SUCCESS) {
    std::cerr << desc << std::endl;
    return static_cast<int>(vart_app_status::FAILURE);
  }

  const AppLogLevel log_level = static_cast<AppLogLevel>(opt.log_level);
  std::vector<std::string> api_keys;
  if (!load_api_keys(opt, api_keys)) {
    return static_cast<int>(vart_app_status::FAILURE);
  }
  ModelCatalog catalog;
  if (!catalog.open(opt.config_path, log_level)) {
    return static_cast<int>(vart_app_status::FAILURE);
  }
  VartSession session;
  /* The worker thread reports status to the adapter, so the adapter must outlive api. */
  HttpAdapter adapter(opt.port, log_level);
  /* One running or waiting job. A second request gets HTTP 503. */
  ApiParser api(log_level, catalog, session, 1);
  adapter.set_http_trace(opt.http_trace);
  APP_LOG(AppLogLevel::INFO, log_level, "API key check %s (%zu key(s))", api_keys.empty() ? "disabled" : "enabled",
          api_keys.size());
  adapter.set_api_keys(std::move(api_keys));
  /* HTTP layer. Each lambda is the route handler registered with HttpAdapter.
   * serve() later registers that handler on cpp-httplib. */
  adapter.add_route("GET", "/models", [&api](const AdapterRequest& req) { return api.models(req); });
  adapter.add_route("GET", "/v1/models", [&api](const AdapterRequest& req) { return api.models(req); });
  adapter.add_prefix_route("GET", "/models/", [&api](const AdapterRequest& req) { return api.model(req); });
  adapter.add_prefix_route("GET", "/v1/models/", [&api](const AdapterRequest& req) { return api.model(req); });
  adapter.add_route("POST", "/v1/chat/completions",
                   [&api](const AdapterRequest& req) { return api.chat(req); });
  adapter.add_route("POST", "/chat/completions",
                   [&api](const AdapterRequest& req) { return api.chat(req); });
  adapter.add_route("POST", "/v1/responses",
                   [&api](const AdapterRequest& req) { return api.responses(req); });
  adapter.add_route("POST", "/responses",
                   [&api](const AdapterRequest& req) { return api.responses(req); });
  adapter.add_route("POST", "/v1/messages",
                   [&api](const AdapterRequest& req) { return api.messages(req); });
  adapter.add_route("POST", "/messages",
                   [&api](const AdapterRequest& req) { return api.messages(req); });
  adapter.add_route("POST", "/v1/messages/count_tokens",
                   [&api](const AdapterRequest& req) { return api.count_tokens(req); });
  adapter.add_route("POST", "/messages/count_tokens",
                   [&api](const AdapterRequest& req) { return api.count_tokens(req); });
  adapter.add_route("POST", "/v1/completions",
                   [&api](const AdapterRequest& req) { return api.completions(req); });
  adapter.add_route("POST", "/completions",
                   [&api](const AdapterRequest& req) { return api.completions(req); });
  adapter.add_route("POST", "/v1/embeddings",
                   [&api](const AdapterRequest& req) { return api.unsupported(req); });
  adapter.add_route("POST", "/v1/moderations",
                   [&api](const AdapterRequest& req) { return api.unsupported(req); });
  adapter.add_prefix_route("GET", "/v1/responses/",
                   [&api](const AdapterRequest& req) { return api.stored_response(req); });
  adapter.add_prefix_route("DELETE", "/v1/responses/",
                   [&api](const AdapterRequest& req) { return api.delete_response(req); });
  adapter.add_route("GET", "/v1/chat/completions",
                   [&api](const AdapterRequest& req) { return api.list_chats(req); });
  adapter.add_prefix_route("GET", "/v1/chat/completions/",
                   [&api](const AdapterRequest& req) { return api.stored_chat(req); });
  adapter.add_prefix_route("DELETE", "/v1/chat/completions/",
                   [&api](const AdapterRequest& req) { return api.delete_chat(req); });

  /* Worker status callback. Registered with VartWorker::start via ApiParser::start.
   * The worker thread calls it; it updates HttpAdapter for GET /health. */
  api.start([&adapter](VartWorkerState state, const std::string& model, const std::string& error) {
    switch (state) {
      case VartWorkerState::LOADING:
        adapter.set_loading(model);
        break;
      case VartWorkerState::READY:
        adapter.set_ready(model);
        break;
      case VartWorkerState::RUNNING:
        adapter.set_busy(model);
        break;
      case VartWorkerState::FAILED:
        adapter.set_load_failed(error);
        break;
    }
  });

  const bool served = adapter.serve();
  return served ? static_cast<int>(vart_app_status::SUCCESS) : static_cast<int>(vart_app_status::FAILURE);
} catch (const std::exception& ex) {
  APP_LOG(AppLogLevel::ERROR, AppLogLevel::ERROR, "%s", ex.what());
  return static_cast<int>(vart_app_status::FAILURE);
}
