# Embedded LLM Tokenizer

<!--
## Copyright and license statement

Copyright (C) 2025-2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
[http://www.apache.org/licenses/LICENSE-2.0](http://www.apache.org/licenses/LICENSE-2.0).

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

A C++17 tokenization library extracted from [onnxruntime-extensions](https://github.com/microsoft/onnxruntime-extensions), with the ONNX Runtime dependencies removed.

The tokenizer converts the prompt text into the token ids that the model takes as input, and converts the
token ids that the sampler selects back into text. It loads a HuggingFace tokenizer directory
(`tokenizer.json` and `tokenizer_config.json`) and selects the algorithm from `tokenizer_class`.
`vart_llm`, `vart_llm_server` and `vart_vlm` all use this library through `llm_context`, which loads the
tokenizer from `tokenizer-config.tokenizer-path` in the JSON config.

## Tokenizers

`tokenizer_class` in `tokenizer_config.json` selects one of three algorithms:

| Algorithm | `tokenizer_class` values |
|---|---|
| **BPE** (byte-pair encoding) | `GPT2Tokenizer`, `GPTNeoXTokenizer`, `LlamaTokenizer`, `CodeLlamaTokenizer`, `Qwen2Tokenizer`, `Qwen3_5Tokenizer`, `GemmaTokenizer`, `Phi3Tokenizer`, `CodeGenTokenizer`, `InternLM2Tokenizer`, `BaichuanTokenizer`, `CLIPTokenizer`, `WhisperTokenizer`, `PreTrainedTokenizer`, `TokenizersBackend`, `PythonBackend`, `MistralCommonBackend` |
| **Unigram** (SentencePiece) | `T5Tokenizer`, `XLMRobertaTokenizer`, `MarianTokenizer`, `DebertaV2Tokenizer`, `ChatGLMTokenizer`, `SentencePieceBackend` |
| **WordPiece** | `BertTokenizer` |

The model type in `tokenizer.json` can override the class. For example, a Unigram class whose
`tokenizer.json` holds a BPE model is loaded as BPE.

### Special tokens

`Encode()` adds BOS and EOS according to `add_bos_token` and `add_eos_token` in `tokenizer_config.json`.
When `add_bos_token` is absent, as in configs saved by Transformers v5, a BPE tokenizer infers BOS and EOS
from the `post_processor` in `tokenizer.json`, or falls back to the defaults of known tokenizer families.
When only `add_eos_token` is absent, no EOS is added. `Decode()` drops special tokens unless
`skip_special_tokens` is `false`.

---

## Directory layout

```
tokenizer/
├── include/
│   ├── llm_tokenizer.hpp           # Public header; include this in application code
│   ├── tokenizer_impl.h            # Engine that loads the config and runs the selected algorithm
│   ├── tokenizer_jsconfig.hpp      # Reads tokenizer_config.json and maps tokenizer_class to an algorithm
│   ├── bpe_*.h/.hpp                # BPE model, kernels, decoder and streaming decode
│   ├── ugm_kernels.hpp             # Unigram (SentencePiece) model
│   ├── bert_*.hpp, wordpiece_*.h   # WordPiece / BERT
│   ├── minja.hpp                   # Jinja engine for chat templates
│   └── ...                         # Unicode, string and status helpers
├── src/
│   ├── llm_tokenizer.cc            # Public API
│   ├── tokenizer_impl.cc           # Engine
│   ├── bpe_kernels.cc              # BPE
│   ├── bert_tokenizer.cc, basic_tokenizer.cc, bert_tokenizer_decoder.cc
│   ├── wordpiece_tokenizer.cc, wordpiece_json_tokenizer.cc
│   └── ...                         # Unicode, string, case and base64 helpers
├── CMakeLists.txt
├── Makefile
└── README.md
```

## Quick start

```bash
# Build the shared library (lib/libllm_tokenizer.so)
make

# Install it to INSTALL_ROOT/usr/lib (default ../../../install)
make install
```

Each algorithm can be left out of the build with `ENABLE_GPT2_TOKENIZER`, `ENABLE_SPM_TOKENIZER`,
`ENABLE_WORDPIECE_TOKENIZER`, `ENABLE_BERT_TOKENIZER` or `ENABLE_TRIE_TOKENIZER` set to `OFF`, for example
`make ENABLE_BERT_TOKENIZER=OFF`. All are `ON` by default.

## API usage

```cpp
#include <llm_tokenizer.hpp>
using namespace llm_tokenizer;

// Load a HuggingFace tokenizer directory (tokenizer.json, tokenizer_config.json)
auto tokenizer = Tokenizer::FromDirectory("/path/to/tokenizer");

// Text to ids. false leaves out BOS/EOS, for example for a later chat turn.
std::vector<TokenId> ids = tokenizer->Encode("Hello, world!");
std::vector<TokenId> raw = tokenizer->Encode("Hello", /*add_special_tokens=*/false);

// Ids to text. false keeps special tokens in the output.
std::string text = tokenizer->Decode(ids);
std::string full = tokenizer->Decode(ids, /*skip_special_tokens=*/false);

// Single tokens
TokenId     eos   = tokenizer->TokenToId("</s>");
std::string piece = tokenizer->IdToToken(eos);
```

### Tokenizer methods

| Method | Description |
|---|---|
| `FromDirectory(path)` | Load the tokenizer in `path`. An overload also takes an options map. |
| `Encode(text, add_special_tokens = true)` | Text to token ids. |
| `EncodeBatch(texts, add_special_tokens = true)` | `Encode()` for several texts. |
| `Decode(ids, skip_special_tokens = true)` | Token ids to text. |
| `DecodeBatch(ids, skip_special_tokens = true)` | `Decode()` for several sequences. |
| `TokenToId(token)` | Id of one token string. |
| `IdToToken(id)` | Token string of one id. |
| `SetOptions(options)` | Update tokenizer options after loading. |
| `GetBosToken()`, `GetEosToken()` | BOS and EOS token strings, empty when the tokenizer defines none. |

`VocabSize()`, `GetPadToken()` and `GetUnkToken()` are declared but not implemented, and throw
`TokenizerException`.

`Tokenizer` is move-only. Every method reports an error by throwing `TokenizerException`, which derives
from `std::runtime_error`:

```cpp
try {
  auto tokenizer = Tokenizer::FromDirectory("/invalid");
} catch (const TokenizerException& e) {
  std::cerr << "Error: " << e.what() << std::endl;
}
```

## Upstream sync

The library was extracted from onnxruntime-extensions on 2026-03-13. The tokenizer engine is synced to
onnxruntime-extensions `main` at `4699507` (#1159, 2026-11-13). Use this commit as the merge base for the
next sync.

## License

MIT License, inherited from onnxruntime-extensions. Each source file carries its own license header.
`include/minja.hpp` is bundled third-party code under the MIT License.
