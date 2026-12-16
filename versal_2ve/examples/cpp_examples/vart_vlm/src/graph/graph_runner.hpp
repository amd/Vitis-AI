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
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include <vart/vart_npu_tensor.hpp>
#include <vart/vart_runner_factory.hpp>

#include "common/app_logger.hpp"

/** @brief How one non-LLM graph is created, from its JSON runner-options. */
struct RunnerSettings {
  /** @brief Path of the compiled .rai model. */
  std::string modelFile;
  /** @brief Exchange type for every input. HW is an XRT buffer. CPU is a host buffer. */
  vart::TensorType inputType = vart::TensorType::CPU;
  /** @brief Exchange type for every output. HW is an XRT buffer. CPU is a host buffer. */
  vart::TensorType outputType = vart::TensorType::CPU;
  /** @brief Forward AI Analyzer profiling to create_runner when true. */
  bool aiAnalyzerProfiling = false;
  /**
   * @brief Vitis AI config JSON passed to create_runner as config_json.
   * Empty uses the runner defaults. A path that does not exist is an error at Load().
   */
  std::string configFile;
  /**
   * @brief Compiled input names the caller will use.
   * Load() requires each of these on the graph, and requires every graph input to be listed here.
   */
  std::vector<std::string> compiledInputNames;
  /**
   * @brief Compiled output names the caller will use.
   * Load() requires each of these on the graph, and requires every graph output to be listed here.
   */
  std::vector<std::string> compiledOutputNames;
};

/**
 * @brief One vart::Runner with its tensors allocated once per compiled batch slot.
 * Tensors are addressed by the compiled name and a batch index. Index 0 is the
 * default. Run() executes every slot.
 * This is a single graph. The full vision-language model is vart::VlmEngine.
 */
class GraphRunner {
 public:
  GraphRunner();
  ~GraphRunner();
  GraphRunner(const GraphRunner&) = delete;
  GraphRunner& operator=(const GraphRunner&) = delete;
  GraphRunner(GraphRunner&&) noexcept;
  GraphRunner& operator=(GraphRunner&&) noexcept;

  /**
   * @brief Create the runner and allocate one tensor set per compiled batch slot.
   * @param settings Model file, tensor exchange types, the optional config JSON, and the compiled names.
   * @throws std::runtime_error when the model file is empty, configFile is missing,
   *         create_runner fails, a batch size is zero, or the compiled names do not match the graph.
   */
  void Load(const RunnerSettings& settings);
  /**
   * @brief Store the application log level and, when a runner is loaded, print its tensor metadata.
   * The metadata is a DEBUG log. SetLogLevel() is what makes it visible, because Load() runs
   * before the command line level is applied.
   * @param level Application log level.
   */
  void SetLogLevel(AppLogLevel level);
  /** @brief Number of compiled input batch slots. */
  size_t InputBatch() const { return inputs_.size(); }
  /** @brief Number of compiled output batch slots. */
  size_t OutputBatch() const { return outputs_.size(); }
  /**
   * @brief One input tensor.
   * @param name Compiled tensor name.
   * @param batch Slot index. The default is 0.
   * @return That tensor. The runner owns it.
   * @throws std::runtime_error when @p name or @p batch is not on this graph.
   */
  vart::NpuTensor& Input(const std::string& name, size_t batch = 0);
  /** @copydoc Input(const std::string&, size_t) */
  const vart::NpuTensor& Input(const std::string& name, size_t batch = 0) const;
  /**
   * @brief One output tensor.
   * @param name Compiled tensor name.
   * @param batch Slot index. The default is 0.
   * @return That tensor. The runner owns it.
   * @throws std::runtime_error when @p name or @p batch is not on this graph.
   */
  vart::NpuTensor& Output(const std::string& name, size_t batch = 0);
  /** @copydoc Output(const std::string&, size_t) */
  const vart::NpuTensor& Output(const std::string& name, size_t batch = 0) const;
  /**
   * @brief Execute every allocated batch slot.
   * @throws std::runtime_error when execute() does not return success.
   */
  void Run();

 private:
  /** @brief DEBUG log of the batch 0 tensors: name, dtype, shape, size, and bytes. A no-op before Load(). */
  void LogTensors() const;

  std::string modelFile_;
  AppLogLevel logLevel_ = AppLogLevel::WARNING;
  std::shared_ptr<vart::Runner> runner_;
  /* One runner-allocated tensor set per compiled batch slot: [batch][tensor]. */
  std::vector<std::vector<vart::NpuTensor>> inputs_;
  std::vector<std::vector<vart::NpuTensor>> outputs_;
};

/**
 * @brief Last dimension of a tensor.
 * @param tensor Tensor whose shape is read.
 * @return shape.back().
 * @throws std::runtime_error when the shape is empty.
 */
int LastDim(const vart::NpuTensor& tensor);
