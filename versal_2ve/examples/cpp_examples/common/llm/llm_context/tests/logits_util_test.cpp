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
#include "../logits_util.hpp"

#include <algorithm>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

vart::NpuTensorInfo Tensor(size_t rows, size_t width, vart::TensorType type) {
  vart::NpuTensorInfo info;
  info.tensor_type = type;
  info.memory_layout = vart::MemoryLayout::NHW;
  info.data_type = type == vart::TensorType::CPU ? vart::DataType::FLOAT32 : vart::DataType::BF16;
  info.shape = {1, static_cast<uint32_t>(rows), static_cast<uint32_t>(width)};
  info.strides = {static_cast<uint32_t>(rows * width), static_cast<uint32_t>(width), 1};
  info.size = rows * width;
  info.size_in_bytes =
      info.size * (type == vart::TensorType::CPU ? sizeof(float) : sizeof(uint16_t));
  info.allocation_size_in_bytes = info.size_in_bytes;
  return info;
}

void PaddedDecode(size_t logicalWidth, size_t physicalWidth) {
  const auto cpu = Tensor(1, logicalWidth, vart::TensorType::CPU);
  const auto hw = Tensor(1, physicalWidth, vart::TensorType::HW);
  std::vector<uint16_t> data(physicalWidth, 0x4300);  // 128: padding must not win argmax.
  std::fill_n(data.begin(), logicalWidth, 0);
  data[42] = 0x4040;  // 3
  std::vector<float> logits;
  size_t row = 99;
  Check(ReadLogitsBuffer(data.data(), hw, cpu, logicalWidth, 1, logits, &row),
        "padded decode rejected");
  Check(row == 0 && logits.size() == logicalWidth && logits[42] == 3, "invalid decode row");
  Check(std::max_element(logits.begin(), logits.end()) - logits.begin() == 42,
        "vocabulary padding entered the sampler");
  // The runtime writes new logits into the same decode BO on the next step.
  data[42] = 0;
  data[7] = 0x4080;  // 4
  Check(ReadLogitsBuffer(data.data(), hw, cpu, logicalWidth, 1, logits),
        "reused decode buffer rejected");
  Check(std::max_element(logits.begin(), logits.end()) - logits.begin() == 7,
        "decode buffer reuse returned stale logits");
}

void OLMoPrefill() {
  const auto cpu = Tensor(1024, 50304, vart::TensorType::CPU);
  const auto hw = Tensor(1024, 50304, vart::TensorType::HW);
  std::vector<uint16_t> data(hw.size, 0x4300);
  const size_t offset = 17 * 50304;
  std::fill_n(data.begin() + offset, 50304, 0);
  data[offset + 19] = 0x4080;
  std::vector<float> logits;
  size_t row = 99;
  Check(ReadLogitsBuffer(data.data(), hw, cpu, 50304, 18, logits, &row), "OLMo prefill rejected");
  Check(row == 17 && logits.size() == 50304 && logits[19] == 4, "wrong prefill row");
  Check(std::max_element(logits.begin(), logits.end()) - logits.begin() == 19,
        "unselected prefill row entered the sampler");
}

void PaddedPrefill() {
  const auto cpu = Tensor(3, 4, vart::TensorType::CPU);
  const auto hw = Tensor(4, 6, vart::TensorType::HW);
  const uint16_t data[] = {0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0xbf80, 0x4000,
                           0x3f80, 0,      0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0x4300,
                           0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0x4300};
  std::vector<float> logits;
  size_t row = 99;
  Check(ReadLogitsBuffer(data, hw, cpu, 4, 2, logits, &row), "padded prefill rejected");
  Check(row == 1 && logits == std::vector<float>({-1, 2, 1, 0}),
        "prefill stride or depad incorrect");
  Check(!ReadLogitsBuffer(data, hw, cpu, 4, 4, logits), "sequence padding read as a valid row");
}

