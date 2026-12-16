# vart_llm_server smoke tests

These scripts are the repeatable checks. A first reply does not need them. Send the curl in [README.md](../README.md) first, and come back here when you want the same checks run as a script.

Two scripts hit the same server. Most checks run in both. A row marked "curl only" or "SDK only" below runs in one script.

| Script | Where to run | Needs |
|---|---|---|
| [curl_smoke.sh](curl_smoke.sh) | VE2 board or any host that can reach it | `curl`, `python3` (stdlib only) |
| [openai_sdk_smoke.py](openai_sdk_smoke.py) | A host that can reach the board | `pip install openai` |

Run the curl script on the board against `127.0.0.1`. Run either script from another computer against the board address. `10.10.70.3` below is an example address. Use your board's address. The port is `8083`, the same port as [README.md](../README.md).

```bash
bash tests/curl_smoke.sh --host 127.0.0.1 --port 8083
bash tests/curl_smoke.sh --host 10.10.70.3 --port 8083
python3 tests/openai_sdk_smoke.py --host 10.10.70.3 --port 8083
```

Positional form for the curl script: `curl_smoke.sh IP PORT`.

## Arguments

| Argument | Default | Meaning |
|---|---|---|
| `--host` | `127.0.0.1` | Board address. Use `127.0.0.1` when the script runs on the board. |
| `--port` | `8083` | TCP port `vart_llm_server` is listening on. |
| `--model` | `AMD-OLMo-1B-SFT-DPO_E2E` | Catalog model id used by the main checks. The other shipped id, `Llama3.2-1B_E2E`, gets one extra chat. |
| `--api-key` | empty | Key the server was started with (`--api-key`). Leave empty when the server key check is disabled. |
| `--reasoning-model` | empty | SDK script only. Catalog id of a model with `tokenizer-config.reasoning-model` `true`. Empty skips the reasoning checks. |

Requests run one after another. The server keeps one VART job at a time.

Checks follow the OpenAI HTTP API, except the `/v1/messages` error rows, which follow the Anthropic error format. A passing call must return the OpenAI object (`chat.completion`, `chat.completion.chunk`, or `text_completion`). `choices[0].message.content` or `choices[].delta` must be present, `finish_reason` must be one of `stop`, `length`, `tool_calls`, or `content_filter`, and `usage.prompt_tokens`, `usage.completion_tokens`, and `usage.total_tokens` must be set with `total_tokens` equal to the sum. `completion_tokens` must not exceed the `max_tokens` sent on that call.

`temperature`, `top_p`, `max_tokens`, `stop`, and `stream` are not left at one setting. Each row below is a separate request.

| Check | temperature | top_p | max_tokens | stop | stream |
|---|---|---|---|---|---|
| chat | 0.2 | 1 | 8 | omitted | false |
| chat | 0.7 | 0.9 | 4 | `"\n"` (string) | false |
| chat | 1 | 0.5 | 6 | `["\n", "END"]` (array) | false |
| chat SSE | 0.3 | 0.8 | 8 | omitted | true, `stream_options.include_usage` true |
| completions | 0.8 | 0.95 | 8 | n/a (`prompt` is `Say hello`) | false |
| completions SSE | 0.8 | 0.95 | 8 | n/a (`prompt` is `Say hello`) | true, `stream_options.include_usage` true |
| completions SSE logprobs | 0.8 | 0.95 | 8 | n/a (`prompt` is `Say hello`) | true, `logprobs` 1 |
| multi-turn chat | 0.5 | 1 | 8 | omitted | false |

The SSE check requires `object` `chat.completion.chunk`, at least one `choices[].delta.content`, a usage object with non-zero token counts, and a final `data: [DONE]`. The SDK script reads the chunks through the OpenAI client and also reads the raw SSE body for `data: [DONE]`.

The completions SSE check requires `object` `text_completion`, at least one non-empty `choices[].text`, a chunk with `finish_reason`, a usage object with non-zero token counts, and a final `data: [DONE]`. The curl script also requires `finish_reason` to be `stop` or `length` and `usage.completion_tokens` not to exceed `max_tokens`. The SDK script reads the chunks through the OpenAI client and also reads the raw SSE body for `data: [DONE]`.

The completions SSE logprobs check requires every chunk with text to carry `logprobs` with exactly one entry in `tokens`, `token_logprobs`, `top_logprobs`, and `text_offset`. `text_offset` must increase from one chunk to the next.

