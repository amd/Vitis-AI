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
 * @file model_catalog.hpp
 * @brief Server JSON config listing VART model config files.
 */

#pragma once

#include <ctime>
#include <string>
#include <vector>

#include "common/app_logger.hpp"

/**
 * @brief One vart_llm JSON config advertised by GET /v1/models.
 */
struct CatalogModel {
  std::string id;
  std::string config_path;
};

/**
 * @brief Reads the server model catalog JSON.
 */
class ModelCatalog {
 public:
  /**
   * @brief Read model ids and config files from @p path.
   *        The default model is the first entry with "default": true.
   *        Called from main.cpp before the HTTP server starts.
   * @param path Server JSON config file.
   * @param log_level Application log level.
   * @return false when the config is invalid or contains no valid VART model config.
   */
  bool open(const std::string& path, AppLogLevel log_level);

  /** @brief Configs in id order. */
  const std::vector<CatalogModel>& models() const { return models_; }
  /** @brief Unix time when open() last succeeded. */
  std::time_t created() const { return created_; }
  const std::string& default_model() const { return default_model_; }

  /**
   * @brief Find a config by OpenAI model id.
   *        Called from ApiParser and from VartWorker when a request names a model.
   * @param id Model id from the chat request.
   * @return The config, or null when the id is not in the server catalog.
   */
  const CatalogModel* find(const std::string& id) const;

 private:
  std::vector<CatalogModel> models_;
  std::time_t created_ = 0;
  std::string default_model_;
};
