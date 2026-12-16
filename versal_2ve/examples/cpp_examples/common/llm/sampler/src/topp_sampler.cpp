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
#include <algorithm>
#include <numeric>
#include <random>
#include <string>
#include "topp_sampler.hpp"

namespace llm_sampler {

TopPSampler::TopPSampler(float topP) : m_topP(topP) {}

std::string TopPSampler::GetName() const {
  return "Top-P";
}

float TopPSampler::GetTopP() const {
  return m_topP;
}

std::string TopPSampler::GetValueString() const {
  return "p=" + std::to_string(m_topP);
}

int32_t TopPSampler::Sample(const std::vector<float>&   logits,
                            const SamplerParams&         params,
                            const std::vector<int32_t>& generatedTokens) {
  std::vector<float> processed = logits;

  if (params.repetitionPenalty != 1.0f && !generatedTokens.empty()) {
    ApplyRepetitionPenalty(processed, generatedTokens, params.repetitionPenalty);
  }
  if (params.noRepeatNgram >= 2 && !generatedTokens.empty()) {
    ApplyNoRepeatNgram(processed, generatedTokens, params.noRepeatNgram);
  }

  ApplyTemperature(processed, params.temperature);

  std::vector<float> probs = Softmax(processed);

  if (m_topP > 0.0f && m_topP < 1.0f) {
    std::vector<int> indices(probs.size());
    std::iota(indices.begin(), indices.end(), 0);

    /* Max-heap of token indices keyed by probability (largest on top). */
    const auto by_prob = [&probs](int a, int b) { return probs[a] < probs[b]; };
    std::make_heap(indices.begin(), indices.end(), by_prob);

    std::vector<int>   nucleus;  /* retained token ids */
    std::vector<float> weights;  /* their probabilities */
    float  cumulative = 0.0f;
    size_t heap_size  = indices.size();
    while (heap_size > 0) {
      /* Move the current largest to the back of the active range, then take it. */
      std::pop_heap(indices.begin(), indices.begin() + heap_size, by_prob);
      --heap_size;
      const int token = indices[heap_size];
      nucleus.push_back(token);
      weights.push_back(probs[token]);
      cumulative += probs[token];
      if (cumulative >= m_topP) {
        break;
      }
    }

    std::discrete_distribution<> dist(weights.begin(), weights.end());
    return static_cast<int32_t>(nucleus[static_cast<size_t>(dist(m_rng))]);
  }

  /* No truncation (P <= 0 or P >= 1): sample from the full softmax. */
  std::discrete_distribution<> dist(probs.begin(), probs.end());

  return static_cast<int32_t>(dist(m_rng));
}

}  // namespace llm_sampler