Multi-turn messages are system, user, assistant, then user. The runner keeps only the turns already accepted on this server. A request that extends those turns reports `usage.prompt_tokens` as the running total and `usage.prompt_tokens_details.cached_tokens` as the part already stored. A request that does not extend them is prefilled with the whole conversation, so `usage.prompt_tokens` counts every turn and `cached_tokens` is 0.

Other checks:

| Check | OpenAI rule |
|---|---|
| GET /health | HTTP 200 and `ready: true`. This route is not part of the OpenAI API. It is the liveness check from the server requirements. The script retries while a model is still loading. |
| GET /v1/models | HTTP 200. `object` is `list`. `data[].id` contains both `--model` and the other shipped id (`AMD-OLMo-1B-SFT-DPO_E2E` and `Llama3.2-1B_E2E`). |
| GET /v1/models/{model} | HTTP 200 for `--model`. `object` is `model`, `id` is `--model`, `created` is an integer, `owned_by` is set. `/models/{model}` without `/v1` returns the same id. The SDK script calls `client.models.retrieve`. |
| POST /v1/models/{model} | HTTP 404, `error.type` `invalid_request_error`, message `Invalid URL (POST /v1/models/<id>)`. OpenAI also returns 404 here, not 405. |
| GET /v1/models/{model} unknown id | `no-such/model` and `no-such%2Fmodel` return HTTP 404, `error.type` `invalid_request_error`, `error.param` `model`, `error.code` `model_not_found`. The `/` in the id checks that the whole rest of the path is the id. The SDK script also expects `NotFoundError` from `client.models.retrieve`. |
| Chat, other model | One non-streaming chat on the catalog id that is not `--model`. `max_tokens` 8, `temperature` 0.2, `top_p` 1. The server may load that model before the first token. |
| Auth | No `--api-key`: `Authorization: Bearer` is not required. With `--api-key`: a missing key, or a header that is only `Bearer ` (curl only), is HTTP 401, `error.code` null, and the message says `You didn't provide an API key`. A wrong key is HTTP 401, `error.code` `invalid_api_key`, and the message says `Incorrect API key`. `GET /health` still needs no key. |
| Malformed JSON | Body `{` is HTTP 400. `error.type` is `invalid_request_error`, `error.code` is null, and the message says `We could not parse the JSON body`. `error` has `message`, `type`, `param`, and `code`. |
| Request errors (curl only) | Requests that must fail with `invalid_request_error`, checked for status, `error.code`, and `error.param`. Chat: unknown model (404 `model_not_found`), no `messages` (`missing_required_parameter`), empty `messages` (`empty_array`), role `bot` (`invalid_value`, `messages[0].role`), a user message with no `content` (`missing_required_parameter`, `messages[0].content`), only a system message or a trailing assistant message (`invalid_value`, `messages`), `max_tokens` 0 (`integer_below_min_value`) or `"8"` (`invalid_type`), `temperature` 3 (`decimal_above_max_value`), `top_p` -0.1 (`decimal_below_min_value`), `function_call` `auto` (`unsupported_value`), `modalities` `audio` (`unsupported_value`, `modalities[0]`), `prediction` a string (`invalid_type`), `tools` (`unsupported_parameter`), `max_tokens` 18446744073709551615 (`integer_above_max_value`), content part type `foo` (`invalid_value`) or `image_url` (`unsupported_value`, `messages[0].content[0].type`), `response_format.type` `json_object` (`unsupported_value`) or `foo` (`invalid_value`), `presence_penalty` 1 (`unsupported_value`), `n` 0 (`integer_below_min_value`), `stream_options` without `stream` (code null, `stream_options`), five `stop` strings (`array_above_max_length`). Completions: a `prompt` that is a number (`invalid_type`, `prompt`), `best_of` 3 with `n` 3 (`invalid_value`, `best_of`). Responses: no `input` (`missing_required_parameter`), role `bot` (`invalid_value`, `input[0].role`), `max_output_tokens` 0 (`integer_below_min_value`), a `function_call` item (`unsupported_value`, `input[1].type`), an `input_image` part (`unsupported_value`, `input[0].content[0].type`), `reasoning` (`unsupported_parameter`), `text.format.type` `json_object` (`unsupported_value`). Messages: a `tool_use` block (`unsupported_value`, `messages[1].content[0].type`). Chat also: `stop` `[]` (`empty_array`), `user` 5 (`invalid_type`), `store` `"yes"` (`invalid_type`), `service_tier` `bogus` (`invalid_value`), `metadata` a string (`invalid_type`) or `{"run": 1}` (`invalid_type`, `metadata.run`). Responses also: `truncation` `auto` (`unsupported_value`) or `smart` (`invalid_value`), `include` `bogus` (`invalid_value`, `include[0]`), an unknown `previous_response_id` (code null, `previous_response_id`), and a numeric `previous_response_id` (`invalid_type`). `POST /v1/moderations` (400, code null). |
| Unknown parameter | Body field `not_an_openai_parameter` is ignored. HTTP 200 and a normal `chat.completion`. `completion_tokens` stays within `max_tokens` 4. |
| Default values (curl only) | `n` 1, `presence_penalty` 0, and `frequency_penalty` 0 are accepted. HTTP 200 and a normal `chat.completion`. |
| Stored objects (curl only) | `POST /v1/responses` with `instructions` and `metadata` returns a Response object with `status` `completed` or `incomplete`, `store` true, `tools` `[]`, `tool_choice` `none`, and `usage` with `input_tokens_details.cached_tokens` and `output_tokens_details.reasoning_tokens`. `instructions` and `metadata` are echoed. `GET /v1/responses/{id}` returns the same id, and `GET .../input_items` lists the input as a user message. A request with `previous_response_id` returns HTTP 200. `DELETE` returns `deleted` true, and `GET` after that is HTTP 404 `invalid_request_error`. A stream sends `response.created`, `response.in_progress`, `response.output_item.added`, `response.content_part.added`, the deltas, the three `done` events, and `response.completed`, with `sequence_number` 0, 1, 2, and so on. The stream does not end with `[DONE]`, as in the Responses API. Chat with `store` true is listed by `GET /v1/chat/completions`, readable by id, and deleted. A chat without `store` is HTTP 404 on GET by id. |
| Oversize context | A prompt of `hello ` repeated 20000 times, with `max_tokens` 1, `temperature` 0.7, and `top_p` 0.9, is HTTP 400. `error.type` is `invalid_request_error`, `error.code` is `context_length_exceeded`, and `error.param` is `messages`. The message is `This model's maximum context length is W tokens. However, your messages resulted in N tokens. ...` with N greater than W. The body is not a stack trace. The curl script also sends the prompt with `stream: true` (same HTTP 400 body) and to `/v1/responses` as `input` (`error.param` is `input`). |
| count_tokens (curl only) | `POST /v1/messages/count_tokens` for the user message "Say hello" returns HTTP 200, and `input_tokens` equals `prompt_tokens` of the first chat check, which sends the same message. |
| count_tokens and the cache (curl only) | A chat turn "Say hello" (`temperature` 0), then `count_tokens` of that turn, its reply and "Say goodbye", then the same messages as a chat, then the same count. Both counts return HTTP 200 and the same `input_tokens`, and the second chat is a cache hit (`cached_tokens` above 0), so counting did not clear the cache. |
| Messages route errors (curl only) | `/v1/messages` and `/v1/messages/count_tokens` return the Anthropic object `{"type":"error","error":{"type","message"}}` with no `param` or `code`. Checked: a `tool_use` block, an unknown model (404 `not_found_error`), a missing `messages`, a `tool_result` block on `count_tokens`, an oversize prompt, and with `--api-key` a missing key (401 `authentication_error`, `x-api-key header is required`) and a wrong `x-api-key` (`invalid x-api-key`). |
| History replay (SDK only) | System, user "My name is Sam.", assistant "Nice to meet you, Sam.", user "What is my name?" is sent with `temperature` 0, then the last user message alone. The server did not generate that history, so the first request is a cache miss. Its `prompt_tokens` must be larger than the second request's, and its `cached_tokens` must be 0. |
| Chat stream logprobs (SDK only) | The same greedy chat (`temperature` 0, `max_tokens` 8, `logprobs` true) is sent without and with `stream`. The tokens in the stream chunks' `logprobs.content`, in order, must equal the non-streaming `logprobs.content` tokens. |
| Reasoning stream (SDK only, `--reasoning-model`) | The same greedy chat and Responses request (`temperature` 0, 256 tokens) is sent without and with `stream`. Chat: `reasoning_content` must be non-empty, the joined `delta.reasoning_content` and `delta.content` must equal the non-streaming message, and `completion_tokens_details.reasoning_tokens` must be the same in both and within `completion_tokens`. Responses: `output[0]` is a `reasoning` item in both, and `output_tokens_details.reasoning_tokens` and `output_text` are the same. |
| SDK error codes (SDK only) | Through the `openai` client: the oversize prompt raises `BadRequestError` with `code` `context_length_exceeded` and `param` `messages`; an unknown model raises `NotFoundError` with `code` `model_not_found`. |
