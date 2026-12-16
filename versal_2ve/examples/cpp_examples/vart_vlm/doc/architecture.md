<!--
Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
http://www.apache.org/licenses/LICENSE-2.0.

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

# Architecture

`main` is the session. `include/vlm_engine.hpp` is the API it calls. `VlmModel` is the shared turn pipeline. A derived class supplies the three steps that differ by model. Three derived classes are registered: `QwenVl` (`qwen2.5-vl` and `qwen3-vl`), `Gemma3` (`gemma3`), and `Phi3Vision` (`phi3.5-vision`). This page explains the architecture with `QwenVl` as the example.

## Class diagram

![Class diagram](diagrams/class-diagram.png)

### User facing

`VlmPrompt` and `VlmEngine` live in `include/vlm_engine.hpp`. `main` is the only caller.

- `VlmPrompt.imagePath` is a still-image path, or empty for a text-only turn.
- `VlmPrompt.question` is the question for that turn.
- `VlmEngine` loads the JSON config, selects the model, and forwards `SetLogLevel` and `Generate`.
- Callers do not see the vision graph, the embedder, the decoder, or the per-model hooks. `main` does not include `vlm_model.hpp`.

Each `Generate` is one turn and starts a new KV cache. `onToken` receives each visible piece. `cancel` is polled before each decode step. Returning true stops the reply and keeps the text produced so far.

### Base class

`VlmModel` (`src/model/vlm_model.hpp`) runs the shared pipeline. The constructor loads the vision graph, the token embedder, the tokenizer, the sampler, and one decoder that uses `VartLlmContext` and `llm-config.model-file`.

`Generate` owns the order of a turn. A derived class implements three hooks:

1. `PreprocessAndRunVision` turns an RGB image into the vision inputs, runs the vision graph, and returns the image features. A text turn does not call it.
2. `BuildPrefillInputs` builds one prefill `LlmInput` from the question and, when the features pointer is non-null, from those features.
3. `BuildDecodeInputs` builds the one-token `LlmInput` for the vocab id just sampled.

The base class also provides `Embed`, `Tokenize`, `RequireToken`, `EmbedPrompt`, `InputTensor` / `OutputTensor` (decoder execute buffers, by base name, phase, and batch), `InputBatch` / `OutputBatch`, and `DecoderMaxPrefillTokens` so a derived class does not talk to the graphs or the decoder context directly.

### Qwen

`QwenVl` (`src/model/qwen/`) serves `qwen2.5-vl` and `qwen3-vl`. Patch and merge sizes are fixed per model type. Mean and std come from `preprocess-config`, and it checks the canvas against the compiled vision encoder. Qwen3-VL also adds DeepStack features from intermediate vision layers at the image positions. Chat text comes from `PromptBuilder::ChatMl`. Image positions use M-RoPE (`BuildMropePositions`). Vision rows replace the image pad tokens after the token embedder runs.

### Future extension

`AnotherModel` is not in the tree. A new model is another class derived from `VlmModel`:

1. Add `src/model/<name>/` with the class and its prompt or position helpers.
2. Implement the three hooks. Read only the `preprocess-config` keys that model needs. `VlmConfig::Load` stores that object and does not interpret it.
3. Add a branch for the `model-type` string in `MakeModel` in `src/vlm_engine.cpp`. Any other type throws before a graph runs.
4. Add a JSON file under `json_configs/`. `main` and `VlmEngine` stay as they are.

## Qwen sequence

One image turn. A blank image skips the vision block and passes a null features pointer into `BuildPrefillInputs`.

![Qwen sequence](diagrams/sequence-diagram.png)

The loop stops on an end-of-sequence token, `<|im_end|>`, `max-new-tokens`, a full context window, or `cancel`. A text turn builds ChatML with no vision placeholder and fills M-RoPE with zero image pads.
