# Model load and GET /v1/models

Read top to bottom. Each vertical line is one source file. The number on an arrow is the step, shared with [server start](flow-server-start.md) and [chat](flow-chat-completion.md).

The `VartSession` from step 3 is first used here. `load` is the function to open in `vart_session.cpp`.

| File | What it does on this path |
| --- | --- |
| `vart_worker.cpp` | Calls `load`, then sleeps until a question arrives. |
| `vart_session.cpp` | Reads the model JSON, builds the runner, and keeps it in `ctx_`. |
| `vart_llm_context.cpp` | Tokenizer, sampler, and `CreateLlmRunner`. This is the long step. |
| `http_adapter.cpp` | Only the status callback from step 8. That is what `/health` shows. |

## Load

`/health` says `loading` from step 20 until step 28. A chat posted in that window is refused and does not enter `jobs_`.

```mermaid
sequenceDiagram
  participant W as vart_worker.cpp
  participant S as vart_session.cpp
  participant C as vart_llm_context.cpp
  participant A as http_adapter.cpp

  Note over W,S: worker thread from step 8, session from step 3
  W->>A: 20 publish LOADING
  Note right of A: callback from step 8 calls set_loading
  W->>S: 21 VartSession::load
  S->>S: 22 read the model JSON
  S->>C: 23 SetRunnerConfig, SetMultiTurnConfig, SetTensorTypeOverrides
  S->>C: 24 SetTokenizer
  S->>C: 25 CreateLlmRunner
  Note right of C: about 1 to 3 minutes
  S->>C: 26 SetSamplerParams, SetSampler
  S->>S: 27 save ctx_, clear resident turns
  W->>A: 28 publish READY
  Note right of A: callback from step 8 calls set_ready
  W->>W: 29 cv_.wait on jobs_
  Note over W: chat step 45 wakes this wait
```

| No | File | Function | Calls | Callback set here |
| --- | --- | --- | --- | --- |
| 20 | vart_worker.cpp | `publish(LOADING)` | status callback from step 8 | none. That callback calls `HttpAdapter::set_loading` |
| 21 | vart_worker.cpp | `worker_main` | `VartSession::load` | none. This is the first use of the session from step 3 |
| 22 | vart_session.cpp | `load` | `read_json` on the model file from `server.json` | |
| 23 | vart_session.cpp | `load` | `SetRunnerConfig`, `SetMultiTurnConfig`, `SetTensorTypeOverrides` | |
| 24 | vart_session.cpp | `load` | `Tokenizer::FromDirectory`, `SetTokenizer` | a second tokenizer stays in the session for token counts |
| 25 | vart_session.cpp | `load` | `CreateLlmRunner` | |
| 26 | vart_session.cpp | `load` | `create_sampler`, `SetSamplerParams`, `SetSampler` | |
| 27 | vart_session.cpp | `load` | stores `ctx_`, clears `resident_` | the session now has a model. Log line is `model ready` |
| 28 | vart_worker.cpp | `publish(READY)` | status callback from step 8 | none. That callback calls `set_ready`. `/health` is `idle` |
| 29 | vart_worker.cpp | `worker_main` | `cv_.wait` until `jobs_` is not empty | worker thread waits here until step 45 or step 61 |

A failed step 21 calls `publish(FAILED)` instead of step 28. The step 8 callback then calls `set_load_failed`.

## GET /v1/models

This command does not call `vart_session`. It only lists the names from `server.json`. The loaded model is unchanged.

`GET /v1/models/{model}` takes the same steps, but step 33 calls `ApiParser::model` instead. It looks up `path_tail` with `ModelCatalog::find` and returns that one entry, or HTTP 404 with `error.code` `model_not_found`.

```mermaid
sequenceDiagram
  participant H as httplib
  participant A as http_adapter.cpp
  participant P as api_parser.cpp

  Note over H: pool thread from step 18
  H->>A: 30 pre_routing callback from step 14
  H->>A: 31 route callback from step 16
  A->>P: 32 route lambda from step 6
  P->>P: 33 ApiParser::models
  Note right of P: catalog only, session is not called
  P-->>H: 34 HTTP 200, object list
```

| No | File | Function | Calls | Callback set here |
| --- | --- | --- | --- | --- |
| 30 | httplib | pre-routing callback from step 14 | API key check | none |
| 31 | httplib | route callback from step 16 | the lambda stored at step 6 | none |
| 32 | http_adapter.cpp | that lambda | `ApiParser::models` | none |
| 33 | api_parser.cpp | `ApiParser::models` | `ModelCatalog::models` | none. Does not call `VartSession` |
| 34 | api_parser.cpp | `json_response` | writes the model list | none |

## Request names another model

Chat step 46 jumps here when `body.model` is not the id already in the session, then returns to step 47. `load` is the same function as steps 22 to 27. It replaces `ctx_` and clears `resident_`, so the old conversation is gone.

```mermaid
sequenceDiagram
  participant W as vart_worker.cpp
  participant S as vart_session.cpp
  participant A as http_adapter.cpp

  Note over W: from chat step 46
  W->>A: 35 publish LOADING
  Note right of A: callback from step 8 calls set_loading
  W->>S: 36 VartSession::load for the new id
  Note right of S: steps 22 to 27 again, old ctx_ replaced
  W->>W: 37 back to the waiting job at step 47
```

| No | File | Function | Calls | Callback set here |
| --- | --- | --- | --- | --- |
| 35 | vart_worker.cpp | `publish(LOADING)` | status callback from step 8 | none |
| 36 | vart_worker.cpp | `worker_main` | `VartSession::load` | none. The body of `load` is steps 22 to 27 |
| 37 | vart_worker.cpp | `worker_main` | the job lambda | returns to step 47 |
