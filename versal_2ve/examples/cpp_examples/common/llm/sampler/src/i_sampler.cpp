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
#include <cerrno>
#include <cfenv>
#include <cmath>
#include <limits>
#include <numeric>
#include "i_sampler.hpp"

/* Large negative logit assigned to a banned token so it is effectively
 * excluded from sampling (softmax(exp(-1e30)) -> 0). */
#define BANNED_TOKEN_LOGIT (-1e30f)

/* Smallest exponent passed to exp(); e^-80 (~1.8e-35) is still a normal float and negligible
 * against a softmax total >= 1, so smaller exponents are treated as 0. */
#define MIN_EXP_ARG (-80.0f)

namespace llm_sampler {

namespace {

/** @brief Token id as a vector index; negative ids map to 0. */
size_t Index(int32_t id) {
  if (id < 0) return 0;
  return static_cast<size_t>(id);
}

/** @brief @p it moved forward by @p steps without a signed offset. */
template <class It>
It Advance(It it, size_t steps) {
  for (size_t i = 0; i < steps; ++i) ++it;
  return it;
}

/** @brief exp(@p x) for x = logit - max_logit <= 0, so it cannot overflow.
 *  Terms below e^MIN_EXP_ARG return 0, so it cannot underflow. A range error also returns 0. */
float ExpNonPositive(float x) {
  if (!(x > MIN_EXP_ARG)) return 0.0f;
  errno = 0;
  std::feclearexcept(FE_ALL_EXCEPT);
  const float result = std::exp(x);
  if ((math_errhandling & MATH_ERREXCEPT) != 0 &&
      std::fetestexcept(FE_INVALID | FE_OVERFLOW | FE_UNDERFLOW) != 0) {
    return 0.0f;
  }
  return result;
}

}  // namespace

ISampler::ISampler() : m_rng(std::random_device{}()) {}

void ISampler::SetSeed(uint32_t seed) { m_rng.seed(seed); }

void ISampler::ApplyTemperature(std::vector<float>& logits, float temperature) {
  if (temperature != 1.0f && temperature > 0.0f) {
    for (float& logit : logits) {
      logit /= temperature;
    }
  }
}

void ISampler::ApplyRepetitionPenalty(std::vector<float>&         logits,
                                      const std::vector<int32_t>& generatedTokens,
                                      float                        penalty) {
  if (penalty == 1.0f)
    return;

  for (int32_t token : generatedTokens) {
    if (token < 0 || Index(token) >= logits.size()) continue;
    float& logit = logits[Index(token)];
    if (logit < 0.0f) {
      logit *= penalty;
    } else {
      logit /= penalty;
    }
  }
}

void ISampler::ApplyNoRepeatNgram(std::vector<float>&         logits,
                                  const std::vector<int32_t>& generatedTokens,
                                  int                          n) {
  std::vector<int32_t> bans;
  CollectNgramBans(generatedTokens, n, logits.size(), bans);
  for (int32_t ban : bans) logits[Index(ban)] = BANNED_TOKEN_LOGIT;
}

void ISampler::CollectNgramBans(const std::vector<int32_t>& generatedTokens, int n, size_t vocab,
                                std::vector<int32_t>& bans) {
  bans.clear();
  if (n < 2) return;
  const size_t len = static_cast<size_t>(n) - 1;  // length of the prefix to match
  const size_t L = generatedTokens.size();
  if (L <= len) return;

  const size_t prefix = L - len;  // start of the last len tokens
  for (size_t i = 0; i + len < L; ++i) {
    size_t k = 0;
    while (k < len && generatedTokens[i + k] == generatedTokens[prefix + k]) ++k;
    if (k < len) continue;
    const int32_t ban = generatedTokens[i + len];
    if (ban >= 0 && Index(ban) < vocab) bans.push_back(ban);
  }
  std::sort(bans.begin(), bans.end());
  bans.erase(std::unique(bans.begin(), bans.end()), bans.end());
}

std::vector<float> ISampler::Softmax(const std::vector<float>& logits) {
  if (logits.empty()) {
    return {};
  }

  std::vector<float> probs(logits.size());

  // Subtract max for numerical stability
  float max_logit = *std::max_element(logits.begin(), logits.end());

  float sum_exp = 0.0f;
  for (size_t i = 0; i < logits.size(); ++i) {
    probs[i] = std::exp(logits[i] - max_logit);
    sum_exp += probs[i];
  }

  if (sum_exp > 0.0f) {
    for (float& p : probs) {
      p /= sum_exp;
    }
  }

  return probs;
}

SampleResult ISampler::Draw(const std::vector<float>& logits, const SamplerParams& params,
                            const std::vector<int32_t>& generatedTokens) {
  SampleResult result;
  if (logits.empty()) return result;

  BuildOverrides(logits, params, generatedTokens);
  if (params.temperature <= 0.0f || params.topK == 1) {
    SelectTop(logits, 1);
    result.id = m_candidates.front().id;
  } else {
    result.id = DrawFromCandidates(logits, params);
  }
  if (params.logprobs || params.topLogprobs > 0) FillLogprobs(logits, params.topLogprobs, result);
  return result;
}

void ISampler::BuildOverrides(const std::vector<float>& logits, const SamplerParams& params,
                              const std::vector<int32_t>& generatedTokens) {
  const size_t vocab = logits.size();
  m_overrides.clear();

  /* Each distinct token is penalized once, however often it repeats. */
  if (params.repetitionPenalty != 1.0f) {
    m_seen.assign(generatedTokens.begin(), generatedTokens.end());
    std::sort(m_seen.begin(), m_seen.end());
    m_seen.erase(std::unique(m_seen.begin(), m_seen.end()), m_seen.end());
    for (int32_t id : m_seen) {
      if (id < 0 || Index(id) >= vocab) continue;
      const float raw = logits[Index(id)];
      m_overrides.push_back({id, raw < 0.0f ? raw * params.repetitionPenalty : raw / params.repetitionPenalty, 0.0f});
    }
  }

  CollectNgramBans(generatedTokens, params.noRepeatNgram, vocab, m_bans);
  if (m_bans.empty()) return;
  /* m_bans is sorted and unique, so without penalties it is the override list as is. */
  if (m_overrides.empty()) {
    for (int32_t id : m_bans) m_overrides.push_back({id, BANNED_TOKEN_LOGIT, 0.0f});
    return;
  }
  /* Bans come from generatedTokens, so each one already has a penalty entry; a ban wins. */
  for (int32_t id : m_bans) {
    auto it = std::lower_bound(m_overrides.begin(), m_overrides.end(), id,
                               [](const Candidate& c, int32_t value) { return c.id < value; });
    if (it != m_overrides.end() && it->id == id) it->logit = BANNED_TOKEN_LOGIT;
  }
}

void ISampler::SelectTop(const std::vector<float>& logits, size_t k) {
  auto by_logit = [](const Candidate& a, const Candidate& b) { return a.logit > b.logit; };
  auto is_override = [&](int32_t id) {
    return std::binary_search(m_overrides.begin(), m_overrides.end(), Candidate{id, 0.0f, 0.0f},
                              [](const Candidate& a, const Candidate& b) { return a.id < b.id; });
  };

  /* The top k after penalties lie within the top k + overrides of the raw logits. */
  const size_t want = std::min(k + m_overrides.size(), logits.size());
  m_candidates.clear();
  for (size_t i = 0; i < logits.size(); ++i) {
    const float value = logits[i];
    if (m_candidates.size() < want) {
      m_candidates.push_back({static_cast<int32_t>(i), value, 0.0f});
      std::push_heap(m_candidates.begin(), m_candidates.end(), by_logit);
    } else if (value > m_candidates.front().logit) {
      std::pop_heap(m_candidates.begin(), m_candidates.end(), by_logit);
      m_candidates.back() = {static_cast<int32_t>(i), value, 0.0f};
      std::push_heap(m_candidates.begin(), m_candidates.end(), by_logit);
    }
  }

  m_candidates.erase(std::remove_if(m_candidates.begin(), m_candidates.end(),
                                    [&](const Candidate& c) { return is_override(c.id); }),
                     m_candidates.end());
  m_candidates.insert(m_candidates.end(), m_overrides.begin(), m_overrides.end());
  const size_t keep = std::min(k, m_candidates.size());
  std::partial_sort(m_candidates.begin(), Advance(m_candidates.begin(), keep), m_candidates.end(),
                    by_logit);
  m_candidates.resize(keep);
}

int32_t ISampler::DrawFromCandidates(const std::vector<float>& logits, const SamplerParams& params) {
  const size_t vocab = logits.size();
  auto by_logit = [](const Candidate& a, const Candidate& b) { return a.logit > b.logit; };
  bool sorted = false;

  if (params.topK > 0 && static_cast<size_t>(params.topK) < vocab) {
    SelectTop(logits, static_cast<size_t>(params.topK));
    sorted = true;
  } else {
    m_candidates.resize(vocab);
    for (size_t i = 0; i < vocab; ++i) m_candidates[i] = {static_cast<int32_t>(i), logits[i], 0.0f};
    for (const Candidate& o : m_overrides) m_candidates[Index(o.id)].logit = o.logit;
  }

  /* Sets p to the softmax of the current candidate logits; falls back to greedy on non-finite logits. */
  auto normalize = [&]() {
    float max_logit = m_candidates.front().logit;
    if (!sorted) {
      for (const Candidate& c : m_candidates) max_logit = std::max(max_logit, c.logit);
    }
    double total = 0.0;
    for (Candidate& c : m_candidates) {
      c.p = ExpNonPositive(c.logit - max_logit);
      total += c.p;
    }
    if (!(total > 0.0)) {
      total = 0.0;
      for (Candidate& c : m_candidates) {
        c.p = (c.logit == max_logit) ? 1.0f : 0.0f;
        total += c.p;
      }
    }
    return total;
  };

  if (params.topP > 0.0f && params.topP < 1.0f) {
    const double total = normalize();
    /* Without top-k, sort only the head first and widen if the nucleus is larger. */
    size_t ready = m_candidates.size();
    if (!sorted) {
      ready = m_candidates.size() > 1024 ? 256 : m_candidates.size();
      std::partial_sort(m_candidates.begin(), Advance(m_candidates.begin(), ready), m_candidates.end(),
                        by_logit);
    }
    const double target = static_cast<double>(params.topP) * total;
    double mass = 0.0;
    size_t keep = m_candidates.size();
    for (size_t i = 0; i < m_candidates.size(); ++i) {
      if (i == ready) {
        std::sort(Advance(m_candidates.begin(), ready), m_candidates.end(), by_logit);
        ready = m_candidates.size();
      }
      mass += m_candidates[i].p;
      if (mass >= target) {
        keep = i + 1;
        break;
      }
    }
    m_candidates.resize(keep);
    sorted = true;
  }

  if (params.temperature != 1.0f) {
    for (Candidate& c : m_candidates) c.logit /= params.temperature;
  }

  const double total = normalize();
  std::uniform_real_distribution<double> uniform(0.0, 1.0);
  const double target = uniform(m_rng) * total;
  double running = 0.0;
  for (const Candidate& c : m_candidates) {
    running += c.p;
    if (running >= target) return c.id;
  }
  return m_candidates.back().id;
}

void ISampler::FillLogprobs(const std::vector<float>& logits, int topN, SampleResult& result) {
  const float max_logit = *std::max_element(logits.begin(), logits.end());
  double total = 0.0;
  for (float logit : logits) total += ExpNonPositive(logit - max_logit);
  /* total >= 1 (the max term is exp(0)) and log(total) <= log(vocab size), well inside the float range. */
  float log_norm = max_logit;
  if (total >= 1.0) {
    const double log_total = std::log(total);
    if (log_total <= static_cast<double>(std::numeric_limits<float>::max())) {
      log_norm += static_cast<float>(log_total);
    }
  }
  result.logprob = logits[Index(result.id)] - log_norm;
  if (topN <= 0) return;

  const size_t n = std::min(static_cast<size_t>(topN), logits.size());
  m_order.resize(logits.size());
  std::iota(m_order.begin(), m_order.end(), 0);
  std::partial_sort(m_order.begin(), Advance(m_order.begin(), n), m_order.end(),
                    [&](int32_t a, int32_t b) { return logits[Index(a)] > logits[Index(b)]; });
  result.top_logprobs.resize(n);
  for (size_t i = 0; i < n; ++i) {
    result.top_logprobs[i].id = m_order[i];
    result.top_logprobs[i].logprob = logits[Index(m_order[i])] - log_norm;
  }
}

}  // namespace llm_sampler
