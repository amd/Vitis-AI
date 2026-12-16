# Chat and completions

Read top to bottom. Each vertical line is one source file. Step numbers match [server start](flow-server-start.md) and [model load](flow-model.md).

Open `vart_session.cpp` at `complete` for steps 48 to 54. That function decides whether the old conversation stays in the KV cache, then calls `Generate`.

| File | What it does on this path |
| --- | --- |
| httplib | Accepted the connection at step 18. |
| `http_adapter.cpp` | API key, then the route lambda. `/health` goes busy and back to idle. |
| `api_parser.cpp` | JSON in, OpenAI JSON out. Builds the job and the token callback. |
| `vart_worker.cpp` | Wakes from step 29. Runs one job. Queue length is 1. |
| `vart_session.cpp` | `complete`. Drops system turns, keeps or clears KV, calls `Generate`. |
| `vart_llm_context.cpp` | `Generate`. Chat template, prefill, decode, one callback per token. |

A completion and a chat with `stream` false share steps 40 to 58. The split is step 42. Chat or completions with `stream` true stop after step 42 and uses steps 60 to 69.

## One JSON reply

The HTTP thread blocks at step 45 until step 57. The worker thread is the one inside `vart_session` for steps 48 to 54.

```mermaid
sequenceDiagram
  participant H as httplib
  participant A as http_adapter.cpp
  participant P as api_parser.cpp
  participant W as vart_worker.cpp
  participant S as vart_session.cpp
  participant C as vart_llm_context.cpp

  Note over H: pool thread from step 18
  H->>A: 40 pre_routing callback from step 14
  H->>A: 41 route callback from step 16
  A->>P: 42 route lambda from step 6
  Note right of P: chat is ApiParser::chat, completions is ApiParser::completions
  P->>P: 43 prepare_request
  Note right of P: completions makes one user message from prompt
  P->>W: 44 worker.run(job lambda)
  Note right of P: callback set in the job: on_token, cancelled
  Note over P: 45 HTTP thread blocks on future.get
  Note over W: wakes the wait at step 29
  W->>W: 46 compare model id with session.model_id
  Note right of W: a different id runs steps 35 to 37
  W->>A: 47 publish RUNNING
  Note right of A: callback from step 8 calls set_busy
  W->>S: 48 job calls VartSession::complete
  S->>S: 49 dialogue_turns drops system messages
  S->>S: 50 same old turns plus one new user line
  Note right of S: yes, keep KV. no, ClearKVCache
  S->>S: 51 options_from_model then apply_request
  S->>C: 52 Generate new user text, or GenerateConversation on a miss
  Note right of C: TokenCallback from to_token_callback, CancelCallback from cancelled
  C-->>S: 53 each token, then the GenerationResult
  S->>S: 54 store resident turns and the assistant text
  S-->>W: 54 return VartCompletion
  W->>A: 55 publish READY
  Note right of A: callback from step 8 calls set_ready
  W-->>P: 56 promise.set_value
  Note over P: 57 future.get returns, worker sleeps at step 29
  P-->>H: 58 JSON body
```

| No | File | Function | Calls | Callback set here |
| --- | --- | --- | --- | --- |
| 40 | httplib | pre-routing callback from step 14 | API key check | none |
| 41 | httplib | route callback from step 16 | the lambda stored at step 6 | none |
| 42 | http_adapter.cpp | that lambda | `ApiParser::chat` or `ApiParser::completions` | none |
| 43 | api_parser.cpp | `prepare_request` | catalog lookup | none. Unknown model returns before step 44. Completions copies `prompt` into one user message |
| 44 | api_parser.cpp | `generate` | `VartWorker::run` | job lambda. Inside it, `on_token` saves token text and `cancelled` returns false |
| 45 | vart_worker.cpp | `run` | push `jobs_`, `cv_.notify_one`, `future.get` | the HTTP thread waits. If a job is already queued, this returns HTTP 503 and steps 46 to 58 do not run |
| 46 | vart_worker.cpp | `worker_main` | `catalog.find`, compares `session.model_id` | none. Another id runs steps 35 to 37, then comes back |
| 47 | vart_worker.cpp | `publish(RUNNING)` | status callback from step 8 | none. That callback calls `set_busy` |
| 48 | vart_worker.cpp | job lambda from step 44 | `VartSession::complete` | none. `on_token` and `cancelled` were created at step 44 and are passed in |
| 49 | vart_session.cpp | `dialogue_turns` | | drops every `system` message from the turns. `client_system_prompt` joins them into the system prompt, or the config's `system-prompt` is used. A changed system prompt is a cache miss, and the context adds the new one on the first turn after the clear |
| 50 | vart_session.cpp | `complete` | `ClearKVCache` only on a miss | if `resident_` is exactly the earlier turns, the next call sends only the new user text. Any other transcript clears the cache and is prefilled whole |
| 51 | vart_session.cpp | `options_from_model`, `apply_request` | | copies temperature, top_p, top_k, and seed from the JSON body onto the sampler options |
| 52 | vart_session.cpp | `complete` | `Generate` on a hit or a single turn, `GenerateConversation` on a miss with earlier turns (`earlier_exchanges` pairs them) | `TokenCallback` is `to_token_callback(on_token)`. `CancelCallback` is true when `cancelled` from step 44 is true, or when `on_token` returned false |
| 53 | vart_llm_context.cpp | `Generate` | prefill, decode | on a hit the prefill starts with the format's end-of-turn id (`TurnEndId`), which closes the previous reply. `GenerateConversation` puts the same id after each earlier reply. Calls the token callback once per sampled token. No new callback is stored |
| 54 | vart_session.cpp | `complete` | writes `resident_` | on a normal finish, saves all the request's turns plus the assistant reply. Returns `VartCompletion` to the worker |
| 55 | vart_worker.cpp | `publish(READY)` | status callback from step 8 | none. That callback calls `set_ready` |
| 56 | vart_worker.cpp | `worker_main` | `promise.set_value` | none. The worker then waits again at step 29 |
| 57 | api_parser.cpp | `future.get` | unblocks step 45 | none |
| 58 | api_parser.cpp | `chat_body` or the completions JSON | writes the socket body | chat: `chat.completion` and `choices[0].message.content`. completions: `text_completion` and `choices[0].text` |

