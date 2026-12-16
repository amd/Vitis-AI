# VART LLM Server Application

<!--
## Copyright and license statement

Copyright (C) 2026 Advanced Micro Devices, Inc.

Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
[http://www.apache.org/licenses/LICENSE-2.0](http://www.apache.org/licenses/LICENSE-2.0).

Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.
-->

Note: Example model names, JSON files, and commands are for reference only. Modify them for your compiled models and board.

> **Note:** `vart_llm_server` is supported only on the VEK385 Rev-B board.

A C++ sample app that runs a Vitis AI compiled large language model (LLM) on the NPU and serves it through an OpenAI-compatible HTTP API. It uses **`vart::LlmRunner`** (VART-ML) to run the model on the NPU. The server JSON catalog lists the models the server can load, by model id. Each model id points to a model JSON that holds the model, tokenizer, and sampling settings. The port the server listens on is set on the command line.

Any client that works with the OpenAI API, such as the OpenAI Python SDK, curl, or a chat UI, can send requests to it without code changes. The sample shows the full flow from loading the model to returning generated text over HTTP.

This page shows how to build the server, copy it to the board, start it, and send a question with curl. Once you get a reply, you can move on to one of these clients:

| What you want | Page |
| --- | --- |
| A chat page in the browser | [Open WebUI](README-open-webui.md) |
| A Python script | [OpenAI Python SDK](README-openai-sdk.md) |
| A check that the HTTP API matches OpenAI | [llmprobe](README-llmprobe.md) |

The smoke scripts in [tests/README.md](tests/README.md) repeat the same calls. You do not need them for the first reply.

### Key features

- **OpenAI HTTP API** for health, model list, model retrieve, chat completions, legacy completions, responses, Anthropic-style messages, and token count, on the `/v1` routes and the same paths without `/v1`. `POST /v1/embeddings` and `POST /v1/moderations` return HTTP 400. Responses and chat completions are kept in memory, see [Stored objects](#stored-objects).
- **One resident model** loaded from the JSON catalog. A request that names another catalog id waits, then the server loads that model.
- **One job at a time**. The queue length is 1. A second request returns HTTP 503 while a job is running or waiting.
- **Token streaming** when `stream` is true on chat, completions, responses, and messages. Each server-sent event is written as the token is sampled. A failed write stops generation. A failure before the first token returns JSON and its own status code.
- **OpenAI error objects**. A refused request returns `{"error": {"message", "type", "param", "code"}}` with OpenAI codes such as `model_not_found`, `invalid_type`, and `context_length_exceeded`, so the OpenAI SDKs raise their usual exceptions. The messages routes return the Anthropic error object. The tables are in [Request results](#request-results).
- **Optional API key**. When a key is set, every route except `GET /health` and `GET /v1/health` requires `Authorization: Bearer <key>` or `X-Api-Key`. A missing or wrong key returns HTTP 401 and `WWW-Authenticate: Bearer`. The key value is not returned.

## Usage

```bash
vart_llm_server --config <server json> [--port N] [--log-level N] [--api-key KEY] [--api-key-file FILE] [--http-trace]
```

The examples below pass `--port 8083`. With `--port` omitted, the server listens on `8000`.

### Arguments

| Option | Required | Default | Description |
| --- | --- | --- | --- |
| `--help, -h` | Optional | | Print the help message and exit. |
| `--port, -p` | Optional | `8000` | TCP port to listen on. |
| `--config` | Mandatory | | Server catalog JSON. The startup model is the first `models[]` entry with `"default": true`. |
| `--log-level, -l` | Optional | `5` | Application log level: `0` NONE, `1` ERROR, `2` WARNING, `3` RESULT, `4` FIXME, `5` INFO, `6` DEBUG, `7` TIME. Level `7` prints only the timing lines and turns every other level off. |
| `--api-key` | Optional | empty | API key, or several keys as a comma-separated list. Empty disables the check. Falls back to `VART_LLM_API_KEY`. |
| `--api-key-file` | Optional | empty | File with one API key per line. A line that starts with `#` is a comment. Falls back to `VART_LLM_API_KEY_FILE`. |
| `--http-trace` | Optional | off | Append each request and response, with HTTP headers, to `/tmp/vart_llm_http_trace.log`. `Authorization`, `X-Api-Key`, and `Proxy-Authorization` values are written as `XXXXX`. The file is append-only and is not rotated. |

### Input

- Server catalog JSON (`--config`). Paths in `models[].config` are relative to that file unless absolute. The field reference is [json_configs/README.md](json_configs/README.md).
- One model JSON per catalog entry. The tested files are under [json_configs/](json_configs/).
- An HTTP JSON body on the POST routes. `temperature`, `top_p`, `top_k`, and `seed` are passed to the sampler. Omitted fields keep the sampler from the model JSON. On chat, `logprobs` is a boolean and `top_logprobs` is an integer from 0 to 20, accepted only when `logprobs` is true. On completions, `prompt` is sent as one user turn through the model's prompt template. On completions, `logprobs` is an integer from 0 to 5. Omitted or null leaves `choices[].logprobs` null. `0` returns the sampled-token logprobs. `1` to `5` also returns that many alternatives.

### Output

- JSON for a normal request.
- `text/event-stream` when `stream` is true on chat, completions, responses, or messages.
- `GET /health` reports `"status":"loading"` until the default model is ready. Inference requests return HTTP 503 during that load.

## Build

1. Source the Vitis AI SDK for Versal AI Edge Series Gen 2 environment. `LD_LIBRARY_PATH` must be unset before the environment script runs:

```bash
unset LD_LIBRARY_PATH
source /path/to/sdk/environment-setup-cortexa72-cortexa53-amd-linux
```

2. Build and stage the binary, the tokenizer library, the sampler library, and the JSON files:

```bash
cd versal_2ve/examples/cpp_examples
make -C common/llm/tokenizer install
make -C common/llm/sampler install
make -C vart_llm_server install
```

`make install` stages the files under `cpp_examples/install/`. To rebuild only the server, with the SDK environment already sourced, run `make all` in `vart_llm_server`. It writes the `vart_llm_server` binary to that directory and does not update `install/`.

| Staged on the host | Place on the board |
| --- | --- |
| `install/usr/bin/vart_llm_server` | `/usr/bin/vart_llm_server` |
| `install/usr/lib/libllm_tokenizer.so` | `/usr/lib/libllm_tokenizer.so` |
| `install/usr/lib/libllm_sampler.so` | `/usr/lib/libllm_sampler.so` |
| `install/etc/vai/vart_llm_server/json_configs/` | `/etc/vai/vart_llm_server/json_configs/` |

Alternatively, run `make` in `cpp_examples` to build every example. It packs the files in the same layout into `install/applications.tar.gz`. To copy that archive to the board and extract it, see [Run on the target board](../README.md#run-on-the-target-board).

3. To clean build artifacts, from `vart_llm_server`:

```bash
make clean
```

## Running on the Board

### Board Environment Setup

The binary (`vart_llm_server`), the tokenizer and sampler libraries, and the JSON configs (`/etc/vai/vart_llm_server/json_configs/`) may already be on the board image. When they are, skip the copy below. After a rebuild on the host, copy the staged tree from [Build](#build). From `cpp_examples` on the host:

```bash
scp install/usr/bin/vart_llm_server <board-ip>:/tmp/
scp install/usr/lib/libllm_tokenizer.so install/usr/lib/libllm_sampler.so <board-ip>:/tmp/
scp -r install/etc/vai/vart_llm_server <board-ip>:/tmp/vart_llm_server_etc
```

On the board:

```bash
sudo cp /tmp/vart_llm_server /usr/bin/
sudo cp /tmp/libllm_tokenizer.so /tmp/libllm_sampler.so /usr/lib/
sudo mkdir -p /etc/vai
sudo cp -a /tmp/vart_llm_server_etc /etc/vai/vart_llm_server
```

The compiled models are not in this repository and are not installed on the board. Only the JSON configs are. The startup id in [json_configs/server.json](json_configs/server.json) is `AMD-OLMo-1B-SFT-DPO_E2E`. Copy or mount its compiled model and tokenizer. The board must have:

- The compiled model `model.rai`, with the weight file next to it.
- A tokenizer directory that holds `tokenizer.json` and `tokenizer_config.json`.

> **Note:** Before you start the server, replace the placeholders in the per-model JSONs: `inference-config.model-file` (`<path to LLM model .rai>`) and `tokenizer-config.tokenizer-path` (the HuggingFace tokenizer directory).

`Llama3.2-1B_E2E` needs the same two items. Copy or mount them and update the placeholders in its JSON before you select that id. A first reply only needs Olmo.

### Prerequisites

Before the commands below, finish board setup for your platform, program the PL and AI Engine overlay, and export `LD_LIBRARY_PATH` in the shell that starts the server. Those steps are in [Run on the target board](../README.md#run-on-the-target-board).

### Example commands

**Start the server.** Leave this terminal open.

```bash
export LD_LIBRARY_PATH=/usr/lib/python3.12/site-packages/voe/lib:/usr/lib/python3.12/site-packages/flexmlrt/lib:/usr/lib/python3.12/site-packages/onnxruntime/capi:/usr/lib/python3.12/site-packages/vart_ml/lib:/usr/lib/python3.12/site-packages/vart_x/lib
vart_llm_server --config /etc/vai/vart_llm_server/json_configs/server.json --port 8083
```

The console then prints the startup log. The paths below are the ones in [json_configs/](json_configs/). A run that points `--config` somewhere else prints that path instead.

```text
[INFO] model_catalog.cpp  server config /etc/vai/vart_llm_server/json_configs/server.json has 2 model(s), default=AMD-OLMo-1B-SFT-DPO_E2E
[INFO] model_catalog.cpp  model AMD-OLMo-1B-SFT-DPO_E2E config=/etc/vai/vart_llm_server/json_configs/AMD-OLMo-1B-SFT-DPO_E2E.json
[INFO] model_catalog.cpp  model Llama3.2-1B_E2E config=/etc/vai/vart_llm_server/json_configs/Llama3.2-1B_E2E.json
[INFO] main.cpp  API key check disabled (0 key(s))
[INFO] http_adapter.cpp  listening on 0.0.0.0:8083
[INFO] vart_session.cpp  Creating tokenizer from: /etc/vai/models/AMD-OLMo-1B-SFT-DPO_E2E/onnx_model
[INFO] vart_session.cpp  Loading LLM model 'AMD-OLMo-1B-SFT-DPO_E2E' (this may take 1-3 minutes). Please wait...
[INFO] ../common/llm/llm_context/vart_llm_context.cpp  Loading model bundle from: /etc/vai/models/AMD-OLMo-1B-SFT-DPO_E2E/model/model.rai
```

`listening on 0.0.0.0:8083` means the port is open. The model is not ready yet. The tensor lines below are normal. Wait for `model ready`. The first load takes 1 to 3 minutes.

```text
[INFO] ../common/llm/llm_context/vart_llm_context.cpp  PREFILL INPUT tensors: 2
[INFO] ../common/llm/llm_context/vart_llm_context.cpp    prefill_input_ids: dtype=11 shape=[1,128] strides=[128,1] size=128 bytes=1024
[INFO] ../common/llm/llm_context/vart_llm_context.cpp    prefill_attention_mask: dtype=11 shape=[1,128] strides=[128,1] size=128 bytes=1024
[INFO] ../common/llm/llm_context/vart_llm_context.cpp  PREFILL OUTPUT tensors: 1
[INFO] ../common/llm/llm_context/vart_llm_context.cpp    prefill_logits: dtype=6 shape=[1,128,50304] strides=[6438912,50304,1] size=6438912 bytes=12877824
[INFO] ../common/llm/llm_context/vart_llm_context.cpp  DECODE INPUT tensors: 2
[INFO] ../common/llm/llm_context/vart_llm_context.cpp    decode_input_ids: dtype=11 shape=[1,1] strides=[1,1] size=1 bytes=8
[INFO] ../common/llm/llm_context/vart_llm_context.cpp    decode_attention_mask: dtype=11 shape=[1,128] strides=[128,1] size=128 bytes=1024
[INFO] ../common/llm/llm_context/vart_llm_context.cpp  DECODE OUTPUT tensors: 1
[INFO] ../common/llm/llm_context/vart_llm_context.cpp    decode_logits: dtype=6 shape=[1,1,50304] strides=[50304,50304,1] size=50304 bytes=100608
[INFO] ../common/llm/llm_context/vart_llm_context.cpp  LLM config: vocab_size=50304, eos_count=1, pad_token_id=1, max_seq_len=128, compiled_past_seq_len=2
[INFO] vart_session.cpp  model ready id=AMD-OLMo-1B-SFT-DPO_E2E format=olmo
```

`model ready` means you can send a request. This Olmo model fits 128 tokens (`max_seq_len=128`).

**On the board**, leave the server running in the first terminal and open a second one, for example with `ssh <user_name>@<board_ip>`. In the second terminal, check the server health, list the models, and then send one completion request.

```bash
curl -sS http://localhost:8083/health
```

```json
{"status":"idle","ready":true,"model":"AMD-OLMo-1B-SFT-DPO_E2E"}
```

While the model loads, `status` is `loading` and `ready` is false. A completion during that time returns HTTP 503. Repeat `/health` until the body is the ready line.

```bash
curl -sS http://localhost:8083/v1/models
```

`data[].id` lists `AMD-OLMo-1B-SFT-DPO_E2E` and `Llama3.2-1B_E2E`.

```bash
curl -sS http://localhost:8083/v1/models/AMD-OLMo-1B-SFT-DPO_E2E
```

```json
{"id":"AMD-OLMo-1B-SFT-DPO_E2E","object":"model","created":1795111791,"owned_by":"amd"}
```

The body is the one model object from that list. `/models/<id>` without `/v1` works too. The id is the whole rest of the path, so an id that contains `/` works, sent as it is or as `%2F`. An id that isn't in the catalog returns HTTP 404. A path longer than 256 characters returns the generic `Invalid URL (GET <path>)` 404.

```bash
curl -sS http://localhost:8083/v1/completions \
  -H "Content-Type: application/json" \
  -d '{
    "model": "AMD-OLMo-1B-SFT-DPO_E2E",
    "prompt": "Say hello",
    "max_tokens": 16
  }'
```

The answer is `choices[0].text`. Add `-H "Authorization: Bearer <key>"` to `/v1` requests when the server was started with an API key.

With `stream` true, each event has the new text in `choices[0].text`. The last chunk has `finish_reason`, then `data: [DONE]`.

```bash
curl -sS -N http://localhost:8083/v1/completions \
  -H "Content-Type: application/json" \
  -d '{
    "model": "AMD-OLMo-1B-SFT-DPO_E2E",
    "prompt": "Say hello",
    "max_tokens": 16,
    "stream": true
  }'
```

### From another host

HTTP needs the host to reach the board. A ping is only a reachability check. A network can block ping and still allow the curls below. On the host:

```bash
ping -c 3 <board-ip>
```

On the board:

```bash
ping -c 3 <host-ip>
```

Then run the same three commands from the host, with the board address:

```bash
curl -sS http://<board-ip>:8083/health
```

```bash
curl -sS http://<board-ip>:8083/v1/models
```

```bash
curl -sS http://<board-ip>:8083/v1/completions \
  -H "Content-Type: application/json" \
  -d '{
    "model": "AMD-OLMo-1B-SFT-DPO_E2E",
    "prompt": "Say hello",
    "max_tokens": 16
  }'
```

### If the first reply fails

| What you see | What to do |
| --- | --- |
| `curl` cannot connect | The server is not running, or the port is not `8083`. Check the start command. |
| `/health` says `"ready":false` | The model is still loading. Wait 1 to 3 minutes and run `/health` again. A completion during the load returns HTTP 503. |
| `/health` never becomes ready, and the log names a missing file | The model or tokenizer path does not match the JSON. Edit the JSON, then start the server again. The field names are in [json_configs/README.md](json_configs/README.md). |
| `ping` gets no reply | Ping can be blocked while HTTP still works. Run the curls. If those cannot connect, the host cannot reach the board. |
| HTTP 503, queue is full | The board is still answering the previous question. Wait until `/health` says `"status":"idle"`. |
| The answer stops and the finish reason is `length`, or `error.code` is `context_length_exceeded` | The reply hit `max_tokens` or the compiled context window. The cases, the HTTP status, and the message text are in [Request results](#request-results). |

### Other start options

- **Run from this source directory** with the sample catalog (`json_configs/server.json`, port `8083`). From any other directory, pass the full path to that file:

```bash
vart_llm_server --config json_configs/server.json --port 8083
```

- **Run with log level RESULT**:

```bash
vart_llm_server --config /etc/vai/vart_llm_server/json_configs/server.json --port 8083 --log-level 3
```

- **Require an API key**:

```bash
VART_LLM_API_KEY=mykey vart_llm_server --config /etc/vai/vart_llm_server/json_configs/server.json --port 8083
```

- **Print help and exit**:

```bash
vart_llm_server --help
```

## Configuration JSON Guide

The catalog and per-model fields (types, defaults, and which keys the server reads) are documented in [json_configs/README.md](json_configs/README.md).

## Request results

A successful reply returns HTTP 200. A refused request returns a JSON `error` object.

- `finish_reason` is `stop` when the model emits EOS or hits a `stop` string. It is `length` when the token budget or the context window runs out.
- `usage.total_tokens` = `usage.prompt_tokens` + `usage.completion_tokens`.
- On a cache hit, `prompt_tokens` is the previous reply's `total_tokens` plus this prefill, minus one when that reply's last token is repeated at the start of this prefill. This prefill also includes the end-of-turn token that closes the previous reply (`<|im_end|>` for `chatml`, `<|eot_id|>` for `llama3`, `<｜end▁of▁sentence｜>` for `deepseek`, EOS for `olmo`), as a cache miss does after each earlier reply. `prompt_tokens_details.cached_tokens` is the previous total with the same one-token adjustment. A cache miss sets `cached_tokens` to 0 and `prompt_tokens` to this prefill. `POST /v1/messages/count_tokens` does not use this running total.
- `POST /v1/messages/count_tokens` returns `{"input_tokens": N}`, where N is the prefill of a cache miss for the same messages: the chat template, BOS, the system prompt (the request's, else the config's), and every turn. For one user message N equals `prompt_tokens` of that request. With earlier turns N can differ by a few tokens from a cache hit's `prompt_tokens`, because the earlier replies are re-encoded from their text. Counting does not change the KV cache or the stored conversation, so the next chat request still gets its cache hit.
- If `max_tokens` is omitted or `null`, it is treated as `-1`. The server then generates until EOS or until the window is full. Shift does not run for this budget.
- The `responses` route treats `max_output_tokens` the same as `max_tokens`. Its errors name `max_output_tokens`.
- A chat reply whose first text is `<think>`, or any reply of a model flagged as a reasoning model, is split as vLLM does. A model is flagged by `"reasoning-model": true` in the `tokenizer-config` block of its per-model JSON, see [Reasoning models](json_configs/README.md#reasoning-models). `message.content` holds only the answer after `</think>`, without the blank lines that follow the tag. `message.reasoning_content` holds the text between the tags. When the budget runs out before `</think>`, `content` is `""` and `finish_reason` is `length`. A stream sends the reasoning as `delta.reasoning_content` chunks, then the answer as `delta.content` chunks. `completion_tokens_details.reasoning_tokens` counts every generated token from the first one through the token that completes `</think>`, including that token and tokens with no text. It is part of `completion_tokens` and is the same with and without `stream`. Other replies have no `reasoning_content` and report `reasoning_tokens` 0.
- With `logprobs` on a chat stream, a chunk carries the logprobs of every token since the previous chunk. Text that might be the start of `<think>` or `</think>` is held back, so one chunk can carry several tokens' text and logprobs. Logprobs of a token whose text sends nothing, such as the `<think>` tag itself, go on the next chunk, or on the `finish_reason` chunk at the end. Across the stream every generated token appears once, as in the non-streaming `logprobs.content`.
- `/v1/responses` splits the same replies. The reasoning is a first `output` item of type `reasoning` (`summary` `[]`, `content` `[{"type": "reasoning_text", "text": ...}]`), and the `message` item and `output_text` hold only the answer. `usage.output_tokens_details.reasoning_tokens` counts the reasoning tokens as chat does. A stream sends the reasoning item at `output_index` 0 with `response.reasoning_text.delta` events, then the message at `output_index` 1. A `reasoning` item in `input` is accepted and left out of the prompt, so `output` can be sent back as the next `input`.
- `/v1/messages` accepts only `thinking.type` `disabled`, so, as in the Anthropic API, the reasoning is not returned. The `text` block and the `text_delta` events hold only the answer. `usage.output_tokens` still counts the reasoning tokens.
- `/v1/completions` continues the prompt as plain text and returns it unchanged, including a `<think>` block. The completions object has no reasoning field.

In the tables below, `N` is the request's token count, `W` is the window, `<id>` is the model id, and `<field>` is the JSON field that was rejected.

### Context window terms

- **Window**: the compiled context size. The startup log prints it as `max_seq_len`.
- **Free space**: the window minus the tokens already in the KV cache after prefill.
- A context error is HTTP 400 `invalid_request_error` with `error.code` = `context_length_exceeded`. `error.param` is `messages`, `prompt` on `/v1/completions`, or `input` on `/v1/responses`, and the message uses the same word. The message gives the window (`W`) and the prompt length (`N`).

### Context window

KV cache shifting is set in `inference-config.runner-options`:

| Option | Example value | Meaning |
| --- | --- | --- |
| `llm-kvcache-shift` | object | Turns cache shifting on. It runs only during decode and only when `max_tokens` > 0. The shipped model JSON includes this object. |
| `llm-kvcache-shift.llm-kv-n-keep` | `-1` | Prefix tokens kept on a shift. `-1` keeps the first prompt, `0` keeps no prefix. |
| `llm-kvcache-shift.llm-kv-n-discard` | `0` | Tokens dropped on a shift. `0` drops half of the remaining tokens after the kept prefix. |

| Condition | Result | Message |
| --- | --- | --- |
| `max_tokens` is omitted or `-1` (shift on or off) | HTTP 200. Generation runs until the free space is used up, then `finish_reason` is `length` and the total tokens equal the window. The cache is not shifted. | None |
| Shift is off and `max_tokens` > 0 | HTTP 200. The budget is the smaller of `max_tokens` and the free space. `finish_reason` is `length`. If there is no free space, `completion_tokens` is 0. | None |
| Shift is on and `max_tokens` > 0 | HTTP 200. The budget is `max_tokens`. The cache shifts when it fills, so the total can go past the window. If a decode step still can't fit, the reply contains the text generated so far. | None |
| The prompt is longer than the window | HTTP 400 `context_length_exceeded`, returned before prefill. | `This model's maximum context length is W tokens. However, your messages resulted in N tokens. Please reduce the length of the messages.` |
| The prompt is exactly the window size, or the cache is already full | HTTP 400 `context_length_exceeded`, returned right away. | `This model's maximum context length is W tokens. However, your messages leave no room for the completion. Please reduce the length of the messages.` |

Example:

```json
{
  "error": {
    "message": "This model's maximum context length is 2048 tokens. However, your messages resulted in 20013 tokens. Please reduce the length of the messages.",
    "type": "invalid_request_error",
    "param": "messages",
    "code": "context_length_exceeded"
  }
}
```

**Streaming:** If the request fails before the first event, the server returns the same status and body as above. If it fails after streaming has started, the server sends `data: {"error": ...}` as the next event and closes the stream.

### Conversation cache

The server stores the last successful conversation for the loaded model. A reply that ends with `stop` or `length` is stored, even if it filled the window. The system prompt is part of the stored conversation. It is the request's `system` and `developer` messages, joined in order, or the model JSON's `tokenizer-config.system-prompt` when the request has none. Responses `instructions` and the Anthropic `system` field arrive as a system message. A request whose system prompt differs from the stored one is a miss, so the cache is cleared and the new system prompt is prefilled. An assistant message that holds only the answer of a stored `<think>` reply matches that reply. On that hit the KV cache still holds the whole reply, reasoning included, so the model sees its earlier reasoning. On a miss the reasoning is not sent, because `reasoning_content` is left out of the prompt. The same follow-up can therefore get a different reply after a hit than after a miss.

| Condition | Result | Message |
| --- | --- | --- |
| The request repeats the stored conversation and adds one new user message. This also works after a shift dropped part of the cache. | HTTP 200. The log shows `prompt cache hit` and only the new user message is prefilled. | Normal reply |
| The request doesn't match the stored conversation, for example on the first turn or a new question. | HTTP 200. The KV cache is cleared and the log shows `prompt cache miss` or `prompt cache empty`. The whole conversation is prefilled in the model's prompt format, and the log shows `replaying N earlier turns`. `prompt_tokens` counts all of it. The next request that adds one user message is a hit. A conversation longer than the window is HTTP 400 `context_length_exceeded`. | Normal reply |
| The previous call failed because the cache was full. | The stored conversation and the cache are kept. Sending the same follow-up fails again. A different question clears the cache and runs. | `This model's maximum context length is W tokens. However, your messages leave no room for the completion. ...` |

### Client disconnect

| Condition | Result |
| --- | --- |
| The client disconnects during a streaming request. | Generation stops at the next token, the conversation cache is cleared, and `/health` shows `"status":"idle"`. |
| The client disconnects during a non-streaming request. | The server keeps generating until the reply is complete, and `/health` shows `"status":"busy"` until it finishes. |

No error body is sent in either case because the connection is already closed.

### Request rejected before the model runs

Errors use the OpenAI error object. `error.type` is `invalid_request_error`, `error.param` names the rejected field (for example `messages[0].role` or `temperature`), and `error.code` is an OpenAI code string or null. Unknown JSON fields are ignored. The rows below show the chat route. [Converted routes](#converted-routes) lists the changes for `/v1/responses` and `/v1/messages`. The `/v1/messages` routes use the Anthropic error object instead, see [Anthropic errors](#anthropic-errors).

| Condition | Status, `error.code` | Message |
| --- | --- | --- |
| The body is empty or is not valid JSON. | 400, null | `We could not parse the JSON body of your request. (HINT: ...)` |
| The body is valid JSON but not an object. | 400, `invalid_type` | `Invalid type for the request body: expected an object, but got an array instead.` |
| A required field is missing: chat `messages`, completions `prompt`, a message `role`, the `content` of a `user`, `system`, or `developer` message, or a content part `type` or `text`. | 400, `missing_required_parameter` | `Missing required parameter: '<field>'.` |
| `messages` is an empty array. | 400, `empty_array` | `Invalid 'messages': empty array. Expected an array with minimum length 1, but got an empty array instead.` |
| A field has the wrong JSON type, for example `max_tokens` is a string or `stream` is not a boolean. `temperature` and `top_p` expect a decimal. | 400, `invalid_type` | `Invalid type for '<field>': expected an integer, but got a string instead.` |
| A field the server does not validate has the wrong type, for example inside an Anthropic `system` block. The log has the parser text. | 400, `invalid_type`, param null | `Invalid type for a field in the request body.` |
| A value is not in the OpenAI list: a message role that is not `system`, `developer`, `user`, or `assistant` (`developer` is treated as `system`), a content part `type`, or a `response_format.type`. | 400, `invalid_value` | `Invalid value: '<value>'. Supported values are: ...` |
| No user message is last after system messages are removed, for example only system messages are sent. | 400, `invalid_value` | `Invalid 'messages': the last message that is not 'system' or 'developer' must have role 'user'.` |
| `model` is missing. | 400, null | `you must provide a model parameter` |
| The model id isn't in the catalog. | 404, `model_not_found` | ``The model `<id>` does not exist or you do not have access to it.`` |
| `GET /v1/models/{model}` names an id that isn't in the catalog. | 404, `model_not_found`, `param` `model` | `The model '<id>' does not exist` |
| A value is out of range: `max_tokens` (1 to 2147483647, or `-1`), `temperature` (0 to 2), `top_p` (0 to 1), `presence_penalty` and `frequency_penalty` (-2 to 2), `n` (1 to 128), `top_k` (0 or more), `seed` (signed 64-bit), `top_logprobs` (0 to 20), or completions `logprobs` (0 to 5). | 400, `integer_below_min_value`, `integer_above_max_value`, `decimal_below_min_value`, or `decimal_above_max_value` | `Invalid 'temperature': decimal above maximum value. Expected a value <= 2, but got 3 instead.` |
| `stop` has more than 4 strings (chat and completions). | 400, `array_above_max_length` | `Invalid 'stop': array too long. Expected an array with maximum length 4, but got an array with length 5 instead.` |
| `top_logprobs` is set without `logprobs: true`. | 400, `invalid_value` | `Invalid 'top_logprobs': 'logprobs' must be true when 'top_logprobs' is set.` |
| `stream_options` is set without `stream: true`. | 400, null | `The 'stream_options' parameter is only allowed when 'stream' is enabled.` |
| An unsupported field is set: `tools` (non-empty), `parallel_tool_calls`, `functions`, `repetition_penalty`, `logit_bias`, `reasoning_effort`, `reasoning`, `audio`, `web_search_options`, `chat_template_kwargs`, `grammar`, `json_schema`, a `stream_options` key other than `include_usage` or `include_obfuscation`, a message `tool_calls`, a `reasoning_content` on a message that is not `assistant`, or completions `suffix`. An `assistant` `reasoning_content` is accepted and left out of the prompt. | 400, `unsupported_parameter` | `Unsupported parameter: '<field>' is not supported with this model.` |
| A field has an OpenAI value VART can't serve: `presence_penalty` or `frequency_penalty` other than 0, `tool_choice` other than `none`, `function_call` other than `none`, `modalities` with `audio`, a `response_format.type` of `json_object` or `json_schema`, a `tool` role, an `image_url`, `input_audio`, `file`, or `refusal` content part (a `refusal` part is accepted in an `assistant` message), or more than one completions prompt with `stream: true`. | 400, `unsupported_value` | `Unsupported value: '<field>' does not support <value> with this model. ...` |
| `embeddings` or `moderations` is called. | 400, null | `This endpoint requires a model capability not provided by vart_llm` |
| The URL doesn't match any route, or the route doesn't take that method. OpenAI also returns 404 here, not 405. | 404, null | `Invalid URL (<METHOD> <path>)`, for example `Invalid URL (POST /v1/models/x)` |
| `--api-key` is set and no key is sent, or the header is only `Bearer`. `GET /health` and `GET /v1/health` don't need a key. The response header is `WWW-Authenticate: Bearer`. | 401, null | `You didn't provide an API key. You need to provide your API key in an Authorization header using Bearer auth (i.e. Authorization: Bearer YOUR_KEY).` |
| `--api-key` is set and the key is wrong. | 401, `invalid_api_key` | `Incorrect API key provided: XXXXX` |

### Converted routes

`/v1/responses` and `/v1/messages` are converted to a chat request, then checked by the same rules. `/v1/responses` returns the OpenAI error object above. `/v1/messages` returns the Anthropic error object, see [Anthropic errors](#anthropic-errors).

| Route | Difference from chat |
| --- | --- |
| `/v1/responses` | The conversation field is `input`. These are rejected before conversion with `unsupported_parameter` or `unsupported_value`: `reasoning`, non-empty `tools`, a `text.format.type` of `json_object` or `json_schema` (another value is `invalid_value`), a `function_call` or `function_call_output` item (`input[i].type`), and an `input_image` or `input_file` part (`input[i].content[j].type`). Errors found while converting `input` name the item, for example `input[0].role`. Errors found after conversion name only `input`, because the converted message index does not match the `input` index. `max_output_tokens` is checked like `max_tokens`. A context error has `param` `input`. `truncation` `auto` is `unsupported_value`, because VART does not drop input; `disabled` is the only value that runs. `previous_response_id` must name a stored response (see [Stored objects](#stored-objects)); an unknown id is HTTP 400 with `param` `previous_response_id`. `store` false means the response is not kept, and `metadata` is echoed. `service_tier`, `user`, and `include` are type-checked (`include` values against the spec list) and otherwise ignored. |
| `/v1/messages` | The request uses the Anthropic format and errors use the Anthropic object, see [Anthropic errors](#anthropic-errors). A content block other than `text` (`tool_use`, `tool_result`, `thinking`, `image`, and others) is rejected before conversion with `unsupported_value` and `param` `messages[i].content[j].type`. `thinking.type` other than `disabled` is `unsupported_value`. `/v1/messages/count_tokens` uses the same block check. Other message errors name only `messages`, because the `system` field is added as a first message. `max_tokens` may be omitted (default 4096), unlike the Anthropic API. |

### Anthropic errors

`/v1/messages`, `/v1/messages/count_tokens`, and the same routes without `/v1` return the Anthropic error object. The checks and the HTTP status are the same as for chat. Only the body changes:

```json
{"type": "error", "error": {"type": "invalid_request_error", "message": "Unsupported value: 'messages[1].content[0].type' does not support 'tool_use' with this model. Only 'text' is supported."}}
```

- `error` has only `type` and `message`. There is no `param` or `code`. The message names the field.
- `error.type` follows the status: 400 `invalid_request_error`, 401 `authentication_error`, 404 `not_found_error`, 503 `overloaded_error`, and other 5xx `api_error`.
- A missing key is 401 with `x-api-key header is required`. A wrong key is 401 with `invalid x-api-key`. Both Authorization and X-Api-Key headers are accepted.
- A stream that fails after the first event sends `event: error` with the same object.
- Routes other than these, for example `GET /v1/models`, keep the OpenAI error object.

### Stored objects

`/v1/responses` keeps each response unless the request sets `store` to false (default true). `/v1/chat/completions` keeps a completion only when the request sets `store` to true (default false). Only non-stream chat completions are kept. The store is in memory. It holds the newest 256 objects and drops the oldest first. It is lost when the server restarts.

| Route | Result |
| --- | --- |
| `GET /v1/responses/{id}` | The stored Response object. |
| `GET /v1/responses/{id}/input_items` | `object` `list`. The input as messages with `input_text` parts. |
| `DELETE /v1/responses/{id}` | `{"id", "object": "response", "deleted": true}`. |
| `GET /v1/chat/completions` | `object` `list`, newest first. |
| `GET /v1/chat/completions/{id}` | The stored `chat.completion`. |
| `DELETE /v1/chat/completions/{id}` | `{"id", "object": "chat.completion.deleted", "deleted": true}`. |

An id that is not in the store returns HTTP 404 `invalid_request_error`, for example `No response found with id '<id>'.`. These routes exist only under `/v1`.

`previous_response_id` puts the stored turns of that response before the new input. The stored turns are the messages the server received for that response, plus its reply. VART keeps one KV cache. When the stored turns do not match that cache, VART clears it and prefills the stored turns and the new input, as it does for any request that does not extend the cached conversation.

### Differences from OpenAI

- `max_tokens: -1` is accepted and means no limit (llama.cpp extension). OpenAI rejects it.
- `seed` is passed to the sampler as its low 32 bits, because the sampler takes a 32-bit seed. OpenAI takes a signed 64-bit seed, so two seeds that differ only above bit 31 give the same sample.
- `top_p` 0 is sent to the sampler as 1e-6, the smallest value it takes. OpenAI accepts 0.
- `/v1/responses` accepts `max_output_tokens` from 1. OpenAI requires 16 or more.
- `stream_options.include_obfuscation` is accepted and ignored. The stream text is not obfuscated.
- `service_tier` (`auto`, `default`, `flex`) is accepted and ignored. Every response reports `default`.

### Server busy, loading, or failed

| Condition | Error | Message |
| --- | --- | --- |
| Another request is already running or waiting (`/health` shows `"status":"busy"`). | 503 `server_error` | `The VART queue is full` |
| The model is still loading (`"status":"loading"`, `"ready":false`). | 503 `server_error` | `Model '<id>' is loading; retry shortly` |
| The server is shutting down. | 503 `server_error` | `The VART worker is stopping` |
| An internal failure: the default model didn't load, the KV cache couldn't be cleared, the tokenizer returned no tokens, or prefill or decode failed for a reason other than a full context. | 500 `server_error` | `Failed to load model '<id>'`, `session reset failed`, `tokenizer returned an empty sequence`, `prefill failed`, or `decode failed` |
| An unexpected exception in a request handler. The log has the exception text. | 500 `server_error` | `The server had an error while processing your request.` |

If the default model fails to load, `/health` sets `last_error` to `Failed to load default model '<id>'`.

## Architecture

A request passes through these layers:

- `httplib::Server` in `third_party/cpp-httplib/` owns the socket, parses the HTTP request, and writes the response, including a chunked SSE body.
- `HttpAdapter` (`http_adapter.hpp`, `http_adapter.cpp`) wraps that library. It listens, checks the API key, serves `GET /health`, and logs each exchange. `AdapterRequest` and `AdapterResponse` are the plain structs the rest of the program uses, so those files do not include cpp-httplib. `SseQueue` holds SSE chunks while generation is still running. Its `Pop` result is `Chunk`, `Wait`, or `Done`.
- `ApiParser` turns the OpenAI JSON into a job for `VartWorker`. The worker calls `VartSession`, which calls `VartLlmContext`.

The same path is drawn in three files under `internal_docs/`: [server start](internal_docs/flow-server-start.md), [model load and GET /v1/models](internal_docs/flow-model.md), and [chat and completions](internal_docs/flow-chat-completion.md). Each vertical line is a source file. The step numbers are shared across the three files.

## Limitations

- **One request at a time.** The server holds one job. A second request sent while a job is running or waiting returns HTTP 503 with `The VART queue is full`. Clients need to wait until `/health` reports `"status":"idle"`, then send the next request.
- **Reasoning detection.** Without `reasoning-model` `true`, a reply that has `</think>` but no opening `<think>` is all answer. `/v1/completions` never splits the reply, see [Request results](#request-results).
- **Not supported:**
  - Tool calling. Requests with `tools` or `tool_choice` return HTTP 400.
  - Structured output. A `response_format` other than plain text returns HTTP 400. `json_schema` and `grammar` are also rejected.
  - Embeddings and moderations. `POST /v1/embeddings` and `POST /v1/moderations` return HTTP 400.
  - Image and audio input.
- **One conversation cache for all clients.** The server keeps one KV cache for the loaded model, not one per client. A new request other than the current conversation clears the cache.
- **Switching models increases response latency.** Only one model is loaded on the device at any given time. Switching the model unloads the current model and loads the new model, hence increasing the latency of the response.
- **Inaccurate responses for large conversations.** Large conversations need a model with a larger context length for reasonable responses. Due to KV cache shift to support multi-turn (when context limit is reached), responses may be inaccurate due to missing in-between context information.

## Third-party software

Third-party licenses, versions, and the llama.cpp commit are listed in [THIRD_PARTY_NOTICES](THIRD_PARTY_NOTICES).
