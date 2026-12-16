# VART LLM Application

<!--
## Copyright and license statement

Copyright (C) 2025-2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
[http://www.apache.org/licenses/LICENSE-2.0](http://www.apache.org/licenses/LICENSE-2.0).

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

Note: Example model names, JSON files, and commands are for reference only. Modify them for your compiled models and board.

> **Note:** `vart_llm` is supported only on the VEK385 Rev-B board.

This is a C++ reference application built on `VART-ML` that runs a large language model on Versal AI Edge (VEK385 / VE2) through the `VART-ML` public API (`vart::LlmRunnerFactory::create_runner` + `vart::LlmRunner::execute`). It uses the shared tokenizer and sampler libraries from `../common/llm`, and the generation context in `../common/llm/llm_context`. It adds a selectable chat prompt template and configurable sampling. The application accepts a JSON configuration as input, allowing it to be properly configured for different models.

For details about the JSON configuration schema, please refer to [json_configs/README.md](json_configs/README.md).

---

## Key Features

- **VART-ML LLM runner**:
  - Drives `RunnerType::VAIML` through the `vart::LlmRunner` public API
  - Prefill + decode graphs exposed as a single merged `get_tensors_info()` list whose names carry a `prefill_` / `decode_` prefix; the app splits by prefix and feeds exactly one phase per `execute()` call (selected via `set_llm_phase()`)

- **Generation pipeline**:
  - Batch prefill: the whole prompt is processed in a single `[1, chunk]` execute; the last prompt token's logits are read from the correct row. A prompt longer than the model's maximum sequence length is refused as context full, not split
  - Resident-KV decode: one token per `execute()`. The runner keeps the KV cache between tokens
  - Batched execution: allocates and passes `get_batch_size()` tensor sets to `execute()` (all batch slots filled identically; logits read from batch 0)
  - Multi-turn: the runner keeps the KV cache between prompts. The first prompt carries the system prompt and the full template preamble; later prompts send the end-of-turn token that closes the previous reply (for example `<|im_end|>` or `<|eot_id|>`) and the new user/assistant markers. `/clear` drops the KV cache and starts a new conversation

- **Prompt templates**:
  - Selectable chat templates: `chatml`, `qa`, `deepseek`, `llama3`, `olmo`, `raw`

- **Sampling** (via the shared `llm_sampler` library):
  - Samplers: `greedy`, `top-k=<K>`, `top-p=<P>`
  - Shaping params applied to the selected sampler: `temperature`, `rep-penalty`, `no-repeat-ngram`

- **Interactive REPL**:
  - Without `--prompt`, reads one prompt per line from stdin and prints the generated response; the loop exits when the user enters an empty line or sends EOF (Ctrl-D). `/clear` starts a new conversation and a full context does not exit the session.
  - With `--prompt` / `-p`, generates a reply for that text and exits.

## Usage

```bash
vart_llm --app-config <config json file> [--prompt <text>] [--stream]
```

### Arguments

| Option             | Required | Default                                        | Description                                                                                                                                                       |
| ------------------ | -------- | ---------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `--app-config, -c` | Optional | `/etc/vai/vart_llm/json_configs/vart_llm.json` | Path to the configuration JSON file describing the model, tokenizer, and sampler.                                                                                 |
| `--log-level, -l`  | Optional | `2`                                            | Application log level. Accepted values: `0` NONE, `1` ERROR, `2` WARNING (default), `3` RESULT, `4` FIXME, `5` INFO, `6` DEBUG.                                    |
| `--prompt, -p`     | Optional | —                                              | Run this prompt once and exit. When omitted, the application starts the interactive session. Both use the same `max-new-tokens` and `llm-kvcache-shift` values. |
| `--stream`         | Optional | off                                            | Print each decoded piece as it is generated. The pieces join to the full reply.                                                                                  |
| `--help, -h`       | Optional | —                                              | Print the help message and exit.                                                                                                                                  |

### Input

With `--prompt` / `-p`, the application generates a reply for that text and exits. Without it, the application runs as an interactive REPL: after the model loads, it reads one prompt per line from stdin. The first prompt is wrapped in the configured chat template (`tokenizer-config.prompt-format`) and tokenized by the HuggingFace-format tokenizer before generation. Later prompts send only the new turn. `/clear` drops the KV cache, and `/clear <prompt>` clears and then runs that prompt. Submit an empty line or press Ctrl-D to exit. Ctrl+C during generation stops that reply and prints `Reply stopped.`; the text generated so far stays in the conversation. Ctrl+C at the prompt exits the application.

### Output

Each prompt prints `[User Prompt] <prompt>` and then `[Response] <text>`. By default, the full text is printed once generation completes. With `--stream`, each decoded piece is printed as it is generated. A line with the prefill and decode token counts, times, and tokens per second follows every reply.

Generation stops at an end-of-sequence token, at `max-new-tokens` (default `-1`, which decodes until the context window is full), or when the context window is full (`max_sequence_length` from the model config), unless `llm-kvcache-shift` is configured. The application prints a short message when a reply ends at the token limit or the context window, or when a turn is not added because the context is full. Per-generation details are logged at INFO (`--log-level 5`).

## Build

1. Source the Vitis AI SDK for Versal AI Edge Series Gen 2 environment:

```bash
source /path/to/sdk/environment-setup-cortexa72-cortexa53-amd-linux
```

2. Build the application:

```bash
make all
```

The resulting binary is `vart_llm`. The build also compiles the shared tokenizer and sampler libraries under `../common/llm`.

3. To clean build artifacts:

```bash
make clean
```

## Running on the Board

### Prerequisites

Before running the commands below, finish board setup for your platform, program the required PL and AI Engine overlay on the board, and configure the runtime environment for your image (including `LD_LIBRARY_PATH`). The following runtime components are required:

- `vart-ml` ≥ 0.5.
- `boost_program_options` (CLI) and Boost property-tree (JSON parsing).
- A tokenizer in **HuggingFace format** (`tokenizer.json` + `tokenizer_config.json`) in the tokenizer directory.

The examples below use a JSON config available in the rootfs. For details about the JSON configuration schema, refer to [json_configs/README.md](json_configs/README.md).

> **Note:** Only the JSON config is installed in the rootfs, not the LLM model. Before you run the application, replace the placeholders in `inference-config.model-file` (`<path to LLM model .rai>`) and `tokenizer-config.tokenizer-path` (the HuggingFace-format directory that holds `tokenizer.json` and `tokenizer_config.json`).

### Example commands

- **Run with default options**:
  ```bash
  vart_llm --app-config /etc/vai/vart_llm/json_configs/vart_llm.json
  ```

- **Run with a more verbose log level (INFO)** — to log per-generation details:
  ```bash
  vart_llm --app-config /etc/vai/vart_llm/json_configs/vart_llm.json --log-level 5
  ```

- **Run one prompt and exit**:
  ```bash
  vart_llm --app-config /etc/vai/vart_llm/json_configs/vart_llm.json --prompt "What is 2+2?"
  ```

- **Stream the reply as it is generated**:
  ```bash
  vart_llm --app-config /etc/vai/vart_llm/json_configs/vart_llm.json --stream
  ```

- **Print help and exit**:
  ```bash
  vart_llm --help
  ```

## Configuration JSON Guide

For more detailed information about the JSON configuration schema, refer to [json_configs/README.md](json_configs/README.md).

