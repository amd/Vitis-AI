# Server start

Read the diagram from top to bottom. Each vertical line is one source file. An arrow is a function call from the file on the left to the file on the right. The number on the arrow is the step. The other two diagrams use these same numbers.

`vart_session.cpp` is created here and does no work yet. The first call into it is `load` at step 21 in [flow-model.md](flow-model.md). A question reaches it at step 48 in [flow-chat-completion.md](flow-chat-completion.md).

| File | What it owns |
| --- | --- |
| `main.cpp` | Process start. Builds the other objects and blocks in `listen`. |
| `vart_session.cpp` | The loaded model and the turns already in the KV cache. Empty until step 21. |
| `http_adapter.cpp` | HTTP front. Turns a socket request into a function call. |
| httplib | The socket library. Accepts connections on `0.0.0.0`. |
| `vart_worker.cpp` | The one thread allowed to call `vart_session`. Holds a reference to the session from step 7. |

The main thread blocks at step 17. Six HTTP threads wait at step 18. The worker thread leaves this picture at step 8 and continues at step 20.

```mermaid
sequenceDiagram
  participant M as main.cpp
  participant S as vart_session.cpp
  participant A as http_adapter.cpp
  participant H as httplib
  participant W as vart_worker.cpp

  M->>M: 1 parse --config --port --api-key
  M->>M: 2 ModelCatalog::open server.json
  M->>S: 3 VartSession session
  Note right of S: object exists, no model loaded
  M->>A: 4 HttpAdapter(port)
  M->>A: 5 set_api_keys
  M->>A: 6 add_route and add_prefix_route, one lambda per URL
  Note right of A: stored here. Called from the step 16 callback
  M->>W: 7 ApiParser(session, queue size 1)
  Note right of W: worker stores VartSession reference
  M->>W: 8 ApiParser::start(status lambda)
  Note right of W: stored here. Called from VartWorker::publish
  Note over W: worker continues at step 20
  M->>A: 9 serve
  A->>H: 10 set_logger
  Note right of H: stored here. Called by httplib after the response
  A->>H: 11 new_task_queue
  Note right of H: stored here. Called by httplib inside listen, once
  A->>H: 12 set_exception_handler
  Note right of H: stored here. Called by httplib when a route throws
  A->>H: 13 set_error_handler
  Note right of H: stored here. Called by httplib when no route matches
  A->>H: 14 set_pre_routing_handler
  Note right of H: stored here. Called by httplib before every route
  A->>H: 15 Get /health and /v1/health
  Note right of H: stored here. Called by httplib after step 14
  A->>H: 16 Get or Post for each step 6 route
  Note right of H: stored here. Called by httplib, then calls step 6
  A->>H: 17 listen 0.0.0.0
  Note over M,H: main thread blocks in listen
  Note over H: 18 six pool threads wait for a connection
```

| No | File | Function | Calls | Callback or lambda, and who calls it |
| --- | --- | --- | --- | --- |
| 1 | main.cpp | `main` | option parser | none |
| 2 | main.cpp | `ModelCatalog::open` | reads `server.json` | none |
| 3 | main.cpp | `VartSession` constructor | | none. The session is empty. Step 21 is the first call on it |
| 4 | main.cpp | `HttpAdapter` constructor | | none |
| 5 | main.cpp | `HttpAdapter::set_api_keys` | | none |
| 6 | main.cpp | `HttpAdapter::add_route`, `HttpAdapter::add_prefix_route` | stores the route lambda | Route lambda for `models`, `model` (prefix `/v1/models/` and `/models/`), `chat`, `responses`, `messages`, `count_tokens`, `completions`, and `embeddings` to `unsupported`. Called from the step 16 callback, `handler(converted)` in `HttpAdapter::serve` |
| 7 | main.cpp | `ApiParser` constructor | `VartWorker` constructor | none. The worker keeps the `VartSession&` from step 3 |
| 8 | main.cpp | `ApiParser::start` | `VartWorker::start` | Status lambda. Called from `VartWorker::publish`. `publish` is called from `worker_main` on load, ready, running, and failed. The lambda then calls `set_loading`, `set_ready`, `set_busy`, or `set_load_failed` |
| 9 | main.cpp | `HttpAdapter::serve` | steps 10 to 18 | none |
| 10 | http_adapter.cpp | `httplib::Server::set_logger` | | Logger lambda. Called by httplib after a response is written, from the pool thread that handled that request. Writes `/tmp/vart_llm_http_trace.log` only when `--http-trace` is on |
| 11 | http_adapter.cpp | `new_task_queue` | | Lambda. Called once by httplib inside `listen`, before accept. Returns `ThreadPool(6)` |
| 12 | http_adapter.cpp | `set_exception_handler` | | Exception lambda. Called by httplib on the pool thread when a route callback throws. Returns HTTP 500 |
| 13 | http_adapter.cpp | `set_error_handler` | | Error lambda. Called by httplib on the pool thread when the URL matches no route. Returns HTTP 404 |
| 14 | http_adapter.cpp | `set_pre_routing_handler` | | API-key lambda. Called by httplib on the pool thread before the route, including `/health`. `/health` is allowed inside `api_key_valid` |
| 15 | http_adapter.cpp | `http.Get` | | Health lambda for `/health` and `/v1/health`. Called by httplib on the pool thread after step 14 returns. Reads the state written by the step 8 lambda. Does not call `vart_session` |
| 16 | http_adapter.cpp | `http.Get` or `http.Post` | the lambda stored at step 6 | One httplib callback per route. Called by httplib on the pool thread after step 14, when the method and path match. A prefix route matches any longer path and puts the rest in `path_tail`. That callback calls the step 6 lambda |
| 17 | http_adapter.cpp | `http.listen("0.0.0.0", port)` | | none. The main thread waits here |
| 18 | httplib | thread pool | accept queue | none. Six threads wait for the next connection, then run steps 14, 15, or 16 |
