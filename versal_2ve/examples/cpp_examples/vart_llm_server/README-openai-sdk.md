# OpenAI Python SDK with vart_llm_server

Finish the first curl in [README.md](README.md) before this page. That page starts the server. This page is a Python script on your PC that asks the same server a question.

The OpenAI Python SDK is the official Python library for the OpenAI HTTP API. The model runs in `vart_llm_server` on a VEK385 board. `base_url` is the board address the script sends requests to, for example `http://192.168.1.10:8083/v1`. Curl examples for the same routes are in [README.md](README.md).

## Setup

The addresses below are examples. Replace `192.168.1.10` with the board address.

![OpenAI SDK setup](images/OpenAISDK_bd.png)

| Role | Where it runs | Listen |
| --- | --- | --- |
| OpenAI Python SDK | Host PC | none |
| `vart_llm_server` | VEK385 | `0.0.0.0:8083` |

Start the server with `--port 8083`, the same port as [README.md](README.md). Every address on this page uses `8083`. If your server is on another port, change `PORT` in the script. The server listens on all interfaces (`0.0.0.0`).

The PC that runs the SDK must be able to reach the board. From that PC:

```bash
ping -c 3 192.168.1.10
```

A reply means the board is reachable from the client.

Python 3.9 or newer. Install the SDK on the PC that can reach the board. The board does not need this package.

```bash
python3 -m venv openai-env
./openai-env/bin/pip install --upgrade pip
./openai-env/bin/pip install openai
```

Start the server and wait for the ready `/health` body in [Running on the Board](README.md#running-on-the-board).

## One Python file

Copy the script below into one file named `chat.py` on the host PC, then run that file.

Change `BOARD` if the VEK385 address is not `192.168.1.10`. `api_key="none"` is for a server started with no `--api-key`. The SDK sends a Bearer token on every call, and the server ignores it when the key check is off. When the server was started with `--api-key`, put that same string in `api_key`.

`MODEL` is the tested Olmo catalog id. The script prints the catalog first. If that list shows a different id, put that id in `MODEL` and run the file again.

The server runs one request at a time. This script waits for each call to finish before it sends the next. A second call while one is running gets HTTP 503.

The follow-up repeats the first user text and the answer the server just returned, then asks a new question. A matching transcript is appended to the runner KV cache. Any other transcript clears that cache and prefills the whole transcript.

The completions call sends `prompt` as one user turn through the model chat template.

`tools`, a non-text `response_format`, and `n` other than 1 return HTTP 400. There is no embeddings route. The error codes are in [Errors](#errors).

```python
from openai import OpenAI

BOARD = "192.168.1.10"
PORT = 8083
MODEL = "AMD-OLMo-1B-SFT-DPO_E2E"

client = OpenAI(
    base_url="http://%s:%d/v1" % (BOARD, PORT),
    api_key="none",
    timeout=180,
)

print("models:")
for model in client.models.list().data:
    print(" ", model.id)

print("chat:")
first_user = "My name is Suresh. Reply with hello and my name."
reply = client.chat.completions.create(
    model=MODEL,
    messages=[{"role": "user", "content": first_user}],
    max_tokens=24,
    temperature=0.2,
    top_p=1,
)
answer = reply.choices[0].message.content
print(answer)
print(reply.usage)

print("follow-up:")
follow = client.chat.completions.create(
    model=MODEL,
    messages=[
        {"role": "user", "content": first_user},
        {"role": "assistant", "content": answer},
        {"role": "user", "content": "What is my name?"},
    ],
    max_tokens=24,
)
print(follow.choices[0].message.content)

print("stream:")
stream = client.chat.completions.create(
    model=MODEL,
    messages=[{"role": "user", "content": "Say hello"}],
    max_tokens=16,
    stream=True,
    stream_options={"include_usage": True},
)
for chunk in stream:
    if chunk.choices and chunk.choices[0].delta.content:
        print(chunk.choices[0].delta.content, end="", flush=True)
print()

print("completions:")
text = client.completions.create(
    model=MODEL,
    prompt="Say hello",
    max_tokens=8,
    temperature=0.8,
    top_p=0.95,
)
print(text.choices[0].text)
```

Run it with the environment from the install step:

```bash
./openai-env/bin/python3 chat.py
```

A run that reached the board prints the catalog, then the chat answer under `chat:`. The answer text depends on the model. The first lines look like this:

```text
models:
  AMD-OLMo-1B-SFT-DPO_E2E
  Llama3.2-1B_E2E
chat:
```

## Errors

A refused request returns the OpenAI error object, so the SDK raises its usual exception. A bad request raises `BadRequestError` (HTTP 400) and an unknown model raises `NotFoundError` (HTTP 404). Both carry `code` and `param`.

```python
from openai import OpenAI, BadRequestError, NotFoundError

client = OpenAI(base_url="http://192.168.1.10:8083/v1", api_key="none")

try:
    client.chat.completions.create(
        model="AMD-OLMo-1B-SFT-DPO_E2E",
        messages=[{"role": "user", "content": "Say hello"}],
        temperature=3,
    )
except BadRequestError as exc:
    print(exc.status_code, exc.code, exc.param)

try:
    client.chat.completions.create(
        model="no-such-model",
        messages=[{"role": "user", "content": "Say hello"}],
    )
except NotFoundError as exc:
    print(exc.status_code, exc.code, exc.param)
```

The output is:

```text
400 decimal_above_max_value temperature
404 model_not_found None
```

The full list of codes and messages is in [Request results](README.md#request-results).

## Smoke script

[tests/openai_sdk_smoke.py](tests/openai_sdk_smoke.py) runs the main checks of [tests/curl_smoke.sh](tests/curl_smoke.sh) through this SDK. The curl script has more error cases. Run it from a host that can reach the board, not on the board.

```bash
python3 tests/openai_sdk_smoke.py --host 192.168.1.10 --port 8083
python3 tests/openai_sdk_smoke.py --host 192.168.1.10 --port 8083 --api-key <key>
```

The checks are listed in [tests/README.md](tests/README.md).