## Chat and completions stream

`ApiParser::chat` and `ApiParser::completions` come here only when `stream` is true. Completions streams `text_completion` chunks, with the new text in `choices[0].text` and no role chunk. Steps 48 to 54 still run. The difference is the callbacks set at step 61: `on_token` pushes a chunk instead of saving text for the final JSON.

The HTTP thread waits only until step 63, then reads `SseQueue` while the worker is still inside step 52.

```mermaid
sequenceDiagram
  participant H as httplib
  participant A as http_adapter.cpp
  participant P as api_parser.cpp
  participant W as vart_worker.cpp
  participant S as vart_session.cpp
  participant C as vart_llm_context.cpp

  Note over P: step 42 saw stream true
  P->>P: 60 make SseQueue
  P->>W: 61 worker.submit(job, on_done)
  Note right of W: callback set: on_done
  Note right of P: on_token pushes the queue, cancelled reads the queue
  P->>P: 62 SseQueue::wait_first
  Note over P: 63 HTTP thread waits for the first chunk
  W->>S: 64 job calls VartSession::complete
  Note right of S: steps 49 to 54, then Generate at step 52
  S->>C: 65 Generate
  C-->>P: 66 on_token pushes one SSE chunk
  P->>H: 67 write_response pops SseQueue
  H->>P: 68 client closed, SseQueue::cancel
  Note right of S: on_token returns false, CancelCallback stops Generate
  W->>P: 69 on_done calls SseQueue::finish
```

| No | File | Function | Calls | Callback set here |
| --- | --- | --- | --- | --- |
| 60 | api_parser.cpp | `ApiParser::chat` or `ApiParser::completions` | `std::make_shared<SseQueue>` | none |
| 61 | api_parser.cpp | `open_stream` | `VartWorker::submit` | `on_done`, run by the worker after the job, calls `SseQueue::finish`. The job sets `on_token` and `cancelled` for `VartSession::complete` |
| 62 | api_parser.cpp | `SseQueue::wait_first` | waits on the queue `cv_` | none |
| 63 | api_parser.cpp | `open_stream` | returns `response.live` | none. A full queue returns HTTP 503 at step 61 and steps 64 to 69 do not run |
| 64 | vart_worker.cpp | job lambda from step 61 | `VartSession::complete` | none. Session steps 49 to 54 run, including `Generate` at step 52 |
| 65 | vart_session.cpp | `complete` | `Generate` | same two callbacks as step 52. Here `on_token` pushes `data:` lines and returns false when the queue is cancelled |
| 66 | vart_llm_context.cpp | `Generate` | the token callback | the job pushes `data: [DONE]` after `Generate` returns |
| 67 | http_adapter.cpp | `write_response` | `SseQueue::pop` | content callback on the httplib response. It waits between tokens |
| 68 | http_adapter.cpp | that content callback | `SseQueue::cancel` | none. Step 65 then stops `Generate` |
| 69 | vart_worker.cpp | `on_done` from step 61 | `SseQueue::finish` | none. Step 67 sees `Done` and the HTTP thread goes back to waiting at step 18 |
