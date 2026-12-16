#!/usr/bin/env python3
"""OpenAI Python SDK smoke test for vart_llm_server.

Runs on a host that can reach the board. The board itself should use
curl_smoke.sh. Install the SDK with: pip install openai

Usage:
  openai_sdk_smoke.py --host IP --port N [--model ID] [--api-key KEY]
"""

import argparse
import json
import re
import sys
import urllib.error
import urllib.request


def parse_args():
    parser = argparse.ArgumentParser(description="OpenAI SDK smoke test for vart_llm_server")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8083)
    parser.add_argument("--model", default="AMD-OLMo-1B-SFT-DPO_E2E")
    parser.add_argument("--api-key", default="", help="empty when the server key check is disabled")
    parser.add_argument("--reasoning-model", default="",
                        help="catalog id with tokenizer-config.reasoning-model true; empty skips the reasoning checks")
    return parser.parse_args()


class Report(object):
    def __init__(self):
        self.passed = 0
        self.failed = 0

    def check(self, name, fn):
        try:
            fn()
        except Exception as exc:
            self.failed += 1
            print("FAIL  %s" % name)
            print("  %s" % exc)
            return
        self.passed += 1
        print("PASS  %s" % name)


def http_json(method, url, body=None, headers=None, timeout=180):
    data = None if body is None else body.encode("utf-8")
    req = urllib.request.Request(url, data=data, method=method)
    for key, value in (headers or {}).items():
        req.add_header(key, value)
    try:
        resp = urllib.request.urlopen(req, timeout=timeout)
        raw = resp.read().decode("utf-8", "replace")
        return resp.status, raw
    except urllib.error.HTTPError as exc:
        raw = exc.read().decode("utf-8", "replace")
        return exc.code, raw


def error_shape(status, raw, expect_status, expect_type, needle=""):
    # OpenAI error object. expect_status 0 means any 4xx/5xx.
    # expect_type "*" means any non-empty type string.
    if expect_status == 0:
        if status < 400:
            raise AssertionError("HTTP %s, expected an error status" % status)
    elif status != expect_status:
        raise AssertionError("HTTP %s, expected %s: %s" % (status, expect_status, raw[:300]))
    if "Traceback" in raw or "std::" in raw:
        raise AssertionError("body looks like a stack trace")
    obj = json.loads(raw)
    err = obj["error"]
    for key in ("message", "type", "param", "code"):
        if key not in err:
            raise AssertionError("error.%s missing" % key)
    if not err["message"]:
        raise AssertionError("error.message empty")
    if expect_type != "*" and err["type"] != expect_type:
        raise AssertionError("error.type %r" % err["type"])
    if expect_type == "*" and not err["type"]:
        raise AssertionError("error.type empty")
    if needle and needle not in err["message"]:
        raise AssertionError("message does not contain %r: %s" % (needle, err["message"]))


def sse_events(raw):
    events = []
    for line in raw.splitlines():
        if line.startswith("data: ") and line != "data: [DONE]":
            events.append(json.loads(line[len("data: "):]))
    return events


def assert_chat(reply, max_tokens):
    if reply.object != "chat.completion":
        raise AssertionError("object %r" % reply.object)
    message = reply.choices[0].message
    if message.role != "assistant" or not message.content:
        raise AssertionError("missing assistant content")
    if reply.choices[0].finish_reason not in ("stop", "length", "tool_calls", "content_filter"):
        raise AssertionError("finish_reason %r" % reply.choices[0].finish_reason)
    usage = reply.usage
    if not usage.prompt_tokens or not usage.completion_tokens or not usage.total_tokens:
        raise AssertionError("usage not populated")
    if usage.total_tokens != usage.prompt_tokens + usage.completion_tokens:
        raise AssertionError("usage total mismatch")
    if usage.completion_tokens > max_tokens:
        raise AssertionError("completion_tokens %s exceeds max_tokens %s" % (usage.completion_tokens, max_tokens))
    return usage.prompt_tokens


