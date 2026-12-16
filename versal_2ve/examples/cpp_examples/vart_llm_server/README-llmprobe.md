# llmprobe with vart_llm_server

Finish the first curl in [README.md](README.md) before this page. That page starts the server and gets one answer. This page is optional. It checks how closely the server matches the OpenAI HTTP API.

[llmprobe](https://github.com/ddalcu/llmprobe) asks which routes exist, checks that those routes follow the HTTP API, and scores whether the loaded model clears a small floor. The model runs in `vart_llm_server` on a VEK385 board. llmprobe runs on the host PC. It sends an OpenAI API request and expects the response in the same format. The one-question curl in [README.md](README.md) is the first check. llmprobe is the longer one.

The server keeps one VART job at a time. Leave llmprobe concurrency at 1. A second request while one is running gets HTTP 503.

## Setup

The addresses below are examples. Replace `192.168.1.10` with the board address.

![llmprobe setup](images/llmprobe_bd.png)

| Role | Where it runs | Listen |
| --- | --- | --- |
| llmprobe | Host PC | none |
| `vart_llm_server` | VEK385 | `0.0.0.0:8083` |

Start the server with `--port 8083`, the same port as [README.md](README.md). Every address on this page uses `8083`. If your server is on another port, change `8083` in each command. The server listens on all interfaces (`0.0.0.0`).

The PC that runs llmprobe must be able to reach the board. From that PC:

```bash
ping -c 3 192.168.1.10
```

A reply means the board is reachable from the client.

Node.js 20 or newer is required. The recorded runs below used llmprobe 0.6.16.

```bash
node --version
npx llmprobe --help
```

`npx` downloads the package on first use. To keep a copy:

```bash
npm install llmprobe
npx llmprobe --help
```

Start `vart_llm_server` on the board and wait until `/health` reports `"ready":true`. Build and run steps are in [README.md](README.md).

## Run

Point llmprobe at the `/v1` base URL. `--quick` skips tests and reports them as not probed. A run with no depth flag is the full probe.

```bash
npx llmprobe http://192.168.1.10:8083/v1 \
  --model AMD-OLMo-1B-SFT-DPO_E2E \
  --quick

npx llmprobe http://192.168.1.10:8083/v1 \
  --model AMD-OLMo-1B-SFT-DPO_E2E

npx llmprobe http://192.168.1.10:8083/v1 \
  --model Llama3.2-1B_E2E
```

When the server was started with `--api-key`:

```bash
npx llmprobe http://192.168.1.10:8083/v1 \
  --model AMD-OLMo-1B-SFT-DPO_E2E \
  -k <key>
```

The first lines name the routes that exist. HTTP 400 on an empty POST body means the route is registered and rejected the empty JSON. HTTP 404 means the route is not registered. Image, audio, and Ollama `/api` routes are not registered.

A full run then scores three cards. They are not averaged.

| Card | What it measures |
| --- | --- |
| Surface coverage | Which Core, Extended, and Frontier routes and features exist. |
| Engine conformance | Of the implemented surfaces, how many MUST checks passed. |
| Model capability | Whether this model clears the floor. Below floor, capable, or strong. |

Tool calling, JSON mode, vision, and embeddings are absent. The embeddings check returns HTTP 400. Agentic tasks are skipped because the server refuses `tools`.

## Recorded scores

These numbers are from a finished probe. `below floor` is llmprobe's grade of the model's answers. A finished table means the server answered. A first reply is the curl in [Running on the Board](README.md#running-on-the-board).

llmprobe 0.6.16, depth full, concurrency 1, against `vart_llm_server` on port 8083. Olmo was recorded on 2026-11-02 at `http://10.10.71.1:8083/v1`. `Llama3.2-1B_E2E` is the other catalog model. It has not been scored with llmprobe yet. This run is from before the OpenAI and Anthropic error objects were added, so the engine conformance score can differ on a new run.

| | AMD-OLMo-1B-SFT-DPO_E2E |
| --- | --- |
| Core coverage | 7/9 (77.8%) |
| Extended coverage | 11/15 (73.3%) |
| Frontier coverage | 1/10 (10%) |
| Engine conformance | 82.5% |
| Model capability | 38.9%, below floor |
| Engine fidelity | 79.89% |
| Tokens (in / out) | 3,694 / 2,704 |
| Wall time | 2m 47s |

Core gaps: tool calling and JSON mode. Extended gaps: structured outputs, parallel tool calls, vision, and reasoning history round-trip. Chat, responses, messages, count-tokens, and legacy completions are implemented. Models, count-tokens, and completions scored 3/3 or 4/4 MUST checks. Capability stays below the floor. Tool selection, tool restraint, and tool argument fidelity were not measured, because the server refused those requests. Olmo's correctness on that battery was 24/36. Greedy prompts reproduced byte for byte (3/3).

`Phi-4-mini-reasoning_E2E` was removed from the catalog. On 2026-10-31 its capability was 11.1% and its correctness was 1/36. The reply started with a think tag, and the compiled window is 128 tokens.