void SingletonPrefill() {
  const auto cpu = Tensor(1, 4, vart::TensorType::CPU);
  const auto hw = Tensor(2, 6, vart::TensorType::HW);
  const uint16_t data[] = {0xbf80, 0x4000, 0x3f80, 0,      0x4300, 0x4300,
                           0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0x4300};
  std::vector<float> logits;
  size_t row = 99;
  Check(ReadLogitsBuffer(data, hw, cpu, 4, 18, logits, &row), "padded singleton rejected");
  Check(row == 0 && logits == std::vector<float>({-1, 2, 1, 0}),
        "singleton did not select row zero");
}

void StridedRows() {
  const auto cpu = Tensor(2, 4, vart::TensorType::CPU);
  auto hw = Tensor(2, 4, vart::TensorType::HW);
  hw.strides = {20, 10, 2};
  hw.allocation_size_in_bytes = 40;
  const uint16_t data[] = {0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0x4300, 0, 0,
                           0xbf80, 0x4300, 0x4000, 0x4300, 0x3f80, 0x4300, 0,      0x4300, 0, 0};
  std::vector<float> logits;
  Check(ReadLogitsBuffer(data, hw, cpu, 4, 2, logits), "strided rows rejected");
  Check(logits == std::vector<float>({-1, 2, 1, 0}), "column stride ignored");
  hw.allocation_size_in_bytes = hw.size_in_bytes;
  Check(!ReadLogitsBuffer(data, hw, cpu, 4, 2, logits), "short backing buffer accepted");

  // The shared converter must preserve physical indexing for FP32 as well.
  hw.data_type = vart::DataType::FLOAT32;
  hw.size_in_bytes = hw.size * sizeof(float);
  hw.allocation_size_in_bytes = 20 * sizeof(float);
  std::vector<float> fp32(20, 128);
  fp32[10] = -1;
  fp32[12] = 2.5f;
  fp32[14] = 1;
  fp32[16] = 0;
  Check(ReadLogitsBuffer(fp32.data(), hw, cpu, 4, 2, logits), "strided FP32 rows rejected");
  Check(logits == std::vector<float>({-1, 2.5f, 1, 0}), "FP32 row or column stride ignored");
}

void CpuOutput() {
  const auto cpu = Tensor(2, 4, vart::TensorType::CPU);
  const float data[] = {128, 128, 128, 128, -1, 2.5f, 1, 0};
  std::vector<float> logits;
  Check(ReadLogitsBuffer(data, cpu, cpu, 4, 2, logits), "CPU FP32 output rejected");
  Check(logits == std::vector<float>({-1, 2.5f, 1, 0}), "CPU FP32 output changed");
}

void MatrixAndGenericLayouts() {
  auto cpu = Tensor(2, 4, vart::TensorType::CPU);
  auto hw = Tensor(2, 4, vart::TensorType::HW);
  cpu.shape.erase(cpu.shape.begin());
  cpu.strides.erase(cpu.strides.begin());
  cpu.memory_layout = vart::MemoryLayout::NC;
  hw.shape.erase(hw.shape.begin());
  hw.strides.erase(hw.strides.begin());
  hw.memory_layout = vart::MemoryLayout::NC;
  const uint16_t data[] = {0, 0, 0, 0, 0xbf80, 0x4000, 0x3f80, 0};
  std::vector<float> logits;
  Check(ReadLogitsBuffer(data, hw, cpu, 4, 2, logits), "matrix layout rejected");
  Check(logits == std::vector<float>({-1, 2, 1, 0}), "matrix row incorrect");
  hw.memory_layout = vart::MemoryLayout::GENERIC;
  hw.memory_layout_order = {0, 1};
  Check(ReadLogitsBuffer(data, hw, cpu, 4, 2, logits), "identity generic layout rejected");
  hw.memory_layout_order = {1, 0};
  Check(!ReadLogitsBuffer(data, hw, cpu, 4, 2, logits), "permuted layout accepted");
}