def main():
    args = parse_args()
    try:
        from openai import BadRequestError, NotFoundError, OpenAI
    except ImportError:
        print("pip install openai", file=sys.stderr)
        return 2

    base = "http://%s:%s" % (args.host, args.port)
    key = args.api_key if args.api_key else "none"
    client = OpenAI(base_url=base + "/v1", api_key=key, timeout=180)
    report = Report()
    single_tokens = {"n": 0}

    def health():
        status, raw = http_json("GET", base + "/health")
        if status != 200:
            raise AssertionError("HTTP %s" % status)
        obj = json.loads(raw)
        if obj.get("ready") is not True:
            raise AssertionError("not ready: %s" % obj)

    def models():
        listed = client.models.list()
        ids = [item.id for item in listed.data]
        other = "Llama3.2-1B_E2E"
        if args.model == other:
            other = "AMD-OLMo-1B-SFT-DPO_E2E"
        missing = [model for model in (args.model, other) if model not in ids]
        if missing:
            raise AssertionError("%s not in %s" % (missing, ids))

    def model_retrieve():
        model = client.models.retrieve(args.model)
        if model.id != args.model or model.object != "model":
            raise AssertionError("id %r object %r" % (model.id, model.object))
        if not isinstance(model.created, int) or not model.owned_by:
            raise AssertionError("created %r owned_by %r" % (model.created, model.owned_by))
        status, raw = http_json("GET", base + "/models/" + args.model, headers=auth_headers())
        if status != 200 or json.loads(raw).get("id") != args.model:
            raise AssertionError("/models/%s: HTTP %s %s" % (args.model, status, raw[:200]))

    def model_missing():
        # The SDK may send '/' as %2F. Both forms name the same id.
        for path in ("/v1/models/no-such/model", "/v1/models/no-such%2Fmodel"):
            status, raw = http_json("GET", base + path, headers=auth_headers())
            error_shape(status, raw, 404, "invalid_request_error", "does not exist")
            err = json.loads(raw)["error"]
            if err["param"] != "model" or err["code"] != "model_not_found":
                raise AssertionError("%s: param %r code %r" % (path, err["param"], err["code"]))
        try:
            client.models.retrieve("no-such-model")
        except NotFoundError as exc:
            if exc.code != "model_not_found":
                raise AssertionError("SDK error code %r" % exc.code)
        else:
            raise AssertionError("SDK retrieve of an unknown id did not raise NotFoundError")

    def wrong_method():
        # OpenAI returns 404, not 405, for a method the path does not take.
        status, raw = http_json("POST", base + "/v1/models/" + args.model, "", auth_headers())
        error_shape(status, raw, 404, "invalid_request_error", "Invalid URL (POST /v1/models/%s)" % args.model)

    def auth_disabled():
        status, raw = http_json("GET", base + "/v1/models", headers={"Authorization": "Bearer unused-key"})
        if status != 200:
            raise AssertionError("HTTP %s %s" % (status, raw[:200]))

    def auth_required():
        status, raw = http_json("GET", base + "/v1/models")
        error_shape(status, raw, 401, "invalid_request_error", "You didn't provide an API key")
        status, raw = http_json("GET", base + "/v1/models", headers={"Authorization": "Bearer wrong-key"})
        error_shape(status, raw, 401, "invalid_request_error", "Incorrect API key")
        if json.loads(raw)["error"]["code"] != "invalid_api_key":
            raise AssertionError("error.code %r" % json.loads(raw)["error"]["code"])
        status, raw = http_json("GET", base + "/health")
        obj = json.loads(raw)
        if status != 200 or obj.get("ready") is not True:
            raise AssertionError("health without a key failed")

    def chat_low():
        reply = client.chat.completions.create(
            model=args.model,
            messages=[{"role": "user", "content": "Say hello"}],
            max_tokens=8,
            temperature=0.2,
            top_p=1,
            stream=False,
        )
        single_tokens["n"] = assert_chat(reply, 8)

    def chat_mid():
        reply = client.chat.completions.create(
            model=args.model,
            messages=[{"role": "user", "content": "Say hello"}],
            max_tokens=4,
            temperature=0.7,
            top_p=0.9,
            stop="\n",
            stream=False,
        )
        assert_chat(reply, 4)

    def chat_high():
        reply = client.chat.completions.create(
            model=args.model,
            messages=[{"role": "user", "content": "Say hello"}],
            max_tokens=6,
            temperature=1,
            top_p=0.5,
            stop=["\n", "END"],
            stream=False,
        )
        assert_chat(reply, 6)

    def stream():
        chunks = client.chat.completions.create(
            model=args.model,
            messages=[{"role": "user", "content": "Say hello"}],
            max_tokens=8,
            temperature=0.3,
            top_p=0.8,
            stream=True,
            stream_options={"include_usage": True},
        )
        parts = []
        usage_ok = False
        for chunk in chunks:
            if getattr(chunk, "object", None) not in (None, "chat.completion.chunk"):
                raise AssertionError("object %r" % chunk.object)
            if chunk.choices and chunk.choices[0].delta and chunk.choices[0].delta.content:
                parts.append(chunk.choices[0].delta.content)
            usage = getattr(chunk, "usage", None)
            if usage and usage.prompt_tokens and usage.completion_tokens:
                usage_ok = True
                if usage.completion_tokens > 8:
                    raise AssertionError("stream completion_tokens exceeds max_tokens")
        if not parts:
            raise AssertionError("no delta content")
        if not usage_ok:
            raise AssertionError("stream usage was not populated")
        body = json.dumps({
            "model": args.model,
            "messages": [{"role": "user", "content": "Say hello"}],
            "max_tokens": 8,
            "temperature": 0.3,
            "top_p": 0.8,
            "stream": True,
            "stream_options": {"include_usage": True},
        })
        headers = {"Content-Type": "application/json"}
        if args.api_key:
            headers["Authorization"] = "Bearer " + args.api_key
        status, raw = http_json("POST", base + "/v1/chat/completions", body, headers)
        if status != 200 or "data: [DONE]" not in raw:
            raise AssertionError("wire stream did not end with data: [DONE]")

    def completion():
        reply = client.completions.create(
            model=args.model,
            prompt="Say hello",
            max_tokens=8,
            temperature=0.8,
            top_p=0.95,
        )
        if not reply.choices[0].text:
            raise AssertionError("empty text")
        usage = reply.usage
        if not usage.prompt_tokens or not usage.completion_tokens or not usage.total_tokens:
            raise AssertionError("usage not populated")
        if usage.completion_tokens > 8:
            raise AssertionError("completion_tokens exceeds max_tokens")

    def completion_stream():
        chunks = client.completions.create(
            model=args.model,
            prompt="Say hello",
            max_tokens=8,
            temperature=0.8,
            top_p=0.95,
            stream=True,
            stream_options={"include_usage": True},
        )
        parts = []
        finish = None
        usage_ok = False
        for chunk in chunks:
            if getattr(chunk, "object", None) not in (None, "text_completion"):
                raise AssertionError("object %r" % chunk.object)
            if chunk.choices:
                if chunk.choices[0].text:
                    parts.append(chunk.choices[0].text)
                if chunk.choices[0].finish_reason:
                    finish = chunk.choices[0].finish_reason
            usage = getattr(chunk, "usage", None)
            if usage and usage.prompt_tokens and usage.completion_tokens:
                usage_ok = True
                if usage.completion_tokens > 8:
                    raise AssertionError("stream completion_tokens exceeds max_tokens")
        if not parts:
            raise AssertionError("no text chunks")
        if not finish:
            raise AssertionError("no chunk with finish_reason")
        if not usage_ok:
            raise AssertionError("stream usage was not populated")
        body = json.dumps({
            "model": args.model,
            "prompt": "Say hello",
            "max_tokens": 8,
            "temperature": 0.8,
            "top_p": 0.95,
            "stream": True,
            "stream_options": {"include_usage": True},
        })
        headers = {"Content-Type": "application/json"}
        if args.api_key:
            headers["Authorization"] = "Bearer " + args.api_key
        status, raw = http_json("POST", base + "/v1/completions", body, headers)
        if status != 200 or "data: [DONE]" not in raw:
            raise AssertionError("wire stream did not end with data: [DONE]")

    def completion_stream_logprobs():
        chunks = client.completions.create(
            model=args.model,
            prompt="Say hello",
            max_tokens=8,
            temperature=0.8,
            top_p=0.95,
            logprobs=1,
            stream=True,
        )
        seen = 0
        last_offset = -1
        for chunk in chunks:
            for choice in chunk.choices or []:
                if not choice.text:
                    continue
                lp = choice.logprobs
                if lp is None:
                    raise AssertionError("chunk with text has no logprobs")
                for name in ("tokens", "token_logprobs", "top_logprobs", "text_offset"):
                    values = getattr(lp, name)
                    if values is None or len(values) != 1:
                        raise AssertionError("logprobs.%s does not have one entry" % name)
                offset = lp.text_offset[0]
                if offset <= last_offset:
                    raise AssertionError("text_offset %s does not increase after %s" % (offset, last_offset))
                last_offset = offset
                seen += 1
        if not seen:
            raise AssertionError("no chunk with logprobs")

    def chat_pair(model, max_tokens, extra=None):
        # The same greedy chat without and with stream. Each request has one user turn,
        # so neither extends the cached conversation and both prefill the same prompt.
        body = {
            "model": model,
            "messages": [{"role": "user", "content": "What is 12 times 7?"}],
            "max_tokens": max_tokens,
            "temperature": 0,
        }
        body.update(extra or {})
        status, raw = http_json("POST", base + "/v1/chat/completions", json.dumps(body), auth_headers(), timeout=300)
        if status != 200:
            raise AssertionError("HTTP %s: %s" % (status, raw[:300]))
        plain = json.loads(raw)
        body.update({"stream": True, "stream_options": {"include_usage": True}})
        status, raw = http_json("POST", base + "/v1/chat/completions", json.dumps(body), auth_headers(), timeout=300)
        if status != 200:
            raise AssertionError("stream HTTP %s: %s" % (status, raw[:300]))
        return plain, sse_events(raw)

    def chat_stream_logprobs():
        plain, events = chat_pair(args.model, 8, {"logprobs": True})
        expected = [entry["token"] for entry in plain["choices"][0]["logprobs"]["content"]]
        streamed = []
        for event in events:
            for choice in event.get("choices") or []:
                logprobs = choice.get("logprobs")
                if logprobs:
                    streamed.extend(entry["token"] for entry in logprobs["content"])
        if streamed != expected:
            raise AssertionError("stream logprobs tokens %r, non-stream %r" % (streamed, expected))

    def reasoning_chat():
        plain, events = chat_pair(args.reasoning_model, 256)
        message = plain["choices"][0]["message"]
        reasoning = []
        content = []
        usage = None
        for event in events:
            for choice in event.get("choices") or []:
                delta = choice.get("delta") or {}
                reasoning.append(delta.get("reasoning_content") or "")
                content.append(delta.get("content") or "")
            if event.get("usage"):
                usage = event["usage"]
        if not message.get("reasoning_content"):
            raise AssertionError("no reasoning_content: %r" % message)
        if "".join(reasoning) != message["reasoning_content"] or "".join(content) != message["content"]:
            raise AssertionError("stream text differs from the non-stream message")
        tokens = plain["usage"]["completion_tokens_details"]["reasoning_tokens"]
        if not usage or usage["completion_tokens_details"]["reasoning_tokens"] != tokens:
            raise AssertionError("stream reasoning_tokens %r, non-stream %s" % (usage, tokens))
        if not 0 < tokens <= plain["usage"]["completion_tokens"]:
            raise AssertionError("reasoning_tokens %s, completion_tokens %s"
                                 % (tokens, plain["usage"]["completion_tokens"]))

    def reasoning_responses():
        body = {
            "model": args.reasoning_model,
            "input": "What is 12 times 7?",
            "max_output_tokens": 256,
            "temperature": 0,
            "store": False,
        }
        status, raw = http_json("POST", base + "/v1/responses", json.dumps(body), auth_headers(), timeout=300)
        if status != 200:
            raise AssertionError("HTTP %s: %s" % (status, raw[:300]))
        plain = json.loads(raw)
        body["stream"] = True
        status, raw = http_json("POST", base + "/v1/responses", json.dumps(body), auth_headers(), timeout=300)
        if status != 200:
            raise AssertionError("stream HTTP %s: %s" % (status, raw[:300]))
        final = [event["response"] for event in sse_events(raw)
                 if event.get("type") in ("response.completed", "response.incomplete")]
        if not final:
            raise AssertionError("no response.completed or response.incomplete event")
        if plain["output"][0]["type"] != "reasoning" or final[0]["output"][0]["type"] != "reasoning":
            raise AssertionError("output[0] is not a reasoning item")
        tokens = plain["usage"]["output_tokens_details"]["reasoning_tokens"]
        streamed = final[0]["usage"]["output_tokens_details"]["reasoning_tokens"]
        if tokens <= 0 or streamed != tokens:
            raise AssertionError("stream reasoning_tokens %s, non-stream %s" % (streamed, tokens))
        if final[0]["output_text"] != plain["output_text"]:
            raise AssertionError("stream output_text differs")

    def multi():
        reply = client.chat.completions.create(
            model=args.model,
            messages=[
                {"role": "system", "content": "You are a concise assistant."},
                {"role": "user", "content": "The secret word is banana."},
                {"role": "assistant", "content": "The secret word is banana."},
                {"role": "user", "content": "What is the secret word?"},
            ],
            max_tokens=8,
            temperature=0.5,
            top_p=1,
            stream=False,
        )
        tokens = assert_chat(reply, 8)
        if tokens <= 0:
            raise AssertionError("prompt_tokens %s" % tokens)

    def history_replayed():
        # History the server did not generate is a cache miss. It must still be prefilled.
        question = {"role": "user", "content": "What is my name?"}
        history = [
            {"role": "system", "content": "You are a concise assistant."},
            {"role": "user", "content": "My name is Sam."},
            {"role": "assistant", "content": "Nice to meet you, Sam."},
            question,
        ]
        full = client.chat.completions.create(model=args.model, messages=history, max_tokens=8, temperature=0)
        alone = client.chat.completions.create(model=args.model, messages=[question], max_tokens=8, temperature=0)
        if full.usage.prompt_tokens <= alone.usage.prompt_tokens:
            raise AssertionError("prompt_tokens with history %s, without %s"
                                 % (full.usage.prompt_tokens, alone.usage.prompt_tokens))
        if full.usage.prompt_tokens_details.cached_tokens != 0:
            raise AssertionError("cached_tokens %s on a miss" % full.usage.prompt_tokens_details.cached_tokens)

    def auth_headers():
        headers = {"Content-Type": "application/json"}
        if args.api_key:
            headers["Authorization"] = "Bearer " + args.api_key
        return headers

    def malformed():
        status, raw = http_json("POST", base + "/v1/chat/completions", "{", auth_headers())
        error_shape(status, raw, 400, "invalid_request_error", "We could not parse the JSON body")

    def unknown_parameter():
        # The SDK drops unknown fields. Send the extra key on the wire.
        body = json.dumps({
            "model": args.model,
            "messages": [{"role": "user", "content": "Say hello"}],
            "max_tokens": 4,
            "not_an_openai_parameter": True,
        })
        status, raw = http_json("POST", base + "/v1/chat/completions", body, auth_headers())
        if status != 200:
            raise AssertionError("HTTP %s, expected the extra field to be ignored: %s" % (status, raw[:300]))
        obj = json.loads(raw)
        if obj.get("object") != "chat.completion":
            raise AssertionError("object %r" % obj.get("object"))
        message = obj["choices"][0]["message"]
        if message.get("role") != "assistant" or not message.get("content"):
            raise AssertionError("missing assistant content")
        usage = obj["usage"]
        if usage["completion_tokens"] > 4:
            raise AssertionError("completion_tokens exceeds max_tokens")
        if usage["total_tokens"] != usage["prompt_tokens"] + usage["completion_tokens"]:
            raise AssertionError("usage total mismatch")

    def oversize():
        body = json.dumps({
            "model": args.model,
            "messages": [{"role": "user", "content": "hello " * 20000}],
            "max_tokens": 1,
            "temperature": 0.7,
            "top_p": 0.9,
        })
        status, raw = http_json("POST", base + "/v1/chat/completions", body, auth_headers())
        error_shape(status, raw, 400, "invalid_request_error", "This model's maximum context length is")
        err = json.loads(raw)["error"]
        if err.get("code") != "context_length_exceeded" or err.get("param") != "messages":
            raise AssertionError("error %s" % err)
        match = re.search(r"length is (\d+) tokens\. However, your messages resulted in (\d+) tokens", err["message"])
        if not match or int(match.group(2)) <= int(match.group(1)):
            raise AssertionError("message %r" % err["message"])

    def sdk_errors():
        try:
            client.chat.completions.create(
                model=args.model, messages=[{"role": "user", "content": "hello " * 20000}], max_tokens=1)
            raise AssertionError("oversize prompt was accepted")
        except BadRequestError as exc:
            if exc.code != "context_length_exceeded" or exc.param != "messages":
                raise AssertionError("code %r param %r" % (exc.code, exc.param))
        try:
            client.chat.completions.create(
                model="no-such-model", messages=[{"role": "user", "content": "hi"}], max_tokens=1)
            raise AssertionError("unknown model was accepted")
        except NotFoundError as exc:
            if exc.code != "model_not_found":
                raise AssertionError("code %r" % exc.code)

    def other_model():
        other = "Llama3.2-1B_E2E"
        if args.model == other:
            other = "AMD-OLMo-1B-SFT-DPO_E2E"
        body = json.dumps({
            "model": other,
            "messages": [{"role": "user", "content": "Say hello"}],
            "max_tokens": 8,
            "temperature": 0.2,
            "top_p": 1,
            "stream": False,
        })
        status, raw = http_json("POST", base + "/v1/chat/completions", body, auth_headers(), timeout=300)
        if status != 200:
            raise AssertionError("HTTP %s: %s" % (status, raw[:300]))
        obj = json.loads(raw)
        if obj.get("object") != "chat.completion" or obj.get("model") != other:
            raise AssertionError("object %r model %r" % (obj.get("object"), obj.get("model")))
        if not obj["choices"][0]["message"].get("content"):
            raise AssertionError("empty content")
        usage = obj["usage"]
        if usage["completion_tokens"] > 8 or usage["completion_tokens"] < 1:
            raise AssertionError("completion_tokens %s" % usage["completion_tokens"])

    print("vart_llm_server OpenAI SDK smoke  %s  model=%s" % (base, args.model))
    report.check("GET /health ready", health)
    report.check("GET /v1/models", models)
    report.check("GET /v1/models/{model}", model_retrieve)
    report.check("GET /v1/models/{model} unknown id is 404", model_missing)
    report.check("POST /v1/models/{model} is 404 Invalid URL", wrong_method)
    if args.api_key:
        report.check("auth missing key is 401", auth_required)
    else:
        report.check("auth disabled ignores Bearer", auth_disabled)
    report.check("chat temperature=0.2 top_p=1 max_tokens=8", chat_low)
    report.check("chat temperature=0.7 top_p=0.9 max_tokens=4 stop=string", chat_mid)
    report.check("chat temperature=1 top_p=0.5 max_tokens=6 stop=array", chat_high)
    report.check("chat stream=true temperature=0.3 top_p=0.8 include_usage", stream)
    report.check("completions temperature=0.8 top_p=0.95 max_tokens=8", completion)
    report.check("completions stream=true temperature=0.8 top_p=0.95 include_usage", completion_stream)
    report.check("completions stream=true logprobs=1", completion_stream_logprobs)
    report.check("chat stream=true logprobs=true matches non-stream", chat_stream_logprobs)
    if args.reasoning_model:
        report.check("reasoning chat stream matches non-stream", reasoning_chat)
        report.check("reasoning responses stream matches non-stream", reasoning_responses)
    report.check("multi-turn temperature=0.5 top_p=1", multi)
    report.check("history not generated here is prefilled", history_replayed)
    report.check("malformed JSON", malformed)
    report.check("unknown parameter ignored", unknown_parameter)
    report.check("oversize context", oversize)
    report.check("SDK error codes", sdk_errors)
    report.check("chat other catalog model", other_model)
    print("%s passed, %s failed" % (report.passed, report.failed))
    return 0 if report.failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
