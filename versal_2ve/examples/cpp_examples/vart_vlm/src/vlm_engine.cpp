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
#include "vlm_model.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "gemma3.hpp"
#include "phi3_vision.hpp"
#include "qwen_vl.hpp"

namespace {

/* model-type values MakeModel can build. A new model adds its name here and a branch in MakeModel. */
constexpr std::array<std::string_view, 4> kSupportedModels = {"qwen2.5-vl", "qwen3-vl", "gemma3", "phi3.5-vision"};

/**
 * @brief Select the model class for model-type.
 * Assumes Load already rejected an empty model-type. A model-type outside kSupportedModels throws before
 * any graph is loaded. The loading message prints once, for a supported model.
 */
std::unique_ptr<VlmModel> MakeModel(const VlmConfig& config) {
  const std::string& type = config.modelType;
  if (std::find(kSupportedModels.begin(), kSupportedModels.end(), type) == kSupportedModels.end()) {
    std::string supported;
    for (std::string_view name : kSupportedModels) {
      if (!supported.empty()) supported += ", ";
      supported += name;
    }
    throw std::runtime_error("unsupported model-type '" + type + "'; supported: " + supported);
  }
  std::cout << "Loading model: " << type << " (this may take several minutes on first run). Please wait..."
            << std::endl;
  if (type == "qwen2.5-vl" || type == "qwen3-vl") return std::make_unique<QwenVl>(config);
  if (type == "gemma3") return std::make_unique<Gemma3>(config);
  if (type == "phi3.5-vision") return std::make_unique<Phi3Vision>(config);
  throw std::logic_error("model-type '" + type + "' is in kSupportedModels but has no model class");
}

}  // namespace

/**
 * @brief Load the config, select the model, and store it.
 * A bad model-type throws inside Load or MakeModel, before any graph is loaded.
 */
vart::VlmEngine::VlmEngine(const std::string& config_path) : model_(MakeModel(VlmConfig::Load(config_path))) {}

/** @brief Defined here so the unique_ptr destructor sees a complete VlmModel. */
vart::VlmEngine::~VlmEngine() = default;
/** @brief Move is defined here for the same reason as the destructor. */
vart::VlmEngine::VlmEngine(VlmEngine&&) noexcept = default;
/** @brief Move-assign is defined here for the same reason as the destructor. */
vart::VlmEngine& vart::VlmEngine::operator=(VlmEngine&&) noexcept = default;

/** @brief Forward the log level. Expects the engine to hold a model. */
void vart::VlmEngine::SetLogLevel(AppLogLevel level) { model_->SetLogLevel(level); }

/** @brief Forward Generate. The callbacks are moved so a streaming caller is not copied twice. */
GenerationResult vart::VlmEngine::Generate(const VlmPrompt& prompt, TokenCallback on_token,
                                          CancelCallback cancel) {
  return model_->Generate(prompt, std::move(on_token), std::move(cancel));
}
