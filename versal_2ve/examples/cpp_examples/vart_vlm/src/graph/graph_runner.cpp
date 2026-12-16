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
#include "graph_runner.hpp"

#include <any>
#include <chrono>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include <vart/vart_runner_factory.hpp>

#include "common/app_logger.hpp"

namespace {

/**
 * @brief Find one tensor by its compiled name inside a batch slot.
 * Returns null when the batch index or the name is absent. The caller throws.
 */
template <typename Batches>
auto Find(Batches& batches, const std::string& name, size_t batch) -> decltype(&batches.front().front()) {
  if (batch >= batches.size()) return nullptr;
  for (auto& tensor : batches[batch]) {
    if (tensor.get_info().name == name) return &tensor;
  }
  return nullptr;
}

/**
 * @brief Require the caller's compiled names and one side of the graph to be the same set.
 * A provided name absent from the graph throws first. A graph name the caller did not
 * provide throws as a missing compiled name. Names are compared on batch slot 0.
 */
void RequireExactNames(const std::vector<vart::NpuTensor>& tensors, const std::vector<std::string>& provided,
                       const char* kind, const std::string& modelFile) {
  std::unordered_set<std::string> onGraph;
  onGraph.reserve(tensors.size());
  for (const auto& tensor : tensors) onGraph.insert(tensor.get_info().name);
  const std::unordered_set<std::string> requested(provided.begin(), provided.end());
  for (const auto& name : provided) {
    if (onGraph.find(name) == onGraph.end()) {
      throw std::runtime_error(std::string("compiled ") + kind + " name '" + name + "' is not on " + modelFile);
    }
  }
  for (const auto& tensor : tensors) {
    const std::string& name = tensor.get_info().name;
    if (requested.find(name) == requested.end()) {
      throw std::runtime_error(std::string("compiled ") + kind + " name '" + name + "' is missing");
    }
  }
}

}  // namespace

/** @brief Last shape dimension. Expects a non-empty shape whose last entry is non-zero. */
int LastDim(const vart::NpuTensor& tensor) {
  const auto& shape = tensor.get_info().shape;
  if (shape.empty() || shape.back() == 0) {
    throw std::runtime_error("tensor '" + tensor.get_info().name + "' has no trailing dimension");
  }
  if (shape.back() > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
    throw std::runtime_error("tensor '" + tensor.get_info().name + "' trailing dimension does not fit in int");
  }
  return static_cast<int>(shape.back());
}

GraphRunner::GraphRunner() = default;
GraphRunner::~GraphRunner() = default;
GraphRunner::GraphRunner(GraphRunner&&) noexcept = default;
GraphRunner& GraphRunner::operator=(GraphRunner&&) noexcept = default;

/**
 * @brief Create the runner and allocate one tensor set per compiled batch slot.
 * Assumes model-file names a .rai the SDK can open. Every tensor comes from allocate_npu_tensor.
 */
void GraphRunner::Load(const RunnerSettings& settings) {
  /* Create the runner, then allocate one input and output set for every compiled batch slot. */
  if (settings.modelFile.empty()) {
    throw std::runtime_error("model-file is empty");
  }
  modelFile_ = settings.modelFile;
  std::unordered_map<std::string, std::any> options{
      {"input_tensor_type", std::string(vart::to_string(settings.inputType))},
      {"output_tensor_type", std::string(vart::to_string(settings.outputType))},
      {"log_level", std::string("WARNING")}
  };
  
  if (settings.aiAnalyzerProfiling) options["ai_analyzer_profiling"] = true;
  if (!settings.configFile.empty()) {
    if (!std::filesystem::exists(settings.configFile)) {
      throw std::runtime_error("Vitis AI config file not found: " + settings.configFile);
    }
    options["config_json"] = settings.configFile;
  }

  runner_ = vart::RunnerFactory::create_runner(vart::RunnerType::VAIML, modelFile_, options);
  if (!runner_) {
    throw std::runtime_error("create_runner failed for " + modelFile_);
  }
  const size_t inputBatch = runner_->get_batch_size(vart::TensorDirection::INPUT);
  const size_t outputBatch = runner_->get_batch_size(vart::TensorDirection::OUTPUT);
  if (inputBatch == 0 || outputBatch == 0) {
    throw std::runtime_error("runner reported a zero batch size for " + modelFile_);
  }

  const auto& inputs = runner_->get_tensors_info(vart::TensorDirection::INPUT, settings.inputType);
  const auto& outputs = runner_->get_tensors_info(vart::TensorDirection::OUTPUT, settings.outputType);
  if (inputs.empty() || outputs.empty()) {
    throw std::runtime_error("model has no tensors for the requested tensor type: " + modelFile_);
  }
  inputs_.clear();
  outputs_.clear();
  inputs_.resize(inputBatch);
  outputs_.resize(outputBatch);
  /* The runner owns every buffer. Tensor type does not change the allocator. */
  for (size_t batch = 0; batch < inputBatch; ++batch) {
    for (const auto& info : inputs) inputs_[batch].push_back(runner_->allocate_npu_tensor(info));
  }
  for (size_t batch = 0; batch < outputBatch; ++batch) {
    for (const auto& info : outputs) outputs_[batch].push_back(runner_->allocate_npu_tensor(info));
  }
  /* The caller's compiled names and the graph's names are one set per direction. */
  RequireExactNames(inputs_[0], settings.compiledInputNames, "input", modelFile_);
  RequireExactNames(outputs_[0], settings.compiledOutputNames, "output", modelFile_);
  LogTensors();
}

