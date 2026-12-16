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
#include <cstdint>
#include <vector>

#include <vart/vart_npu_tensor.hpp>

/**
 * @brief Read one logical logits row from a synchronized CPU or HW buffer.
 *
 * CPU metadata defines the logical row count and vocabulary. Source metadata
 * defines the physical strides and backing size. Right padding in either the
 * sequence or vocabulary dimension is excluded from the sampler vector.
 * Only the selected row is widened from BF16 to FP32.
 *
 * @param src Host-visible buffer after runtime BO synchronization.
 * @param info Metadata of the buffer actually supplied to execute().
 * @param cpuInfo CPU/ONNX metadata of the same phase's logits, without padding.
 * @param vocab Logical vocabulary size from the model config.
 * @param validLen Valid prompt tokens; singleton outputs always select row zero.
 * @param out FP32 sampler vector, fully overwritten on success.
 * @param selectedRow Receives the row read on success, when non-null.
 * @return false for unsupported layouts, inconsistent metadata or out-of-bounds reads.
 */
bool ReadLogitsBuffer(const void* src, const vart::NpuTensorInfo& info,
                      const vart::NpuTensorInfo& cpuInfo, int64_t vocab, size_t validLen,
                      std::vector<float>& out, size_t* selectedRow = nullptr);
