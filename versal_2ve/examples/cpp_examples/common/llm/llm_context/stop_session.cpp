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
#include "stop_session.hpp"

#include <algorithm>

StopSession::StopSession(std::vector<std::string> stops) : stops_(std::move(stops)) {
  stops_.erase(std::remove_if(stops_.begin(), stops_.end(),
                              [](const std::string& stop) { return stop.empty(); }),
               stops_.end());
}

size_t StopSession::HoldLength() const {
  size_t hold = 0;
  for (const std::string& stop : stops_) {
    if (stop.empty()) continue;
    const size_t longest = stop.size() - 1;
    const size_t limit = std::min(longest, buffer_.size());
    for (size_t len = limit; len > hold; --len) {
      if (buffer_.compare(buffer_.size() - len, len, stop, 0, len) == 0) {
        hold = len;
        break;
      }
    }
  }
  return hold;
}

std::string StopSession::Push(const std::string& piece, bool& matched) {
  matched = false;
  buffer_ += piece;
  /* One piece can complete several stops; cut at the earliest one in the buffer. */
  size_t at = std::string::npos;
  for (const std::string& stop : stops_) at = std::min(at, buffer_.find(stop));
  if (at != std::string::npos) {
    matched = true;
    const size_t from = std::min(emitted_, at);
    const std::string visible = buffer_.substr(from, at - from);
    buffer_.resize(at);
    emitted_ = buffer_.size();
    return visible;
  }
  const size_t hold = HoldLength();
  const size_t visible_end = buffer_.size() - hold;
  if (visible_end <= emitted_) return {};
  const std::string visible = buffer_.substr(emitted_, visible_end - emitted_);
  emitted_ = visible_end;
  return visible;
}

std::string StopSession::Release() {
  if (emitted_ >= buffer_.size()) return {};
  std::string held = buffer_.substr(emitted_);
  emitted_ = buffer_.size();
  return held;
}
