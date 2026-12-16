# VART VLM Application

<!--
## Copyright and license statement

Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
[http://www.apache.org/licenses/LICENSE-2.0](http://www.apache.org/licenses/LICENSE-2.0).

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

Note: Example model names, JSON files, and commands are for reference only. Modify them for your compiled models and board.

> **Note:** `vart_vlm` is supported only on the VEK385 Rev-B board.

This is a C++ reference application built on `VART-ML` that demonstrates vision-language models on Versal AI Edge (VEK385 / VE2) devices. You enter a question (prompt), and the application returns the model's answer. A question can be about one still image, for example a photo with "What is in this picture?", or it can be text only, for example "What is the capital of France?". The application loads the model named by the JSON config, then prompts for an image path and a question on stdin. Leave the image path blank for a text-only question. To ask one question and exit, see [One-shot question](#one-shot-question). It uses the shared tokenizer and sampler libraries from `../common/llm`.

## What is a VLM

A vision-language model answers the text question about an image. This application runs it as three graphs:

1. The **vision encoder** turns the preprocessed image into image features.
2. The **token embedder** turns the prompt token ids into embedding rows. Those rows include an image placeholder, and the image features replace it.
3. The **LLM decoder** reads the merged embeddings and writes the reply one token at a time. Each new token goes back through the token embedder before the next decode step.

![VLM inference flow](doc/diagrams/vlm-flow.jpg)

A question with no image skips the vision encoder.

---

## Key Features

- **Interactive session**:
  - Reads an image path, then a question, and repeats until a blank question or end of input
  - A blank image path is a text-only question: the vision encoder does not run
  - Each question is one turn and starts a new KV cache

- **Decoder**: runs the compiled `.rai` graph through `vart::LlmRunner`

- **Sampling** (via the shared `llm_sampler` library):
  - Samplers: `greedy`, `top-k=<K>`, `top-p=<P>`
  - Shaping params: `temperature`, `rep-penalty`, `no-repeat-ngram`

- **Reply control**:
  - Stops on an end-of-sequence token, `llm-config.max-new-tokens` (default 1024), a full context window, or Ctrl+C
  - `--stream` prints each decoded piece as it is produced

## Supported models

| Model | `model-type` | Sample config |
| --- | --- | --- |
| Qwen2.5-VL | `qwen2.5-vl` | `json_configs/qwen2.5-vl.json` |
| Qwen3-VL | `qwen3-vl` | `json_configs/qwen3-vl.json` |
| Gemma 3 4B | `gemma3` | `json_configs/gemma3.json` |
| Phi-3.5-Vision | `phi3.5-vision` | `json_configs/phi3.5-vision.json` |

Any other `model-type` value is rejected before a runner is created.

On the board these files are installed under `/etc/vai/vart_vlm/json_configs/`.

## Usage

```bash
vart_vlm --config <config json file>
```

With no arguments, `vart_vlm` prints the help text and exits.

### Arguments

| Option                  | Required | Default                                            | Description                                                                                          |
| ----------------------- | -------- | -------------------------------------------------- | ---------------------------------------------------------------------------------------------------- |
| `--config, -c`          | Required | —                                                  | Path to the configuration JSON file. `model-type` selects the model. See [Supported models](#supported-models). |
| `--stream`              | Optional | off                                                | Print each decoded piece as it is produced. The pieces join to the returned answer.                 |
| `--prompt, -p`          | Optional | —                                                  | Run this question once and exit. Omit to start the interactive session.                              |
| `--image, -i`           | Optional | —                                                  | Still image for the `--prompt` question. Omit for a text-only question. Requires `--prompt`.         |
| `--log-level, -l`       | Optional | `WARNING`                                          | Application log level. Accepted values: `ERROR`, `WARNING`, `INFO`, `DEBUG`.                        |
| `--help, -h`            | Optional | —                                                  | Print the help message and exit.                                                                     |

With `--prompt`, the input comes from the command line and stdin is not read. Otherwise the image path and the question are read from stdin after the model loads, and prompts are written to stderr.

### Input

After the model loads, the application prints `[image]> ` and `[question]> ` on stderr and waits for one line each.

- `[image]> ` is a still-image path, or a blank line for a text-only question.
- `[question]> ` is the question. A blank line, or end of input, ends the session and does not run that turn.

A non-empty image path must be one still image OpenCV can read, such as `.jpg`, `.png`, `.bmp`, `.tif`, or `.webp`. A video path (`.mp4`, `.mov`, `.avi`, `.mkv`, `.webm`, `.m4v`) is rejected. A path that cannot be read exits with status 1.

A script feeds the same two lines per turn. Several turns can come from a here-document or a pipe. A blank line between a question and the next question is an empty image, so that next turn is text-only.

Ctrl+C during a reply stops that reply and keeps the text produced so far. The session then reads the next turn. Ctrl+C at a prompt stops the program.

### Output

Each turn prints the answer, why it stopped, and the prefill and decode timings:

```
[Response]
<answer>
Finished With reason: <reason>
Prefill: <tokens> tok in <ms> ms (<tok/s>) | Decode: <tokens> tok in <ms> ms (<tok/s>)
```

`Finished With reason` is `stop` (end of sequence or a stop sequence), `length` (the token budget or a full window), `cancelled`, `error`, or `none`. With `--stream`, the answer is printed piece by piece before that line. A failed execute prints the error and exits with status 1.

### One-shot question

`--prompt` runs one question and exits. Add `--image` for a question about a still image:

```bash
vart_vlm -c <config>.json -i cat.jpg -p "What is in this picture?"
vart_vlm -c <config>.json -p "What is the capital of France?"
```

## Build

1. Source the Vitis AI SDK for Versal AI Edge Series Gen 2 environment:

```bash
source /path/to/sdk/environment-setup-cortexa72-cortexa53-amd-linux
```

2. Go to the `vart_vlm` application folder, from the root of the Vitis AI repository:

```bash
cd versal_2ve/examples/cpp_examples/vart_vlm
```

3. Build the application:

```bash
make all
```

The resulting binary is `vart_vlm`. The build also compiles the shared tokenizer and sampler libraries under `../common/llm`.

4. To clean build artifacts:

```bash
make clean
```

## Running on the Board

### Prerequisites

Before running the commands below, finish board setup for your platform, program the required PL and AI Engine overlay on the board, and configure the runtime environment for your image (including `LD_LIBRARY_PATH`). The following runtime components are required:

- `vart-ml` ≥ 0.5 and `opencv4` ≥ 4.2.0.
- A tokenizer in **HuggingFace format** (`tokenizer.json` + `tokenizer_config.json`) in the tokenizer directory.
- The compiled vision encoder, token embedder, and decoder named by the JSON config.

The examples below use a JSON config available in the rootfs. Point `model-file` and `tokenizer-path` in that file at the graphs and tokenizer on the board. Choose the config from [Supported models](#supported-models).

> **Note:** Only the JSON configs are installed in the rootfs, not the models. Before you run the application, replace the placeholders in `vision-encoder-config.model-file` (`<path to VisionEncoder .rai>`), `token-embedder-config.model-file` (`<path to TokenEmbedder .rai>`), `llm-config.model-file` (`<path to LLM decoder .rai>`), and `tokenizer-config.tokenizer-path` (the HuggingFace-format directory that holds `tokenizer.json` and `tokenizer_config.json`).

### Example commands

- **Interactive session**:
  ```bash
  vart_vlm --config /etc/vai/vart_vlm/json_configs/<config>.json
  ```

- **Stream one image question and one text question from a script**:
  ```bash
  vart_vlm --config /etc/vai/vart_vlm/json_configs/<config>.json --stream <<'EOF'
  cat.jpg
  What is in this picture?

  What is the capital of France?
  EOF
  ```

- **One-shot question with an image**:
  ```bash
  vart_vlm --config /etc/vai/vart_vlm/json_configs/<config>.json --prompt "What is in this picture?" --image cat.jpg
  ```

- **Run with debug logging**:
  ```bash
  vart_vlm --config /etc/vai/vart_vlm/json_configs/<config>.json --log-level DEBUG
  ```

- **Print help and exit**:
  ```bash
  vart_vlm --help
  ```

## Configuration JSON Guide

For more detailed information about the JSON configuration schema, refer to [json_configs/README.md](json_configs/README.md).

## Internal design

Class layout and the Qwen turn are in [doc/architecture.md](doc/architecture.md).

## Limitations

- **No multi-turn conversation.** Each question starts fresh, so the model does not remember earlier questions or answers.
- **Still images only.** Video is not supported, and each question accepts at most one image.
- **Images must be readable by OpenCV.** Any other format is rejected.
- **Qwen3-VL may repeat output on open-ended image prompts.** vart_vlm can't combine top-k and top-p sampling (top-k first, then top-p), which is Qwen3-VL's reference sampling.
