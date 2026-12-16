# LLM Inference Configuration JSON Guide

<!--
## Copyright and license statement

Copyright (C) 2025-2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
[http://www.apache.org/licenses/LICENSE-2.0](http://www.apache.org/licenses/LICENSE-2.0).

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->


This document explains the structure and usage of the `vart_llm.json` file for configuring an LLM generation session.

## Overview

The JSON file contains an object with three sub-trees that describe how the model is loaded, how prompts are formatted / tokenized, and how the next token is sampled.

Field requirements:

- Always required: `inference-config.model-file`
- Optional: everything else (each key falls back to the default listed below)

Let us consider the following example configuration for an OLMo-style model.

## JSON Structure Example

```json
{
  "inference-config": {
    "model-file": "/mnt/.../<model dir>",
    "in-tensor-names": {
      "input-ids": "input_ids",
      "attention-mask": "attention_mask"
    },
    "out-tensor-names": {
      "logits": "logits"
    },
    "runner-options": {
      "ai-analyzer-profiling": false,
      "input-tensor-type": "CPU",
      "output-tensor-type": "HW",
      "llm-kvcache-shift": {
        "llm-kv-n-keep": -1,
        "llm-kv-n-discard": 0
      }
    }
  },
  "tokenizer-config": {
    "tokenizer-path": "/mnt/.../<model dir>",
    "prompt-format": "olmo",
    "system-prompt": ""
  },
  "sampler-config": {
    "sampler": "greedy",
    "seed": 0,
    "rep-penalty": 1.0,
    "no-repeat-ngram": 0
  }
}
```

## Description of JSON Fields

### Description of `inference-config` Object

| Field                 | Type   | Default | Description                                                                                     |
| --------------------- | ------ | ------- | ----------------------------------------------------------------------------------------------- |
| `model-file`          | String |         | Path to the model file including the `model.rai` name; its parent directory must contain the compiled VAIML artifacts (**required**). |
| `max-new-tokens`      | Integer | `-1`   | Reply budget. `-1` (or absent) decodes until the context window is full. |
| `in-tensor-names`     | Object | See below | Logical input name. |
| `out-tensor-names`    | Object | See below | Logical output name. |
| `runner-options`      | Object | See below | Options forwarded to `create_runner`. |

#### Description of `in-tensor-names` and `out-tensor-names`

These maps are application options. A logical name is the key. The value is the unprefixed compiled tensor name. The compiled model lists each tensor twice, once with a `prefill_` prefix and once with a `decode_` prefix, one for each phase. Write the name without the prefix, for example `logits` for `prefill_logits` and `decode_logits`. Per-tensor type overrides use the prefixed name, as described in [Per-phase tensor types](#per-phase-tensor-types). `input-ids` and `attention-mask` are inputs. `logits` is the output the sampler reads. The application forwards the resolved values to `LlmRunner`, which still requires `input_ids_name`, `attention_mask_name`, and `logits_name`.

| Field | Map | Type | Default | Description |
| ----- | --- | ---- | ------- | ----------- |
| `input-ids` | `in-tensor-names` | String | `input_ids` | Token-id input. |
| `attention-mask` | `in-tensor-names` | String | `attention_mask` | Attention-mask input. |
| `logits` | `out-tensor-names` | String | `logits` | Logits output. |

#### Description of `runner-options` Object

| Field                  | Type    | Default | Description                                                     |
| ---------------------- | ------- | ------- | ------------------------------------------------------------- |
| `ai-analyzer-profiling`| Bool    | `false` | Forwarded to `create_runner`; enables AI Analyzer profiling.  |
| `input-tensor-type`    | String  | `CPU`   | Exchange type for all input tensors: `HW` (XRT-BO zero-copy) or `CPU` (host buffers). Passed to `create_runner` as `input_tensor_type`. |
| `output-tensor-type`   | String  | `HW`    | Exchange type for all output tensors. `HW` binds hardware-native logits BOs directly. Passed to `create_runner` as `output_tensor_type`. |
| `tensor-type-overrides`| Object  | (absent) | Per-tensor exchange-type overrides. Each key is a `create_runner` option name, `input_tensor_type.<tensor>` or `output_tensor_type.<tensor>`, and each value is `HW` or `CPU`. See [Per-phase tensor types](#per-phase-tensor-types). |
| `config-file`          | String  | (unset) | Path to a Vitis AI config JSON whose `vaiml_config` carries runtime-only options. Passed to `create_runner` as `config_json`. A missing file is an error. |
| `llm-kvcache-shift`    | Object  | (absent) | KV-cache shift settings. Present turns on KV-cache shift; absent leaves it off. See [KV-cache management](#kv-cache-management). |

##### Per-phase tensor types

`input-tensor-type` and `output-tensor-type` apply to every tensor. `tensor-type-overrides` changes one tensor. The LLM exposes each tensor once per phase, with a `prefill_` or `decode_` prefix on the compiled name, so a phase can use a different type from the other. For the default `logits` output, the names are `prefill_logits` and `decode_logits`; for `input-ids` they are `prefill_input_ids` and `decode_input_ids`. A phase without an exact entry uses the global `input-tensor-type` or `output-tensor-type`. An entry without the prefix, such as `output_tensor_type.logits`, is not a fallback for either phase, and a name that is not in the model makes runner creation fail.

For example, to keep outputs on HW and read only the prefill logits on CPU:

```json
"runner-options": {
  "input-tensor-type": "CPU",
  "output-tensor-type": "HW",
  "tensor-type-overrides": {
    "output_tensor_type.prefill_logits": "CPU"
  }
}
```

In this example, `prefill_logits` is exchanged as CPU and `decode_logits` as HW, because `decode_logits` has no entry and uses the global `output-tensor-type`.

The same rules apply to inputs. Each phase is exchanged in its own type:

```json
"tensor-type-overrides": {
  "input_tensor_type.prefill_input_ids": "CPU",
  "input_tensor_type.decode_input_ids": "HW"
}
```

Here `prefill_input_ids` is exchanged as CPU and `decode_input_ids` as HW.

##### KV-cache management

The runner keeps the KV cache between prompts, so later prompts send only the new turn. Without `llm-kvcache-shift`, the reply stops when the context window is full, and later prompts are not processed. Use `/clear` to process new prompts again; this drops all previous context. With `llm-kvcache-shift`, the runner shifts the KV cache when the window is full: it keeps the first `llm-kv-n-keep` tokens and drops `llm-kv-n-discard` of the tokens after them, so the conversation can continue. Part of the previous context is kept, which helps later responses stay consistent with the conversation. A positive `max-new-tokens` is then the whole reply budget, so a reply can also continue past the end of the window. With `max-new-tokens` `-1`, a reply still stops when the window is full.

| Field | Type | Default | Description |
| ----- | ---- | ------- | ----------- |
| `llm-kvcache-shift` | Object | (absent) | Present turns on KV-cache shift. Forwarded to `create_runner` as `llm_kvcache_shift` (true when present, false when absent). Must be an object. |
| `llm-kvcache-shift.llm-kv-n-keep` | Integer | `-1` | Tokens kept at the start of the cache on a shift. `-1` keeps the first prompt. Forwarded to `create_runner` as `llm_kv_n_keep`. |
| `llm-kvcache-shift.llm-kv-n-discard` | Integer | `0` | Tokens dropped on a shift. `0` drops half of the tokens after the kept ones. Forwarded to `create_runner` as `llm_kv_n_discard`. |

For example, to keep the first prompt and drop half of the rest on each shift:

```json
"runner-options": {
  "llm-kvcache-shift": {
    "llm-kv-n-keep": -1,
    "llm-kv-n-discard": 0
  }
}
```

An empty object, `"llm-kvcache-shift": {}`, turns on the shift with these defaults.

See [runner_options.md](../../../docs/runner_options.md) for the full `runner-options` schema (fields, defaults, NPU column placement, and auto-placement policy).

### Description of `tokenizer-config` Object

> **Note:** The tokenizer must be provided in **HuggingFace format**. The directory referenced by `tokenizer-path` (or `model-file` when `tokenizer-path` is absent) must contain a `tokenizer.json` and a `tokenizer_config.json`.

| Field            | Type   | Default    | Description                                                                      |
| ---------------- | ------ | ---------- | -------------------------------------------------------------------------------- |
| `tokenizer-path` | String | `model-file` | Tokenizer directory (HuggingFace format: must contain `tokenizer.json` and `tokenizer_config.json`). Defaults to `inference-config.model-file` when absent. |
| `prompt-format`  | String | `chatml`   | Chat prompt template: `chatml` \| `qa` \| `deepseek` \| `llama3` \| `olmo` \| `raw`. |
| `system-prompt`  | String | `""` | System prompt added on the first turn. `chatml`, `llama3`, and `olmo` write a system block, `deepseek` writes it and a blank line before the user text, and `qa` and `raw` put it and a blank line at the start of the first user message, as llama.cpp does. Only `chatml` and `llama3` add anything when it is `""`. |

### Description of `sampler-config` Object

| Field             | Type    | Default  | Description                                                                                              |
| ----------------- | ------- | -------- | ------------------------------------------------------------------------------------------------------- |
| `sampler`         | String  | `greedy` | Sampler: `greedy` \| `top-k=50` \| `top-p=0.9`.                                                          |
| `seed`            | Integer | `0`      | RNG seed for stochastic samplers (`0` = non-deterministic).                                              |
| `temperature`     | Float   | `1.0`    | Temperature scaling applied to the selected sampler (`1.0` = disabled).                                  |
| `rep-penalty`     | Float   | `1.0`    | Repetition penalty applied to the selected sampler (`1.0` = disabled).                                   |
| `no-repeat-ngram` | Integer | `0`      | Ban repeating n-grams of this size (`0`/`1` = disabled).                                                 |
