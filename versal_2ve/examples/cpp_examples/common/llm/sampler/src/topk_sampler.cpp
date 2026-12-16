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
#include "topk_sampler.hpp"

namespace llm_sampler {

TopKSampler::TopKSampler(int topK) : m_topK(topK) {}

std::string TopKSampler::GetName() const {
  return "Top-K";
}

int TopKSampler::GetTopK() const {
  return m_topK;
}

std::string TopKSampler::GetValueString() const {
  return "k=" + std::to_string(m_topK);
}

int32_t TopKSampler::Sample(const std::vector<float>&   logits,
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

  if (m_topK > 0 && m_topK < static_cast<int>(probs.size())) {
    const size_t k = static_cast<size_t>(m_topK);

    /* Partition token indices so the K highest-probability ones occupy
     * [0, K) (unordered); the remaining indices are left untouched/unused. */
    std::vector<int> indices(probs.size());
    std::iota(indices.begin(), indices.end(), 0);
    std::nth_element(indices.begin(), indices.begin() + (k - 1), indices.end(),
                     [&probs](int a, int b) { return probs[a] > probs[b]; });

    /* Gather only the K kept weights and sample among them (O(K)). */
    std::vector<float> topk_weights(k);
    for (size_t i = 0; i < k; ++i) {
      topk_weights[i] = probs[indices[i]];
    }

    std::discrete_distribution<> dist(topk_weights.begin(), topk_weights.end());
    return static_cast<int32_t>(indices[static_cast<size_t>(dist(m_rng))]);
  }

  /* No truncation (K <= 0 or K >= vocab_size): sample from the full softmax. */
  std::discrete_distribution<> dist(probs.begin(), probs.end());

  return static_cast<int32_t>(dist(m_rng));
}

}  // namespace llm_sampler