void InvalidMetadata() {
  const auto cpu = Tensor(2, 4, vart::TensorType::CPU);
  const auto valid = Tensor(2, 4, vart::TensorType::HW);
  const uint16_t data[] = {0, 0, 0, 0, 0xbf80, 0x4000, 0x3f80, 0};
  std::vector<float> logits{123};
  auto reject = [&](const vart::NpuTensorInfo& hw, const vart::NpuTensorInfo& logical) {
    size_t row = 99;
    Check(!ReadLogitsBuffer(data, hw, logical, 4, 2, logits, &row), "invalid metadata accepted");
    Check(logits == std::vector<float>({123}) && row == 99, "failed read changed output");
  };
  auto bad = valid;
  bad.shape.back() = 3;
  reject(bad, cpu);
  bad = valid;
  bad.shape[1] = 1;
  reject(bad, cpu);
  bad = cpu;
  bad.shape.back() = 5;
  reject(valid, bad);
  bad = cpu;
  bad.shape[1] = 0;
  reject(valid, bad);
  reject(valid, valid);  // Logical metadata must be CPU metadata.
  bad = valid;
  bad.data_type = vart::DataType::INT64;
  reject(bad, cpu);
  bad = valid;
  bad.strides.pop_back();
  reject(bad, cpu);
  bad = valid;
  bad.strides.back() = 0;
  reject(bad, cpu);
  bad = valid;
  bad.strides[1] = 1;
  reject(bad, cpu);
  bad = valid;
  bad.strides[1] = std::numeric_limits<uint32_t>::max();
  reject(bad, cpu);
  bad = valid;
  bad.size_in_bytes = 2;
  reject(bad, cpu);
  bad = valid;
  bad.size = 0;
  reject(bad, cpu);
  bad = valid;
  bad.allocation_size_in_bytes = 2;
  reject(bad, cpu);
  bad = valid;
  bad.memory_layout = vart::MemoryLayout::UNKNOWN;
  reject(bad, cpu);
  bad = valid;
  bad.memory_layout = vart::MemoryLayout::NCHW;
  reject(bad, cpu);
  bad = valid;
  bad.shape.front() = 2;
  reject(bad, cpu);
  Check(!ReadLogitsBuffer(nullptr, valid, cpu, 4, 2, logits), "null source accepted");
  Check(!ReadLogitsBuffer(data, valid, cpu, 0, 2, logits), "zero vocabulary accepted");
  Check(!ReadLogitsBuffer(data, valid, cpu, -1, 2, logits), "negative vocabulary accepted");
  Check(!ReadLogitsBuffer(data, valid, cpu, 4, 0, logits), "zero valid length accepted");
}
}  // namespace

int main() {
  const std::vector<std::pair<std::string, std::function<void()>>> tests = {
      {"CSR82578 OLMo padded decode and BO reuse", [] { PaddedDecode(50304, 50688); }},
      {"Qwen padded decode and BO reuse", [] { PaddedDecode(151936, 152064); }},
      {"CSR82578 OLMo last valid prefill row", OLMoPrefill},
      {"Vocabulary and sequence padded prefill", PaddedPrefill},
      {"Singleton prefill with vocabulary and sequence padding", SingletonPrefill},
      {"Row/column strides and backing bounds", StridedRows},
      {"CPU FP32 output", CpuOutput},
      {"Matrix and generic layouts", MatrixAndGenericLayouts},
      {"Invalid metadata and lengths", InvalidMetadata},
  };
  for (const auto& test : tests) {
    try {
      test.second();
      std::cout << "PASS: " << test.first << '\n';
    } catch (const std::exception& e) {
      std::cerr << "FAIL: " << test.first << ": " << e.what() << '\n';
      return 1;
    }
  }
  std::cout << tests.size() << "/" << tests.size() << " test groups passed\n";
}
