# VART LLM Server Configuration JSON Guide

<!--
## Copyright and license statement

Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
[http://www.apache.org/licenses/LICENSE-2.0](http://www.apache.org/licenses/LICENSE-2.0).

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

This page lists the JSON fields. The shipped per-model files use placeholders for the model and tokenizer paths. Replace them with the paths on the board before the first reply. Open this page for the field reference, or when you add a model.

Start, copy, and the first curl are in [README.md](../README.md).

`make install` from `cpp_examples` stages this directory at `install/etc/vai/vart_llm_server/json_configs/`. [Running on the Board](../README.md#running-on-the-board) copies that tree to `/etc/vai/vart_llm_server/json_configs/` on the board. A `config` path is resolved next to the catalog file unless it is absolute.

## Server catalog

[server.json](server.json) lists every model `GET /v1/models` advertises. The startup model is the first entry whose `default` field is `true`. Later `default` entries are ignored.

```json
{
  "models": [
    {
      "id": "AMD-OLMo-1B-SFT-DPO_E2E",
      "config": "AMD-OLMo-1B-SFT-DPO_E2E.json",
      "default": true
    },
    {
      "id": "Llama3.2-1B_E2E",
      "config": "Llama3.2-1B_E2E.json"
    }
  ]
}
```

| Field | Type | Required | Description |
| --- | --- | --- | --- |
| `models` | array | yes | Models advertised by `GET /v1/models`. |
| `models[].id` | string | yes | OpenAI model id. Ids must be unique. |
| `models[].config` | string | yes | VART model JSON. Relative paths are resolved next to the catalog file. |
| `models[].default` | bool | one entry | `true` marks the model loaded at startup. The first `true` in file order wins. |

## Per-model configuration

Each `models[].config` file uses the same fields as [`vart_llm`](../../vart_llm/json_configs/README.md): `inference-config`, `tokenizer-config`, and `sampler-config`.

`tokenizer-config.system-prompt` is the default system prompt, `""` when the key is missing. A request with a `system` or `developer` message uses that message instead. Every prompt format adds the system prompt on the first turn, following llama.cpp's built-in templates. `chatml`, `llama3`, and `olmo` write a system block. `deepseek` writes it and a blank line before the first `<｜User｜>`. `qa` and `raw` have no system slot, so it goes at the start of the first user message, followed by a blank line. Except for `chatml` and `llama3`, an empty system prompt adds nothing. `/v1/completions` never adds a system prompt.

`in-tensor-names.input-ids`, `in-tensor-names.attention-mask`, and `out-tensor-names.logits` are forwarded to the runner as `input_ids_name`, `attention_mask_name`, and `logits_name`. Their values are the compiled tensor names without the `prefill_` or `decode_` prefix, for example `logits` for `prefill_logits` and `decode_logits`. KV-cache shift is `runner-options.llm-kvcache-shift`. The shipped files set `llm-kv-n-keep` to `-1` and `llm-kv-n-discard` to `0`. The old keys `llm_kvcache_shift`, `llm_kv_n_keep`, and `llm_kv_n_discard` are not read. Per-tensor and per-phase tensor types are set with `runner-options.tensor-type-overrides`, as described in [Per-phase tensor types](../../vart_llm/json_configs/README.md#per-phase-tensor-types).

Only these JSON files are installed on the board, not the models. Before you start the server, replace the placeholders for `model-file` (`<path to LLM model .rai>`) and `tokenizer-path` (the HuggingFace-format directory that holds `tokenizer.json` and `tokenizer_config.json`).

- [AMD-OLMo-1B-SFT-DPO_E2E.json](AMD-OLMo-1B-SFT-DPO_E2E.json)
- [Llama3.2-1B_E2E.json](Llama3.2-1B_E2E.json)

### Reasoning models

`tokenizer-config.reasoning-model` (bool, default `false`) flags a reasoning model: one that writes its thinking before the answer, ends the thinking with `</think>`, and may leave out the opening `<think>`. The server reads the flag when it loads the model, and the startup log prints it as `reasoning-model=1`. None of the shipped files set it. To flag a model, add the key to the `tokenizer-config` block of its per-model JSON:

```json
"tokenizer-config": {
  "tokenizer-path": "<path to tokenizer directory containing tokenizer.json and tokenizer_config.json>",
  "prompt-format": "<format>",
  "system-prompt": "",
  "reasoning-model": true
}
```

With `true`, a chat reply is reasoning up to `</think>`, whether or not it starts with `<think>`. With `false`, only a reply that starts with `<think>` is split. See [Request results](../README.md#request-results).
