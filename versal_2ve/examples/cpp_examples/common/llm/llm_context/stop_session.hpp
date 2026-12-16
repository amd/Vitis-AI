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

#include <string>
#include <vector>

/**
 * @brief Holds a token piece that is a prefix of a configured stop string.
 *
 * A stop string may be split across tokens. Pieces that cannot yet be shown
 * are kept in the buffer until the next piece completes or breaks the prefix.
 */
class StopSession {
 public:
  explicit StopSession(std::vector<std::string> stops);

  /** @brief Append one token's text. Sets @p matched when a stop completes. */
  std::string Push(const std::string& piece, bool& matched);

  /** @brief Text held because it is a prefix of a stop string. */
  std::string Release();

  const std::string& Buffer() const { return buffer_; }

 private:
  size_t HoldLength() const;

  std::vector<std::string> stops_;
  std::string buffer_;
  size_t emitted_ = 0;
};
