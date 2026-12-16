# llm_sampler

<!--
## Copyright and license statement

Copyright (C) 2025-2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
[http://www.apache.org/licenses/LICENSE-2.0](http://www.apache.org/licenses/LICENSE-2.0).

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

A standalone C++17 library that provides token-sampling strategies for LLM inference pipelines.

After each prefill or decode step, the model outputs a vector of logits whose length equals the vocabulary size. The sampler selects the next token id from these logits using the configured algorithm. It first adjusts the logits with the repetition penalty, no-repeat-ngram and temperature settings, then picks a token: `GreedySampler` takes the highest logit,
and `TopKSampler` and `TopPSampler` draw at random from the most likely candidates. Greedy output is
deterministic. The random samplers repeat exactly when given a fixed seed. `vart_llm`, `vart_llm_server`
and `vart_vlm` all use this library through `llm_context`, which picks the sampler from
`sampler-config.sampler` in the JSON config.

## Samplers

All samplers derive from `ISampler` and implement three pure-virtual methods:

```cpp
std::string GetName() const;         // e.g. "Greedy", "Top-K"
std::string GetValueString() const;  // current setting as text, may be empty
int32_t     Sample(const std::vector<float>&   logits,
                   const SamplerParams&         params,
                   const std::vector<int32_t>& generatedTokens);
```

`ISampler` also provides a non-virtual `Draw()`, which `llm_context` uses for every generated token:

```cpp
SampleResult Draw(const std::vector<float>&   logits,
                  const SamplerParams&         params,
                  const std::vector<int32_t>& generatedTokens);
```

Neither method modifies the caller's `logits`.

**`Sample()`** works on a copy of the logits and applies these steps before selecting a token:

1. **Repetition penalty**: when `repetitionPenalty != 1.0` and `generatedTokens` is non-empty. A token is
   penalized once for each time it appears in `generatedTokens`.
2. **No-repeat-ngram**: when `noRepeatNgram >= 2` and `generatedTokens` is non-empty.
3. **Temperature**: when `temperature != 1.0` and `> 0`. Only the random samplers apply it.
   `GreedySampler` skips it because dividing by a positive constant does not change the argmax.

The samplers then differ only in the final step: argmax for `GreedySampler`, or a softmax draw after top-K
or top-P truncation.

**`Draw()`** follows the llama.cpp order: repetition penalty (once per distinct token), no-repeat-ngram,
top-K, top-P, temperature, then a random draw. K and P come from `params.topK` and `params.topP`.
`temperature <= 0` or `topK == 1` selects the highest logit. When `params.logprobs` or
`params.topLogprobs > 0` is set, it also returns log probabilities computed from the raw logits.

The shared helpers (`ApplyRepetitionPenalty`, `ApplyNoRepeatNgram`, `ApplyTemperature`, `Softmax`) and
`Draw()` are implemented in `i_sampler.cpp`.

---

### GreedySampler

**Algorithm:** Argmax — returns the index of the highest (post-penalty) logit.

Applies repetition penalty and no-repeat-ngram (both from `SamplerParams`) to a
copy of the logits, then returns `argmax`. Temperature is **not** applied and no
softmax/RNG is involved, so the output is fully deterministic for a given set of
logits and generated-token history.

- **Use when:** you want reproducible, highest-confidence outputs.
- **Parameters:** none of its own; reads `repetitionPenalty` / `noRepeatNgram` from `SamplerParams` at call time.
- **`GetValueString()`:** empty string.

---

### TopKSampler

**Algorithm:** Top-K truncation followed by a weighted random draw.

1. Apply repetition penalty, no-repeat-ngram, then temperature to a copy of the logits.
2. Compute a numerically-stable softmax.
3. If `0 < k < vocab_size`: select the `k` highest-probability tokens with `std::nth_element` and draw one among them with `std::discrete_distribution`, weighted by their probabilities (the distribution normalizes its weights internally). Otherwise (**`k <= 0` or `k >= vocab_size`**) no truncation is applied — it samples from the full temperature-scaled softmax.

- **Use when:** you want to stop very low-probability tokens from being selected while keeping randomness among the top candidates.
- **Parameter:** `topK` (constructor). `> 0` enables truncation; `0` (or `>= vocab_size`) gives full-distribution temperature sampling.
- **`GetValueString()`:** `k=<topK>`.

---

### TopPSampler

**Algorithm:** Nucleus (top-P) truncation followed by a weighted random draw.

1. Apply repetition penalty, no-repeat-ngram, then temperature to a copy of the logits.
2. Compute a numerically-stable softmax.
3. If `0 < p < 1`: build a max-heap by probability (`std::make_heap`, `O(V)`) and pop the largest tokens, accumulating their mass, until the cumulative reaches `p`. Then draw one of those nucleus tokens with `std::discrete_distribution`, weighted by their probabilities (normalized internally). Otherwise (**`p <= 0` or `p >= 1`**) no truncation is applied.

Unlike top-K, the nucleus size adapts to the model's confidence: a peaked distribution yields a small nucleus; a flat distribution yields a larger one.

- **Use when:** you want adaptive truncation that handles both high- and low-entropy situations. Widely used in production LLM deployments.
- **Parameter:** `topP` (constructor) — threshold in `(0, 1)`. Typical values `0.9`–`0.95`; `0` or `1` disables truncation.
- **`GetValueString()`:** `p=<topP>`.

---

### Temperature, repetition penalty & no-repeat-ngram

Temperature, repetition penalty, and no-repeat-ngram are fields of `SamplerParams` that every sampler applies to the
logits on each `Sample()` call. For the sampling samplers (`TopKSampler` /
`TopPSampler`) the full pipeline is:

```
repetition penalty → no-repeat-ngram → temperature → softmax → (top-K/top-P) → sample
```

`GreedySampler` applies repetition penalty and no-repeat-ngram as well, but skips
temperature and the softmax/truncation (it just takes the argmax).

- `temperature` — divides every logit by `T` before softmax, when `T != 1.0` and `T > 0`. `< 1.0` sharpens the distribution (more greedy); `> 1.0` flattens it (more random).
- `repetitionPenalty` — for each already-generated token, divides its logit by the penalty when the logit is `>= 0` and multiplies it when `< 0` (no-op at `1.0`). Values `> 1.0` discourage repeating tokens.
- `noRepeatNgram` — when `>= 2`, any token that would complete a previously seen `(n-1)`-gram is banned by forcing its logit to a large negative value (`-1e30`, so its softmax probability becomes 0).

To get temperature-only (full-distribution) sampling, use `topk` with `topK = 0`
(or `topp` with `topP = 0`/`1`): the truncation step is skipped and the sampler
draws from the full temperature-scaled softmax.

### Determinism & seeding

`GreedySampler` is fully deterministic. The sampling samplers use a per-instance
`std::mt19937` seeded from `std::random_device` at construction. Call
`sampler->SetSeed(seed)` with a non-zero value for reproducible output; passing
`0` re-seeds from `std::random_device` (non-deterministic).

---

## Directory layout

```
sampler/
├── include/
│   ├── llm_sampler.hpp       # Public header; include this in application code
│   ├── i_sampler.hpp         # SamplerParams, SampleResult, ISampler; includes the sampler headers
│   ├── greedy_sampler.hpp    # GreedySampler
│   ├── topk_sampler.hpp      # TopKSampler
│   ├── topp_sampler.hpp      # TopPSampler
│   └── sampler_factory.hpp   # CreateSampler()
├── src/
│   ├── i_sampler.cpp         # Draw(), seeding and the shared helpers (penalties, temperature, Softmax)
│   ├── greedy_sampler.cpp
│   ├── topk_sampler.cpp
│   ├── topp_sampler.cpp
│   └── sampler_factory.cpp   # CreateSampler()
├── CMakeLists.txt
├── Makefile
└── README.md
```

## Quick start

```bash
# Build the shared library
make

```

## API usage

```cpp
#include <llm_sampler.hpp>
using namespace llm_sampler;

// Build logits from your LLM output layer
std::vector<float> logits = model.GetLogits();  // shape: [vocab_size]
std::vector<int32_t> generated;                 // previously generated tokens

SamplerParams params;
params.temperature       = 0.8f;
params.topK              = 50;
params.repetitionPenalty = 1.1f;

// Direct construction
TopKSampler sampler(50);
int32_t next_token = sampler.Sample(logits, params, generated);
generated.push_back(next_token);

// Or via factory (useful when sampler type is selected at runtime)
auto sampler2 = CreateSampler("topp", params);
next_token = sampler2->Sample(logits, params, generated);
```

### SamplerParams

| Field | Default | Description |
|-------|---------|-------------|
| `temperature` | `1.0f` | Scaling factor applied before softmax. Values in (0, 1) sharpen; > 1 flatten. |
| `topK` | `0` | Restrict sampling to the top-K tokens (0 = disabled). |
| `topP` | `0.0f` | Nucleus threshold — keep smallest set with cumulative mass ≥ P (0.0 = disabled). |
| `repetitionPenalty` | `1.0f` | Penalize previously generated tokens (1.0 = no effect). |
| `noRepeatNgram` | `0` | Ban tokens completing a previously seen n-gram (0/1 = disabled, ≥ 2 = n-gram size). |

### CreateSampler — recognized names

| Name strings | Sampler created |
|---|---|
| `"greedy"` | `GreedySampler` |
| `"topk"`, `"top-k"`, `"top_k"` | `TopKSampler(params.topK)` |
| `"topp"`, `"top-p"`, `"top_p"` | `TopPSampler(params.topP)` |

Name matching is case-insensitive.  Unknown names throw `std::invalid_argument`.

Temperature and repetition penalty are applied from `SamplerParams`
(`temperature`, `repetitionPenalty`, `noRepeatNgram`) by the top-K/top-P
samplers, not selected as standalone sampler names.

## License

Apache License 2.0 — see the [LICENSE](../../../../../../LICENSE) file at the repository root.
