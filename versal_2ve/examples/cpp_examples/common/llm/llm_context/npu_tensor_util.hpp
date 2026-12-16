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

#include <vart/vart_npu_tensor.hpp>

/**
 * @brief Set every byte of @p dst to zero.
 * @param dst Destination tensor. Its host address must be set.
 * @throws std::runtime_error when @p dst has no host address.
 */
void ZeroTensor(vart::NpuTensor& dst);

/**
 * @brief Zero @p dst, then write @p count integer values in its dtype.
 * @param dst Destination tensor. Its host address must be set.
 * @param data Source integers. Read only for the values that fit in @p dst.
 * @param count Number of values offered. Writing stops at the tensor length.
 * @throws std::runtime_error when @p dst has no host address or its dtype is unsupported.
 */
void WriteInts(vart::NpuTensor& dst, const int64_t* data, size_t count);

/**
 * @brief Zero @p dst, then write @p count fp32 values in its dtype.
 * @param dst Destination tensor. Its host address must be set.
 * @param data Source fp32 values. Read only for the values that fit in @p dst.
 * @param count Number of values offered. Writing stops at the tensor length.
 * @throws std::runtime_error when @p dst has no host address or its dtype is unsupported.
 */
void WriteFloats(vart::NpuTensor& dst, const float* data, size_t count);

/**
 * @brief Copy one row of @p width elements between tensors, converting dtype.
 *
 * Layout is row-major. The source and destination element types may differ.
 * A matching dtype is a byte copy.
 *
 * @param src Source tensor.
 * @param srcRow Row to read. Row 0 is the first row.
 * @param dst Destination tensor.
 * @param dstRow Row to write.
 * @param width Elements in the row.
 * @throws std::runtime_error when either tensor has no host address, the row
 *         falls outside either tensor, or a dtype is unsupported.
 */
void CopyFloatRow(const vart::NpuTensor& src, int srcRow, vart::NpuTensor& dst, int dstRow, int width);

/**
 * @brief Read one element of a raw buffer as fp32.
 * @param src First byte of the buffer. Element @p index is read. The caller keeps it in range.
 * @param dtype Element type of @p src.
 * @param index Element index.
 * @return That element widened to fp32.
 * @throws std::runtime_error when @p dtype is unsupported.
 */
float ReadFloatElement(const void* src, vart::DataType dtype, size_t index);

/**
 * @brief Copy @p count elements, converting dtype.
 *
 * Offsets are in elements, not bytes. A matching dtype is a byte copy.
 *
 * @param src Source tensor.
 * @param srcOffset First source element.
 * @param dst Destination tensor.
 * @param dstOffset First destination element.
 * @param count Elements to copy.
 * @throws std::runtime_error when either tensor has no host address, the range
 *         falls outside either tensor, or a dtype is unsupported.
 */
void CopyElements(const vart::NpuTensor& src, size_t srcOffset, vart::NpuTensor& dst, size_t dstOffset,
                  size_t count);
