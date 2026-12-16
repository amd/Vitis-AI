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
 * @file request_error.hpp
 * @brief OpenAI invalid_request_error thrown while a request body is read.
 */

#pragma once

#include <stdexcept>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

using json = nlohmann::ordered_json;

/* HTTP 400 invalid_request_error. param and code fill OpenAI error.param and error.code. */
struct RequestError : std::invalid_argument {
  RequestError(const std::string& message, std::string param_name, std::string error_code)
    : std::invalid_argument(message), param(std::move(param_name)), code(std::move(error_code)) {}
  std::string param;
  std::string code;
};

inline const char * json_type_name(const json& value) {
  if (value.is_null()) return "null";
  if (value.is_boolean()) return "a boolean";
  if (value.is_number_integer()) return "an integer";
  if (value.is_number()) return "a decimal";
  if (value.is_string()) return "a string";
  if (value.is_array()) return "an array";
  return "an object";
}

/* Scalars as OpenAI prints them: strings in single quotes. */
inline std::string display_value(const json& value) {
  if (value.is_string()) return "'" + value.get<std::string>() + "'";
  if (value.is_array() || value.is_object()) return json_type_name(value);
  return value.dump();
}

[[noreturn]] inline void unsupported_param(const std::string& name) {
  throw RequestError("Unsupported parameter: '" + name + "' is not supported with this model.", name,
                     "unsupported_parameter");
}

[[noreturn]] inline void unsupported_value(const std::string& name, const json& value, const std::string& hint) {
  throw RequestError("Unsupported value: '" + name + "' does not support " + display_value(value) +
                     " with this model. " + hint, name, "unsupported_value");
}

[[noreturn]] inline void missing_param(const std::string& name) {
  throw RequestError("Missing required parameter: '" + name + "'.", name, "missing_required_parameter");
}

[[noreturn]] inline void invalid_type(const std::string& name, const json& value, const std::string& expected) {
  throw RequestError("Invalid type for '" + name + "': expected " + expected + ", but got " +
                     json_type_name(value) + " instead.", name, "invalid_type");
}

/* supported is a list such as "'a', 'b', and 'c'". */
[[noreturn]] inline void invalid_value(const std::string& name, const json& value, const std::string& supported) {
  throw RequestError("Invalid value: " + display_value(value) + ". Supported values are: " + supported + ".", name,
                     "invalid_value");
}

/* The string field obj[key]. param names it in the error. */
inline std::string require_string(const json& obj, const char * key, const std::string& param) {
  if (!obj.contains(key)) missing_param(param);
  if (!obj.at(key).is_string()) invalid_type(param, obj.at(key), "a string");
  return obj.at(key).get<std::string>();
}
