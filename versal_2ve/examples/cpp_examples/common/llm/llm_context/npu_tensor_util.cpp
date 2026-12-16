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
#include "npu_tensor_util.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

namespace {

uint16_t Fp32ToBf16(float f) {
  uint32_t bits;
  std::memcpy(&bits, &f, sizeof(bits));
  return static_cast<uint16_t>(bits >> 16);
}

float Bf16ToFp32(uint16_t b) {
  uint32_t bits = static_cast<uint32_t>(b) << 16;
  float f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

float Fp16ToFp32(uint16_t h) {
  const uint32_t sign = static_cast<uint32_t>(h & 0x8000) << 16;
  uint32_t exp = (h & 0x7C00) >> 10;
  uint32_t mant = h & 0x03FF;
  uint32_t bits;
  if (exp == 0) {
    if (mant == 0) {
      bits = sign;
    } else {
      exp = 127 - 14;
      while ((mant & 0x0400) == 0) {
        mant <<= 1;
        --exp;
      }
      mant &= 0x03FF;
      bits = sign | (exp << 23) | (mant << 13);
    }
  } else if (exp == 31) {
    bits = sign | 0x7F800000 | (mant << 13);
  } else {
    bits = sign | ((exp + (127 - 15)) << 23) | (mant << 13);
  }
  float f;
  std::memcpy(&f, &bits, sizeof(f));
  return f;
}

uint16_t Fp32ToFp16(float f) {
  uint32_t bits;
  std::memcpy(&bits, &f, sizeof(bits));
  const uint32_t sign = (bits >> 16) & 0x8000;
  int32_t exp = static_cast<int32_t>((bits >> 23) & 0xFF) - 127 + 15;
  uint32_t mant = bits & 0x7FFFFF;
  if (exp <= 0) {
    return static_cast<uint16_t>(sign);
  }
  if (exp >= 31) {
    return static_cast<uint16_t>(sign | 0x7C00);
  }
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}


/* 2^24 is the largest integer magnitude float32 represents exactly. */
constexpr int64_t kExactFloatInt = int64_t{1} << 24;

float ExactFloat(int64_t value) {
  if (value > kExactFloatInt || value < -kExactFloatInt) {
    throw std::runtime_error("integer value is not exactly representable as float");
  }
  return static_cast<float>(value);
}

float ExactFloat(uint64_t value) {
  if (value > static_cast<uint64_t>(kExactFloatInt)) {
    throw std::runtime_error("integer value is not exactly representable as float");
  }
  return static_cast<float>(value);
}

int64_t CheckedInt64(float value) {
  const double v = value;
  /* double(int64 max) rounds to 2^63, so the upper test is exclusive. */
  if (v < static_cast<double>(std::numeric_limits<int64_t>::min()) ||
      v >= static_cast<double>(std::numeric_limits<int64_t>::max())) {
    throw std::runtime_error("float value is outside int64 range");
  }
  return static_cast<int64_t>(v);
}

int32_t CheckedInt32(float value) {
  const double v = value;
  if (v < static_cast<double>(std::numeric_limits<int32_t>::min()) ||
      v > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    throw std::runtime_error("float value is outside int32 range");
  }
  return static_cast<int32_t>(v);
}

int32_t CheckedInt32(int64_t value) {
  if (value < std::numeric_limits<int32_t>::min() || value > std::numeric_limits<int32_t>::max()) {
    throw std::runtime_error("integer value is outside int32 range");
  }
  return static_cast<int32_t>(value);
}

uint16_t CheckedUint16(int64_t value) {
  if (value < 0 || value > std::numeric_limits<uint16_t>::max()) {
    throw std::runtime_error("integer value is outside uint16 range");
  }
  return static_cast<uint16_t>(value);
}

uint8_t CheckedUint8(int64_t value) {
  if (value < 0 || value > std::numeric_limits<uint8_t>::max()) {
    throw std::runtime_error("integer value is outside uint8 range");
  }
  return static_cast<uint8_t>(value);
}

float ReadFloatAt(const void* src, vart::DataType dtype, size_t index) {
  switch (dtype) {
    case vart::DataType::BF16:
      return Bf16ToFp32(static_cast<const uint16_t*>(src)[index]);
    case vart::DataType::FP16:
      return Fp16ToFp32(static_cast<const uint16_t*>(src)[index]);
    case vart::DataType::FLOAT32:
      return static_cast<const float*>(src)[index];
    case vart::DataType::INT64:
      return ExactFloat(static_cast<const int64_t*>(src)[index]);
    case vart::DataType::UINT64:
      return ExactFloat(static_cast<const uint64_t*>(src)[index]);
    case vart::DataType::INT32:
      return ExactFloat(static_cast<int64_t>(static_cast<const int32_t*>(src)[index]));
    case vart::DataType::UINT32:
      return ExactFloat(static_cast<uint64_t>(static_cast<const uint32_t*>(src)[index]));
    case vart::DataType::INT16:
      return static_cast<float>(static_cast<const int16_t*>(src)[index]);
    case vart::DataType::UINT16:
      return static_cast<float>(static_cast<const uint16_t*>(src)[index]);
    case vart::DataType::INT8:
      return static_cast<float>(static_cast<const int8_t*>(src)[index]);
    case vart::DataType::UINT8:
    case vart::DataType::BOOLEAN:
      return static_cast<float>(static_cast<const uint8_t*>(src)[index]);
    default:
      throw std::runtime_error("unsupported tensor dtype");
  }
}

void WriteFloatAt(void* dst, vart::DataType dtype, size_t index, float value) {
  switch (dtype) {
    case vart::DataType::BF16:
      static_cast<uint16_t*>(dst)[index] = Fp32ToBf16(value);
      break;
    case vart::DataType::FP16:
      static_cast<uint16_t*>(dst)[index] = Fp32ToFp16(value);
      break;
    case vart::DataType::FLOAT32:
      static_cast<float*>(dst)[index] = value;
      break;
    case vart::DataType::INT64:
    case vart::DataType::UINT64:
      static_cast<int64_t*>(dst)[index] = CheckedInt64(value);
      break;
    case vart::DataType::INT32:
    case vart::DataType::UINT32:
      static_cast<int32_t*>(dst)[index] = CheckedInt32(value);
      break;
    case vart::DataType::INT16:
    case vart::DataType::UINT16:
      static_cast<uint16_t*>(dst)[index] = CheckedUint16(CheckedInt32(value));
      break;
    case vart::DataType::INT8:
    case vart::DataType::UINT8:
    case vart::DataType::BOOLEAN:
      static_cast<uint8_t*>(dst)[index] = CheckedUint8(CheckedInt32(value));
      break;
    default:
      throw std::runtime_error("unsupported tensor dtype");
  }
}

void WriteIntAt(void* dst, vart::DataType dtype, size_t index, int64_t value) {
  switch (dtype) {
    case vart::DataType::INT64:
    case vart::DataType::UINT64:
      static_cast<int64_t*>(dst)[index] = value;
      break;
    case vart::DataType::INT16:
    case vart::DataType::UINT16:
      static_cast<uint16_t*>(dst)[index] = CheckedUint16(value);
      break;
    case vart::DataType::BF16:
      static_cast<uint16_t*>(dst)[index] = Fp32ToBf16(ExactFloat(value));
      break;
    case vart::DataType::FP16:
      static_cast<uint16_t*>(dst)[index] = Fp32ToFp16(ExactFloat(value));
      break;
    case vart::DataType::FLOAT32:
      static_cast<float*>(dst)[index] = ExactFloat(value);
      break;
    case vart::DataType::INT32:
    case vart::DataType::UINT32:
      static_cast<int32_t*>(dst)[index] = CheckedInt32(value);
      break;
    case vart::DataType::INT8:
    case vart::DataType::UINT8:
    case vart::DataType::BOOLEAN:
      static_cast<uint8_t*>(dst)[index] = CheckedUint8(value);
      break;
    default:
      throw std::runtime_error("unsupported tensor dtype");
  }
}

size_t ElementSize(vart::DataType dtype) {
  switch (dtype) {
    case vart::DataType::BOOLEAN:
    case vart::DataType::INT8:
    case vart::DataType::UINT8:
      return 1;
    case vart::DataType::INT16:
    case vart::DataType::UINT16:
    case vart::DataType::BF16:
    case vart::DataType::FP16:
      return 2;
    case vart::DataType::INT32:
    case vart::DataType::UINT32:
    case vart::DataType::FLOAT32:
      return 4;
    case vart::DataType::INT64:
    case vart::DataType::UINT64:
      return 8;
    default:
      return 0;
  }
}

/* Same dtype on both sides is a plain byte copy. */
bool CopySameType(const void* sp, vart::DataType srcType, size_t srcOff, void* dp, vart::DataType dstType,
                  size_t dstOff, size_t count) {
  const size_t elem = ElementSize(srcType);
  if (srcType != dstType || elem == 0) return false;
  std::memcpy(static_cast<uint8_t*>(dp) + dstOff * elem, static_cast<const uint8_t*>(sp) + srcOff * elem,
              count * elem);
  return true;
}

}  // namespace

float ReadFloatElement(const void* src, vart::DataType dtype, size_t index) {
  return ReadFloatAt(src, dtype, index);
}

void ZeroTensor(vart::NpuTensor& dst) {
  void* ptr = dst.get_virtual_address();
  if (!ptr) {
    throw std::runtime_error("tensor '" + dst.get_info().name + "' has no host address");
  }
  std::memset(ptr, 0, dst.get_info().size_in_bytes);
}

void WriteInts(vart::NpuTensor& dst, const int64_t* data, size_t count) {
  void* ptr = dst.get_virtual_address();
  if (!ptr) {
    throw std::runtime_error("tensor '" + dst.get_info().name + "' has no host address");
  }
  const auto& info = dst.get_info();
  std::memset(ptr, 0, info.size_in_bytes);
  const size_t n = std::min(count, info.size);
  for (size_t i = 0; i < n; ++i) WriteIntAt(ptr, info.data_type, i, data[i]);
}

void WriteFloats(vart::NpuTensor& dst, const float* data, size_t count) {
  void* ptr = dst.get_virtual_address();
  if (!ptr) {
    throw std::runtime_error("tensor '" + dst.get_info().name + "' has no host address");
  }
  const auto& info = dst.get_info();
  std::memset(ptr, 0, info.size_in_bytes);
  const size_t n = std::min(count, info.size);
  for (size_t i = 0; i < n; ++i) WriteFloatAt(ptr, info.data_type, i, data[i]);
}

void CopyFloatRow(const vart::NpuTensor& src, int srcRow, vart::NpuTensor& dst, int dstRow, int width) {
  const void* sp = src.get_virtual_address();
  void* dp = dst.get_virtual_address();
  if (!sp || !dp) {
    throw std::runtime_error("CopyFloatRow: tensor has no host address");
  }
  if (srcRow < 0 || dstRow < 0 || width < 0) {
    throw std::runtime_error("CopyFloatRow: row is outside the tensor");
  }
  const size_t rowWidth = static_cast<size_t>(width);
  const size_t srcOff = static_cast<size_t>(srcRow) * rowWidth;
  const size_t dstOff = static_cast<size_t>(dstRow) * rowWidth;
  if (srcOff + rowWidth > src.get_info().size || dstOff + rowWidth > dst.get_info().size) {
    throw std::runtime_error("CopyFloatRow: row is outside the tensor");
  }
  if (CopySameType(sp, src.get_info().data_type, srcOff, dp, dst.get_info().data_type, dstOff,
                   rowWidth)) {
    return;
  }
  for (int i = 0; i < width; ++i) {
    const float value = ReadFloatAt(sp, src.get_info().data_type, srcOff + static_cast<size_t>(i));
    WriteFloatAt(dp, dst.get_info().data_type, dstOff + static_cast<size_t>(i), value);
  }
}

void CopyElements(const vart::NpuTensor& src, size_t srcOffset, vart::NpuTensor& dst, size_t dstOffset,
                  size_t count) {
  const void* sp = src.get_virtual_address();
  void* dp = dst.get_virtual_address();
  if (!sp || !dp) {
    throw std::runtime_error("CopyElements: tensor has no host address");
  }
  if (srcOffset + count > src.get_info().size || dstOffset + count > dst.get_info().size) {
    throw std::runtime_error("CopyElements: range is outside the tensor");
  }
  if (CopySameType(sp, src.get_info().data_type, srcOffset, dp, dst.get_info().data_type, dstOffset, count)) {
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    const float value = ReadFloatAt(sp, src.get_info().data_type, srcOffset + i);
    WriteFloatAt(dp, dst.get_info().data_type, dstOffset + i, value);
  }
}
