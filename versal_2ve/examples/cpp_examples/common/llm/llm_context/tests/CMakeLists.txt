cmake_minimum_required(VERSION 3.18)
project(vart_llm_logits_tests LANGUAGES CXX)

# Only the public tensor metadata header is needed; no board or runtime library.
find_path(VART_INCLUDE_DIR vart/vart_npu_tensor.hpp REQUIRED)
add_executable(logits_util_test logits_util_test.cpp ../logits_util.cpp ../npu_tensor_util.cpp)
target_compile_features(logits_util_test PRIVATE cxx_std_17)
target_include_directories(logits_util_test PRIVATE "${VART_INCLUDE_DIR}")
if(MSVC)
  target_compile_options(logits_util_test PRIVATE /W4 /Gy)
  target_link_options(logits_util_test PRIVATE /OPT:REF)
else()
  target_compile_options(logits_util_test PRIVATE -Wall -Wextra -Wpedantic -ffunction-sections
                                                -fdata-sections)
  if(APPLE)
    target_link_options(logits_util_test PRIVATE -Wl,-dead_strip)
  else()
    target_link_options(logits_util_test PRIVATE -Wl,--gc-sections)
  endif()
endif()
# Discard unused NpuTensor operations from npu_tensor_util.cpp so these raw-buffer
# tests reuse production ReadFloatElement without requiring a runtime library.

enable_testing()
add_test(NAME logits_util_test COMMAND logits_util_test)
