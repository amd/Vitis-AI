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

#include "i_sampler.hpp"

namespace llm_sampler {

/**
 * @brief Top-P (nucleus) sampler — samples from the smallest token set
 *        whose cumulative probability mass is >= P.
 *
 * After applying the shaping params (repetition penalty, no-repeat-ngram,
 * temperature) and a softmax, the nucleus is built by heapifying the tokens by
 * probability and popping the largest until the cumulative mass reaches P then a
 * token is drawn among the nucleus in proportion to their probabilities.
 * When P <= 0 or P >= 1 no truncation is applied and the full distribution is sampled.
 */
class TopPSampler : public ISampler {
 public:
  explicit TopPSampler(float topP = 0.9f);

  std::string GetName() const override;

  std::string GetValueString() const override;

  int32_t Sample(const std::vector<float>&   logits,
                 const SamplerParams&         params,
                 const std::vector<int32_t>& generatedTokens) override;

  float GetTopP() const;

 private:
  float m_topP;
};

}  // namespace llm_sampler