/** @brief Remember the level and print tensor metadata when the runner already exists. */
void GraphRunner::SetLogLevel(AppLogLevel level) {
  logLevel_ = level;
  LogTensors();
}

/**
 * @brief DEBUG listing of the compiled tensors.
 * Batch 0 stands for every slot: the metadata is the same in each slot.
 */
void GraphRunner::LogTensors() const {
  if (!runner_ || inputs_.empty() || outputs_.empty()) return;
  auto shapeOf = [](const vart::NpuTensorInfo& info) {
    std::string shape = "[";
    for (size_t i = 0; i < info.shape.size(); ++i) shape += (i ? "," : "") + std::to_string(info.shape[i]);
    return shape + "]";
  };
  auto logOne = [&](const char* kind, const vart::NpuTensor& tensor) {
    const auto& info = tensor.get_info();
    APP_LOG(AppLogLevel::DEBUG, logLevel_, "  %s %s: dtype=%s shape=%s size=%zu bytes=%zu", kind, info.name.c_str(),
            vart::to_string(info.data_type).data(), shapeOf(info).c_str(), info.size, info.size_in_bytes);
  };
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Runner %s: input batch=%zu output batch=%zu", modelFile_.c_str(),
          inputs_.size(), outputs_.size());
  for (const auto& tensor : inputs_[0]) logOne("input", tensor);
  for (const auto& tensor : outputs_[0]) logOne("output", tensor);
}

/** @brief Input tensor for one batch slot. Expects Load to have run. Throws if the slot or the name is absent. */
vart::NpuTensor& GraphRunner::Input(const std::string& name, size_t batch) {
  if (batch >= inputs_.size()) {
    throw std::runtime_error("input batch " + std::to_string(batch) + " is outside the compiled batch of " +
                             std::to_string(inputs_.size()) + " for " + modelFile_);
  }
  auto* found = Find(inputs_, name, batch);
  if (!found) throw std::runtime_error("input tensor '" + name + "' not found in " + modelFile_);
  return *found;
}

/** @brief Const input tensor for one batch slot. Same expectations as the non-const overload. */
const vart::NpuTensor& GraphRunner::Input(const std::string& name, size_t batch) const {
  if (batch >= inputs_.size()) {
    throw std::runtime_error("input batch " + std::to_string(batch) + " is outside the compiled batch of " +
                             std::to_string(inputs_.size()) + " for " + modelFile_);
  }
  const auto* found = Find(inputs_, name, batch);
  if (!found) throw std::runtime_error("input tensor '" + name + "' not found in " + modelFile_);
  return *found;
}

/** @brief Output tensor for one batch slot. Expects Load to have run. Throws if the slot or the name is absent. */
vart::NpuTensor& GraphRunner::Output(const std::string& name, size_t batch) {
  if (batch >= outputs_.size()) {
    throw std::runtime_error("output batch " + std::to_string(batch) + " is outside the compiled batch of " +
                             std::to_string(outputs_.size()) + " for " + modelFile_);
  }
  auto* found = Find(outputs_, name, batch);
  if (!found) throw std::runtime_error("output tensor '" + name + "' not found in " + modelFile_);
  return *found;
}

/** @brief Const output tensor for one batch slot. Same expectations as the non-const overload. */
const vart::NpuTensor& GraphRunner::Output(const std::string& name, size_t batch) const {
  if (batch >= outputs_.size()) {
    throw std::runtime_error("output batch " + std::to_string(batch) + " is outside the compiled batch of " +
                             std::to_string(outputs_.size()) + " for " + modelFile_);
  }
  const auto* found = Find(outputs_, name, batch);
  if (!found) throw std::runtime_error("output tensor '" + name + "' not found in " + modelFile_);
  return *found;
}

/**
 * @brief Execute every allocated batch slot.
 * Assumes the caller filled the inputs it cares about. Slots left untouched still run with their allocated bytes.
 */
void GraphRunner::Run() {
  /* Submit every batch slot. A caller that only filled slot 0 still executes the rest as allocated. */
  if (!runner_) throw std::runtime_error("runner is not loaded");
  std::vector<std::vector<vart::NpuTensor>> inputs(inputs_.size());
  std::vector<std::vector<vart::NpuTensor>> outputs(outputs_.size());
  for (size_t batch = 0; batch < inputs_.size(); ++batch) {
    for (auto& tensor : inputs_[batch]) inputs[batch].push_back(tensor);
  }
  for (size_t batch = 0; batch < outputs_.size(); ++batch) {
    for (auto& tensor : outputs_[batch]) outputs[batch].push_back(tensor);
  }
  const auto executeStart = std::chrono::high_resolution_clock::now();
  const vart::StatusCode status = runner_->execute(inputs, outputs);
  const double executeMs =
      std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - executeStart).count();
  if (status != vart::StatusCode::SUCCESS) {
    throw std::runtime_error("execute failed for " + modelFile_ + " (status " +
                             std::to_string(static_cast<int>(status)) + ")");
  }
  const std::string file = std::filesystem::path(modelFile_).filename().string();
  APP_LOG(AppLogLevel::DEBUG, logLevel_, "Graph execute: %s %.2f ms", file.c_str(), executeMs);
}
