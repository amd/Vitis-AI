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
 * @file model_catalog.cpp
 * @brief Read a server model catalog JSON config.
 */

#include "model_catalog.hpp"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <set>
#include <utility>

#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>

namespace fs = std::filesystem;
namespace pt = boost::property_tree;

namespace {
bool valid_config(const fs::path& path, AppLogLevel log_level) {
  pt::ptree tree;
  try {
    pt::read_json(path.string(), tree);
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Skipping '%s': %s", path.string().c_str(), ex.what());
    return false;
  }
  const std::string model_file = tree.get<std::string>("inference-config.model-file", "");
  if (model_file.empty()) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Skipping '%s': inference-config.model-file is required",
            path.string().c_str());
    return false;
  }
  return true;
}
}  // namespace

bool ModelCatalog::open(const std::string& path, AppLogLevel log_level) {
  models_.clear();
  default_model_.clear();
  /* File order. The first "default": true is the startup model. */
  std::string chosen_default;
  try {
    const fs::path catalog_path(path);
    std::error_code file_error;
    if (!fs::is_regular_file(catalog_path, file_error)) {
      APP_LOG(AppLogLevel::ERROR, log_level, "Server config '%s' is not a regular file", path.c_str());
      return false;
    }
    pt::ptree tree;
    pt::read_json(path, tree);
    const auto models = tree.get_child_optional("models");
    if (!models) {
      APP_LOG(AppLogLevel::ERROR, log_level, "Server config '%s' requires a models array", path.c_str());
      return false;
    }

    std::set<std::string> ids;
    for (const auto& entry : *models) {
      const pt::ptree& model_tree = entry.second;
      CatalogModel model;
      model.id = model_tree.get<std::string>("id");
      const std::string config = model_tree.get<std::string>("config");
      const fs::path config_path =
          fs::path(config).is_absolute() ? fs::path(config) : catalog_path.parent_path() / config;
      model.config_path = config_path.lexically_normal().string();
      if (model.id.empty() || !ids.insert(model.id).second) {
        APP_LOG(AppLogLevel::ERROR, log_level, "Server config '%s' has a missing or duplicate model id",
                path.c_str());
        return false;
      }
      if (!valid_config(config_path, log_level)) return false;
      if (model_tree.get<std::string>("default", "false") == "true" && chosen_default.empty()) {
        chosen_default = model.id;
      }
      models_.push_back(std::move(model));
    }
  } catch (const std::exception& ex) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Cannot read server config '%s': %s", path.c_str(), ex.what());
    return false;
  }
  if (models_.empty()) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Server config '%s' has no VART model configs", path.c_str());
    return false;
  }

  std::sort(models_.begin(), models_.end(),
            [](const CatalogModel& a, const CatalogModel& b) { return a.id < b.id; });
  if (chosen_default.empty()) {
    APP_LOG(AppLogLevel::ERROR, log_level, "Server config '%s' has no model with \"default\": true",
            path.c_str());
    return false;
  }
  default_model_ = std::move(chosen_default);

  APP_LOG(AppLogLevel::INFO, log_level, "server config %s has %zu model(s), default=%s", path.c_str(),
          models_.size(), default_model_.c_str());
  for (const CatalogModel& model : models_) {
    APP_LOG(AppLogLevel::INFO, log_level, "model %s config=%s", model.id.c_str(), model.config_path.c_str());
  }
  const std::time_t now = std::time(nullptr);
  created_ = now == static_cast<std::time_t>(-1) ? 0 : now;
  return true;
}

const CatalogModel* ModelCatalog::find(const std::string& id) const {
  for (const CatalogModel& model : models_) {
    if (model.id == id) return &model;
  }
  return nullptr;
}
