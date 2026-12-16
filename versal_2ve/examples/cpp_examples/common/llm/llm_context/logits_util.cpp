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
#include "logits_util.hpp"

#include "npu_tensor_util.hpp"

namespace {

/** @brief True for an unpermuted [rows,vocab] or [1,rows,vocab] tensor. */
bool IsLogitsRowLayout(const vart::NpuTensorInfo& info) {
  const size_t rank = info.shape.size();
  if (rank != 2 && rank != 3) return false;
  if (rank == 3 && info.shape.front() != 1) return false;
  if (info.memory_layout == vart::MemoryLayout::GENERIC) {
    if (info.memory_layout_order.size() != rank) return false;
    for (size_t i = 0; i < rank; ++i) {
      if (info.memory_layout_order[i] != i) return false;
    }
    return true;
  }
  return (rank == 2 && info.memory_layout == vart::MemoryLayout::NC) ||
         (rank == 3 && info.memory_layout == vart::MemoryLayout::NHW);
}

}  // namespace

bool ReadLogitsBuffer(const void* src, const vart::NpuTensorInfo& info,
                      const vart::NpuTensorInfo& cpuInfo, int64_t vocab, size_t validLen,
                      std::vector<float>& out, size_t* selectedRow) {
  if (!src || vocab <= 0 || validLen == 0 || !IsLogitsRowLayout(info) ||
      !IsLogitsRowLayout(cpuInfo))
    return false;
  const size_t rank = info.shape.size();
  const size_t v = static_cast<size_t>(vocab);
  if (cpuInfo.tensor_type != vart::TensorType::CPU || cpuInfo.shape.size() != rank ||
      info.strides.size() != rank || cpuInfo.shape.back() != v || info.shape.back() < v)
    return false;
  const size_t logicalRows = cpuInfo.shape[rank - 2];
  const size_t physicalRows = info.shape[rank - 2];
  if (!logicalRows || physicalRows < logicalRows) return false;
  // Exports can reduce prefill to one logical row even when HW pads it further.
  const size_t row = logicalRows == 1 ? 0 : validLen - 1;
  if (row >= logicalRows) return false;

  size_t elementBytes;
  switch (info.data_type) {
    case vart::DataType::BF16:
      elementBytes = sizeof(uint16_t);
      break;
    case vart::DataType::FLOAT32:
      elementBytes = sizeof(float);
      break;
    default:
      return false;
  }
  if (!info.size || info.size > info.size_in_bytes / elementBytes) return false;
  const size_t bytes =
      info.allocation_size_in_bytes ? info.allocation_size_in_bytes : info.size_in_bytes;
  if (bytes < info.size_in_bytes) return false;
  const size_t capacity = bytes / elementBytes;
  const size_t rowStride = info.strides[rank - 2];
  const size_t columnStride = info.strides.back();
  if (!rowStride || !columnStride || !capacity || row > (capacity - 1) / rowStride) return false;
  // This helper supports rows, not overlapping or blocked/permuted layouts.
  if (info.shape.back() - 1 > (rowStride - 1) / columnStride) return false;
  const size_t off = row * rowStride;
  if (v - 1 > (capacity - 1 - off) / columnStride) return false;

  out.resize(v);
  for (size_t i = 0; i < v; ++i) {
    out[i] = ReadFloatElement(src, info.data_type, off + i * columnStride);
  }
  if (selectedRow) *selectedRow = row;
  return true;
}
