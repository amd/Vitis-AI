# VLM Inference Configuration JSON Guide

<!--
## Copyright and license statement

Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
[http://www.apache.org/licenses/LICENSE-2.0](http://www.apache.org/licenses/LICENSE-2.0).

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

This document explains the structure and usage of the JSON configuration files for the `vart_vlm` application.

## Overview

A VLM (vision-language model) answers a question about an image. The application runs it as three graphs and a tokenizer:

1. The **vision encoder** turns the preprocessed image into image features.
2. The **token embedder** turns the prompt token ids into embedding rows.
3. The **LLM decoder** reads the embeddings, with the image features merged in, and generates the reply.

One JSON file describes one inference session. It has one block for each graph, plus blocks for preprocessing, the tokenizer, and the sampler. The `--config` option selects the file. `VlmConfig::Load` parses the shared fields, and the model class chosen by `model-type` reads the rest.

Top-level blocks:

- Required: `model-type`, `vision-encoder-config`, `token-embedder-config`, `llm-config`, `tokenizer-config`, `preprocess-config`
- Optional: `sampler-config` (a missing object keeps the greedy defaults)

Each supported model has a sample file in this directory. Only the JSON configs are installed in the rootfs, not the models. Before you run the application, replace the placeholders in `model-file` (the VisionEncoder, TokenEmbedder, and LLM decoder `.rai` paths) and `tokenizer-path` (the HuggingFace-format directory that holds `tokenizer.json` and `tokenizer_config.json`).

How to run the application is in the [user README](../README.md). The class layout is in [doc/architecture.md](../doc/architecture.md).

## JSON Structure Example

The following shows the layout with placeholder values. Each `<...>` value stands for a tensor name or a path that you fill in from the compiled model. It uses the `vart` decoder.

```json
{
  "model-type": "<model-type>",
  "preprocess-config": {
    "image-mean": [
      0.5,
      0.5,
      0.5
    ],
    "image-std": [
      0.5,
      0.5,
      0.5
    ]
  },
  "vision-encoder-config": {
    "model-file": "/path/to/vision_encoder.rai",
    "in-tensor-names": {
      "pixel-values": "<compiled-tensor-name>"
    },
    "out-tensor-names": {
      "image-features": "<compiled-tensor-name>"
    },
    "runner-options": {
      "ai-analyzer-profiling": false,
      "input-tensor-type": "HW",
      "output-tensor-type": "HW"
    }
  },
  "token-embedder-config": {
    "model-file": "/path/to/token_embedder.rai",
    "in-tensor-names": {
      "input-ids": "<compiled-tensor-name>"
    },
    "out-tensor-names": {
      "inputs-embeds": "<compiled-tensor-name>"
    },
    "runner-options": {
      "ai-analyzer-profiling": false,
      "input-tensor-type": "CPU",
      "output-tensor-type": "CPU"
    }
  },
  "llm-config": {
    "model-file": "/path/to/llm_decoder.rai",
    "max-new-tokens": 1024,
    "in-tensor-names": {
      "inputs-embeds": "<compiled-tensor-name>",
      "attention-mask": "<compiled-tensor-name>",
      "position-ids": "<compiled-tensor-name>"
    },
    "out-tensor-names": {
      "logits-name": "<compiled-tensor-name>"
    },
    "runner-options": {
      "ai-analyzer-profiling": false,
      "input-tensor-type": "HW",
      "output-tensor-type": "HW"
    }
  },
  "tokenizer-config": {
    "tokenizer-path": "/path/to/tokenizer",
    "prompt-format": "chatml",
    "system-prompt": ""
  },
  "sampler-config": {
    "sampler": "greedy",
    "seed": 0,
    "temperature": 1.0,
    "rep-penalty": 1.0,
    "no-repeat-ngram": 0
  }
}
```

## Description of JSON Fields

### Description of Top-level Fields

| Field | Type | Required | Description |
| --- | --- | --- | --- |
| `model-type` | String | Yes | Selects the C++ model class. Supported values: `qwen2.5-vl`, `qwen3-vl`, `gemma3`, and `phi3.5-vision`. Any other value throws before a graph runs. |
| `preprocess-config` | Object | Yes | Image preprocessing settings. See the `preprocess-config` section below. |
| `vision-encoder-config` | Object | Yes | Graph block for the vision encoder. See the graph objects section below. |
| `token-embedder-config` | Object | Yes | Graph block for the token embedder. See the graph objects section below. |
| `llm-config` | Object | Yes | Graph block for the decoder, plus the decoder keys. See the `llm-config` section below. |
| `tokenizer-config` | Object | Yes | Tokenizer directory, chat template, and system prompt. See the `tokenizer-config` section below. |
| `sampler-config` | Object | No | Sampling strategy and settings. A missing object keeps the greedy defaults. See the `sampler-config` section below. |

### Description of Graph Objects

`vision-encoder-config`, `token-embedder-config`, and `llm-config` share these keys. `llm-config` adds the decoder keys in its own section.

| Field | Type | Required | Description |
| --- | --- | --- | --- |
| `model-file` | String | Yes | Path to a `.rai` file or a model directory the runner accepts |
| `in-tensor-names` | Object | Yes | Logical input name to the compiled input tensor name |
| `out-tensor-names` | Object | Yes | Logical output name to the compiled output tensor name |
| `runner-options` | Object | No | Runner settings. Omitted means CPU tensors and profiling off |

#### Tensor names

The keys in `in-tensor-names` and `out-tensor-names` are logical names. The application defines them, and they are the same for every model. The values are the names of the tensors in the compiled graph, and they differ from model to model. Copy each value from the compiled model's input and output names, exactly as written, including case. Every listed name must exist on that graph. For the vision encoder and the token embedder, a graph tensor whose name is not listed is also an error.

**DeepStack exception.** Qwen3-VL has extra DeepStack tensors. Their keys are numbered, and the number of them, `N`, depends on the model. Every key from `0` to `N-1` must be provided. None can be skipped.

- `vision-encoder-config` `out-tensor-names`: `deepstack-features-0` through `deepstack-features-<N-1>`, each mapped to a compiled vision encoder output.
- `llm-config` `in-tensor-names`: `deepstack-embeds-0` through `deepstack-embeds-<N-1>`, each mapped to a compiled decoder input.

Both lists must have the same `N`. A missing, extra, or misnumbered key is rejected at load. Models without DeepStack leave these keys out.

To find the tensor names of a compiled model, run `ml_vart --get-model-info <model-path>` on the board. It prints the input and output names of each graph. See [Inspecting Model Metadata](../../ml_vart/README.md#inspecting-model-metadata). For the LLM decoder, the output lists each tensor twice, once with a `prefill_` prefix and once with a `decode_` prefix, one for each phase. In `llm-config`, write the name without the prefix, for example `logits` for `prefill_logits` and `decode_logits`. The vision encoder and token embedder names have no prefix, so copy them as shown.

> **Note:** The command loads the model before it reads the tensor names. For a VLM this takes a couple of minutes, so wait for it to finish.

#### Logical names

| Block | Logical name | Direction | Role |
| --- | --- | --- | --- |
| `vision-encoder-config` | `pixel-values` | input | Preprocessed image, packed as the vision graph expects |
| `vision-encoder-config` | `image-features` | output | Image features that are merged into the prompt embeddings |
| `token-embedder-config` | `input-ids` | input | Prompt token ids |
| `token-embedder-config` | `inputs-embeds` | output | Prompt embedding rows |
| `llm-config` | `inputs-embeds` | input | Embeddings for prefill and decode |
| `llm-config` | `attention-mask` | input | Decoder attention mask |
| `llm-config` | `position-ids` | input | Position ids, for a decoder graph that takes them |
| `llm-config` | `logits-name` | output | Logits the sampler reads |

The image features are merged into the prompt embeddings after the embedder runs, so the embedder map does not list `image-features`. A graph that takes the features as an input lists that input itself.

#### Description of `runner-options` Object

Used by the vision graph, the token embedder, and the decoder.

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `input-tensor-type` | String | `CPU` | `CPU` or `HW` |
| `output-tensor-type` | String | `CPU` | `CPU` or `HW` |
| `ai-analyzer-profiling` | Bool | `false` | Enables AI Analyzer profiling on this runner |
| `config-file` | String | empty | Extra runner config JSON. A `vart` decoder passes it through as `config_json` |

The token embedder runs on VART as a CPU subgraph, so it has no HW tensors. Always set its tensor types to `CPU`.

### Description of `llm-config` Object

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `model-file` | String | See description | Compiled decoder `.rai`, required |
| `max-new-tokens` | Integer | `1024` | Reply budget: most tokens generated per reply, not counting the prompt. `-1` decodes until the context window is full. Other values must be positive. A reply also ends early at an end-of-sequence token or when the window fills |
| `in-tensor-names` | Object | None | Same map as the other graph blocks |
| `out-tensor-names` | Object | None | Same map as the other graph blocks |
| `runner-options` | Object | See `runner-options` | `vart` only |

### Description of `tokenizer-config` Object

| Field | Type | Required | Description |
| --- | --- | --- | --- |
| `tokenizer-path` | String | Yes | Directory with a Hugging Face tokenizer (`tokenizer.json` and `tokenizer_config.json`) |
| `prompt-format` | String | Yes | Chat template name. Comparison ignores case. Each `model-type` accepts one template, listed in the next table. Any other value or an omitted field is an error |
| `system-prompt` | String | No | System turn text. Empty or omitted omits that turn |

The `prompt-format` that each `model-type` accepts:

| `model-type` | `prompt-format` |
| --- | --- |
| `qwen2.5-vl` | `chatml` |
| `qwen3-vl` | `chatml` |
| `gemma3` | `gemma` |
| `phi3.5-vision` | `phi3` |

Stop ids that the chat template needs come from the tokenizer, not from a JSON field.

### Description of `sampler-config` Object

A missing object uses these defaults.

| Field | Type | Default | Description |
| --- | --- | --- | --- |
| `sampler` | String | `greedy` | `greedy`, `top-k=<K>`, or `top-p=<P>` |
| `seed` | Integer | `0` | `0` leaves the sampler unseeded. Any other value seeds the sampler |
| `temperature` | Float | `1.0` | Softmax temperature |
| `rep-penalty` | Float | `1.0` | Repetition penalty. `1.0` leaves logits unchanged |
| `no-repeat-ngram` | Integer | `0` | N-gram repeat ban. `0` or `1` disables it |

### Description of `preprocess-config` Object

`Load` stores this object and does not read its fields. The model class reads the keys it needs when it prepares the image. The block is required for every model.

#### General rules

- `image-mean` and `image-std` are arrays of three numbers. A zero `image-std` entry is rejected. An omitted key keeps that model's default.
- Images are read as RGB. Pixels are rescaled by `1/255`, then normalized per channel as `(x - mean) / std`.
- The image size is not configured here. The model class takes it from the compiled vision graph.
- Keys that the model class does not read are ignored.

#### `qwen2.5-vl`

Keys (optional): `image-mean`, `image-std`.

| Key | Default | Description |
| --- | --- | --- |
| `image-mean` | `[0.48145466, 0.4578275, 0.40821073]` | Channel means |
| `image-std` | `[0.26862954, 0.26130258, 0.27577711]` | Channel standard deviations |

The patch size is 14 and the merge size is 2, fixed for this model type. Load fails if the compiled vision encoder does not match this model type. The image is stretched, not padded, to a square canvas with bicubic resize. The canvas side in patches must be a multiple of 2.

```json
"preprocess-config": {
  "image-mean": [0.48145466, 0.4578275, 0.40821073],
  "image-std": [0.26862954, 0.26130258, 0.27577711]
}
```

#### `qwen3-vl`

Keys are the same as `qwen2.5-vl`. The mean and std defaults differ:

| Key | Default | Description |
| --- | --- | --- |
| `image-mean` | `[0.5, 0.5, 0.5]` | Channel means. Matches the checkpoint's `preprocessor_config.json` |
| `image-std` | `[0.5, 0.5, 0.5]` | Channel standard deviations. Matches the checkpoint |

The patch size is 16 and the merge size is 2, fixed for this model type. The canvas side is a multiple of 32 pixels. The DeepStack keys are not configured here. See [Tensor names](#tensor-names).

```json
"preprocess-config": {
  "image-mean": [0.5, 0.5, 0.5],
  "image-std": [0.5, 0.5, 0.5]
}
```

#### `gemma3`

Keys (optional): `image-mean`, `image-std`. Defaults are `[0.5, 0.5, 0.5]` for both.

The image is resized bilinearly to the compiled canvas. It is packed as NCHW or NHWC to match the shape of the compiled `pixel_values` input.

```json
"preprocess-config": {
  "image-mean": [0.5, 0.5, 0.5],
  "image-std": [0.5, 0.5, 0.5]
}
```

#### `phi3.5-vision`

Keys (optional): `image-mean`, `image-std`, `crop-grid`.

| Key | Default | Description |
| --- | --- | --- |
| `image-mean` | CLIP mean `[0.48145466, 0.4578275, 0.40821073]` | Channel means |
| `image-std` | CLIP std `[0.26862954, 0.26130258, 0.27577711]` | Channel standard deviations |
| `crop-grid` | `[2, 2]` | `[rows, cols]` of 336 by 336 local crops |

The image is fitted to the canvas with its aspect ratio kept, then padded with white and centered. The canvas is `rows * 336` high by `cols * 336` wide. `crop-grid` must match the crop count of the compiled `pixel_values` input and the feature row count, or load fails.

```json
"preprocess-config": {
  "image-mean": [0.48145466, 0.4578275, 0.40821073],
  "image-std": [0.26862954, 0.26130258, 0.27577711],
  "crop-grid": [2, 2]
}
```
