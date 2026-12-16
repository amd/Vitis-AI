#!/bin/bash
# Curl smoke test for vart_llm_server. Needs curl and python3 only, so it
# runs on the VE2 board (use --host 127.0.0.1) and on a host that can reach it.
#
# Usage:
#   curl_smoke.sh [--host IP] [--port N] [--model ID] [--api-key KEY]
#   curl_smoke.sh IP PORT
#
# --api-key is the key the server was started with. Omit it when the server
# was started with no key (the check is disabled).

HOST=127.0.0.1
PORT=8083
MODEL=AMD-OLMo-1B-SFT-DPO_E2E
OTHER=Llama3.2-1B_E2E
API_KEY=

while [ $# -gt 0 ]; do
  case "$1" in
    --host) HOST=$2; shift 2 ;;
    --port) PORT=$2; shift 2 ;;
    --model) MODEL=$2; shift 2 ;;
    --api-key) API_KEY=$2; shift 2 ;;
    --help|-h)
      echo "Usage: $0 [--host IP] [--port N] [--model ID] [--api-key KEY]"
      exit 0
      ;;
    *)
      if [ -z "${POSITIONAL:-}" ]; then HOST=$1; POSITIONAL=1; shift
      else PORT=$1; shift
      fi
      ;;
  esac
done

if [ "$MODEL" = "$OTHER" ]; then
  OTHER=AMD-OLMo-1B-SFT-DPO_E2E
fi

BASE="http://${HOST}:${PORT}"
PASS=0
FAIL=0
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
SINGLE_PROMPT_TOKENS=0

if ! command -v curl >/dev/null 2>&1; then
  echo "curl is required" >&2
  exit 2
fi
if ! command -v python3 >/dev/null 2>&1; then
  echo "python3 is required (stdlib only, no extra packages)" >&2
  exit 2
fi

cat > "$TMP/check.py" << 'PY'
import json, re, sys

name, path = sys.argv[1], sys.argv[2]
code = int(sys.argv[3])
raw = open(path, "r", encoding="utf-8", errors="replace").read()
errors = []

def fail(msg):
    errors.append(msg)

def load_json():
    try:
        return json.loads(raw)
    except Exception as exc:
        fail("body is not JSON: %s" % exc)
        return None

def error_shape(obj, expect_type, expect_status):
    # OpenAI error object. expect_status 0 means any 4xx/5xx.
    # expect_type "*" means any non-empty type string.
    if expect_status == 0:
        if code < 400:
            fail("HTTP %s, expected an error status" % code)
    elif code != expect_status:
        fail("HTTP %s, expected %s" % (code, expect_status))
    if not isinstance(obj, dict) or "error" not in obj:
        fail("missing error object")
        return
    err = obj["error"]
    for key in ("message", "type", "param", "code"):
        if key not in err:
            fail("error.%s missing" % key)
    if not err.get("message"):
        fail("error.message empty")
    if expect_type != "*" and err.get("type") != expect_type:
        fail("error.type %r, expected %r" % (err.get("type"), expect_type))
    if expect_type == "*" and not err.get("type"):
        fail("error.type empty")
    blob = raw.lower()
    if "traceback" in blob or "std::" in raw:
        fail("body looks like a stack trace")

RESPONSE_KEYS = ("id", "object", "created_at", "status", "model", "output", "output_text", "error",
                 "incomplete_details", "instructions", "tools", "tool_choice", "parallel_tool_calls",
                 "metadata", "temperature", "top_p", "store", "text", "truncation")

def check_response(obj):
    # Response object of /v1/responses. The fields follow the OpenAI Response schema.
    for key in RESPONSE_KEYS:
        if key not in obj:
            fail("response.%s missing" % key)
    if obj.get("object") != "response":
        fail("object %r" % obj.get("object"))
    if not str(obj.get("id", "")).startswith("resp_"):
        fail("id %r" % obj.get("id"))
    if obj.get("status") not in ("completed", "incomplete"):
        fail("status %r" % obj.get("status"))
    if obj.get("tools") != [] or obj.get("tool_choice") != "none":
        fail("tools and tool_choice are not the no-tool defaults")
    if obj.get("store") is not True:
        fail("store %r" % obj.get("store"))
    usage = obj.get("usage") or {}
    for key in ("input_tokens", "output_tokens", "total_tokens"):
        if not isinstance(usage.get(key), int) or usage.get(key) <= 0:
            fail("usage.%s is not > 0" % key)
    if "cached_tokens" not in (usage.get("input_tokens_details") or {}):
        fail("usage.input_tokens_details.cached_tokens missing")
    if "reasoning_tokens" not in (usage.get("output_tokens_details") or {}):
        fail("usage.output_tokens_details.reasoning_tokens missing")
    try:
        content = obj["output"][0]["content"][0]
    except Exception as exc:
        fail("output shape: %s" % exc)
        return
    if content.get("type") != "output_text" or obj.get("output_text") != content.get("text"):
        fail("output_text does not match output[0].content[0]")

if name == "health":
    obj = load_json()
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        if obj.get("ready") is not True:
            fail("ready is not true: %s" % obj.get("status"))
        if not obj.get("model"):
            fail("model missing")
elif name == "models":
    obj = load_json()
    expect = sys.argv[4:]
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        ids = [item.get("id") for item in obj.get("data") or []]
        missing = [model for model in expect if model not in ids]
        if missing:
            fail("model %s not in %s" % (missing, ids))
elif name == "response":
    # argv 4 "echo": the request set instructions "Be brief." and metadata {"run": "smoke"}.
    obj = load_json()
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        check_response(obj)
        if len(sys.argv) > 4 and sys.argv[4] == "echo":
            if obj.get("instructions") != "Be brief." or obj.get("metadata") != {"run": "smoke"}:
                fail("instructions or metadata not echoed")
elif name == "response_sse":
    if code != 200:
        fail("HTTP %s" % code)
    blocks = [block for block in raw.split("\n\n") if block.strip()]
    events = []
    for block in blocks:
        event, data = None, None
        for line in block.split("\n"):
            if line.startswith("event: "):
                event = line[len("event: "):]
            elif line.startswith("data: "):
                data = line[len("data: "):]
        if data == "[DONE]":
            events.append(("[DONE]", None))
        elif data is None:
            fail("SSE block without data")
        else:
            try:
                events.append((event, json.loads(data)))
            except Exception as exc:
                fail("event data is not JSON: %s" % exc)
    if any(event == "[DONE]" for event, _ in events):
        fail("Responses stream sends [DONE]; the Responses API does not")
    core = events
    names = [event for event, _ in core]
    head = ["response.created", "response.in_progress", "response.output_item.added", "response.content_part.added"]
    done = ["response.output_text.done", "response.content_part.done", "response.output_item.done"]
    if names[:4] != head:
        fail("start events %s" % names[:4])
    if names[-4:-1] != done or names[-1] not in ("response.completed", "response.incomplete"):
        fail("end events %s" % names[-4:])
    if any(event != "response.output_text.delta" for event in names[4:-4]):
        fail("events between the start and the text end are not deltas")
    seqs = [payload.get("sequence_number") for _, payload in core]
    if seqs != list(range(len(core))):
        fail("sequence_number %s is not 0..%d" % (seqs, len(core) - 1))
    if core and names[-1] in ("response.completed", "response.incomplete"):
        check_response(core[-1][1].get("response") or {})
elif name == "object_id":
    # argv 4 expected id, argv 5 expected object.
    obj = load_json()
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        if obj.get("id") != sys.argv[4]:
            fail("id %r, expected %r" % (obj.get("id"), sys.argv[4]))
        if obj.get("object") != sys.argv[5]:
            fail("object %r, expected %r" % (obj.get("object"), sys.argv[5]))
        if sys.argv[5] == "response":
            check_response(obj)
elif name == "items":
    obj = load_json()
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        if obj.get("object") != "list":
            fail("object %r" % obj.get("object"))
        data = obj.get("data") or []
        if not data:
            fail("no input items")
        elif data[0].get("type") != "message" or data[0].get("role") != "user":
            fail("first item is not a user message: %s" % data[0])
        elif data[0].get("content", [{}])[0].get("text") != "Say hello":
            fail("first item text is not the input")
elif name == "list":
    # argv 4 an id that must be listed.
    obj = load_json()
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        if obj.get("object") != "list":
            fail("object %r" % obj.get("object"))
        if sys.argv[4] not in [item.get("id") for item in obj.get("data") or []]:
            fail("id %s is not listed" % sys.argv[4])
elif name == "deleted":
    # argv 4 expected id, argv 5 expected object.
    obj = load_json()
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        if obj != {"id": sys.argv[4], "object": sys.argv[5], "deleted": True}:
            fail("delete result %s" % raw[:200])
elif name == "chat":
    # OpenAI chat.completion. max_tokens, when passed, caps completion_tokens.
    obj = load_json()
    limit = int(sys.argv[4]) if len(sys.argv) > 4 and sys.argv[4] not in ("", "0") else 0
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        if obj.get("object") != "chat.completion":
            fail("object %r" % obj.get("object"))
        try:
            message = obj["choices"][0]["message"]
            content = message["content"]
            finish = obj["choices"][0]["finish_reason"]
            usage = obj["usage"]
        except Exception as exc:
            fail("chat shape: %s" % exc)
        else:
            if message.get("role") != "assistant":
                fail("role %r" % message.get("role"))
            if not isinstance(content, str) or not content:
                fail("empty content")
            if finish not in ("stop", "length", "tool_calls", "content_filter"):
                fail("finish_reason %r" % finish)
            for key in ("prompt_tokens", "completion_tokens", "total_tokens"):
                if not isinstance(usage.get(key), int) or usage.get(key) <= 0:
                    fail("usage.%s is not > 0" % key)
            if usage.get("total_tokens") != usage.get("prompt_tokens", 0) + usage.get("completion_tokens", 0):
                fail("usage total mismatch")
            if limit and usage.get("completion_tokens", 0) > limit:
                fail("completion_tokens %s exceeds max_tokens %s" % (usage.get("completion_tokens"), limit))
            print(usage.get("prompt_tokens", 0))
elif name == "sse":
    if code != 200:
        fail("HTTP %s" % code)
    if "data: [DONE]" not in raw:
        fail("missing data: [DONE]")
    deltas = 0
    usage_ok = False
    for line in raw.splitlines():
        if not line.startswith("data: "):
            continue
        payload = line[6:].strip()
        if payload == "[DONE]":
            continue
        try:
            obj = json.loads(payload)
        except Exception as exc:
            fail("bad SSE JSON: %s" % exc)
            continue
        if obj.get("object") != "chat.completion.chunk":
            fail("object %r" % obj.get("object"))
        choices = obj.get("choices") or []
        if choices:
            delta = choices[0].get("delta") or {}
            if delta.get("content"):
                deltas += 1
        usage = obj.get("usage") or {}
        if usage.get("prompt_tokens") and usage.get("completion_tokens"):
            usage_ok = True
    if deltas < 1:
        fail("no delta content")
    if not usage_ok:
        fail("stream usage was not populated")
elif name == "completion_sse":
    # Legacy text_completion chunks. Text is in choices[0].text, the last chunk has finish_reason.
    if code != 200:
        fail("HTTP %s" % code)
    if "data: [DONE]" not in raw:
        fail("missing data: [DONE]")
    limit = int(sys.argv[4]) if len(sys.argv) > 4 and sys.argv[4] not in ("", "0") else 0
    texts = 0
    finish_ok = False
    usage_ok = False
    for line in raw.splitlines():
        if not line.startswith("data: "):
            continue
        payload = line[6:].strip()
        if payload == "[DONE]":
            continue
        try:
            obj = json.loads(payload)
        except Exception as exc:
            fail("bad SSE JSON: %s" % exc)
            continue
        if obj.get("object") != "text_completion":
            fail("object %r" % obj.get("object"))
        choices = obj.get("choices") or []
        if choices:
            if choices[0].get("text"):
                texts += 1
            finish = choices[0].get("finish_reason")
            if finish:
                finish_ok = True
                if finish not in ("stop", "length"):
                    fail("finish_reason %r" % finish)
        usage = obj.get("usage") or {}
        if usage.get("prompt_tokens") and usage.get("completion_tokens"):
            usage_ok = True
            if limit and usage.get("completion_tokens", 0) > limit:
                fail("completion_tokens %s exceeds max_tokens %s" % (usage.get("completion_tokens"), limit))
    if texts < 1:
        fail("no text chunks")
    if not finish_ok:
        fail("no chunk with finish_reason")
    if not usage_ok:
        fail("stream usage was not populated")
elif name == "completion_sse_logprobs":
    # Each chunk with text is one token, so every logprobs array has one entry and text_offset rises.
    if code != 200:
        fail("HTTP %s" % code)
    if "data: [DONE]" not in raw:
        fail("missing data: [DONE]")
    seen = 0
    last_offset = -1
    for line in raw.splitlines():
        if not line.startswith("data: "):
            continue
        payload = line[6:].strip()
        if payload == "[DONE]":
            continue
        try:
            obj = json.loads(payload)
        except Exception as exc:
            fail("bad SSE JSON: %s" % exc)
            continue
        for choice in obj.get("choices") or []:
            if not choice.get("text"):
                continue
            lp = choice.get("logprobs")
            if not isinstance(lp, dict):
                fail("chunk with text has no logprobs")
                continue
            for key in ("tokens", "token_logprobs", "top_logprobs", "text_offset"):
                if not isinstance(lp.get(key), list) or len(lp.get(key)) != 1:
                    fail("logprobs.%s does not have one entry" % key)
            offsets = lp.get("text_offset")
            if isinstance(offsets, list) and len(offsets) == 1:
                if not isinstance(offsets[0], int) or offsets[0] <= last_offset:
                    fail("text_offset %r does not increase after %s" % (offsets[0], last_offset))
                else:
                    last_offset = offsets[0]
            seen += 1
    if seen < 1:
        fail("no chunk with logprobs")
elif name == "completion":
    obj = load_json()
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        if obj.get("object") != "text_completion":
            fail("object %r" % obj.get("object"))
        try:
            text = obj["choices"][0]["text"]
            usage = obj["usage"]
        except Exception as exc:
            fail("completion shape: %s" % exc)
        else:
            if not isinstance(text, str) or not text:
                fail("empty text")
            limit = int(sys.argv[4]) if len(sys.argv) > 4 and sys.argv[4] not in ("", "0") else 0
            for key in ("prompt_tokens", "completion_tokens", "total_tokens"):
                if not isinstance(usage.get(key), int) or usage.get(key) <= 0:
                    fail("usage.%s is not > 0" % key)
            if usage.get("total_tokens") != usage.get("prompt_tokens", 0) + usage.get("completion_tokens", 0):
                fail("usage total mismatch")
            if limit and usage.get("completion_tokens", 0) > limit:
                fail("completion_tokens exceeds max_tokens")
elif name == "multi":
    obj = load_json()
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        try:
            content = obj["choices"][0]["message"]["content"]
            tokens = obj["usage"]["prompt_tokens"]
        except Exception as exc:
            fail("multi shape: %s" % exc)
        else:
            if not content:
                fail("empty content")
            if not isinstance(tokens, int) or tokens <= 0:
                fail("prompt_tokens %r" % tokens)
elif name == "context":
    obj = load_json()
    if obj is not None:
        if code != 400:
            fail("HTTP %s, expected 400" % code)
        param = sys.argv[4] if len(sys.argv) > 4 else "messages"
        error_shape(obj, "invalid_request_error", 400)
        err = (obj or {}).get("error") or {}
        if err.get("code") != "context_length_exceeded":
            fail("error.code %r, expected 'context_length_exceeded'" % err.get("code"))
        if err.get("param") != param:
            fail("error.param %r, expected %r" % (err.get("param"), param))
        match = re.match(r"This model's maximum context length is (\d+) tokens\. However, your %s resulted in (\d+) tokens\." % param,
                         err.get("message") or "")
        if not match:
            fail("message %r" % err.get("message"))
        elif int(match.group(2)) <= int(match.group(1)):
            fail("prompt %s is not past the window %s" % (match.group(2), match.group(1)))
elif name == "model":
    # OpenAI model object from GET /v1/models/{model}.
    obj = load_json()
    if obj is not None:
        if code != 200:
            fail("HTTP %s" % code)
        if obj.get("object") != "model":
            fail("object %r" % obj.get("object"))
        if obj.get("id") != sys.argv[4]:
            fail("id %r, expected %r" % (obj.get("id"), sys.argv[4]))
        if not isinstance(obj.get("created"), int):
            fail("created %r" % obj.get("created"))
        if not obj.get("owned_by"):
            fail("owned_by missing")
elif name == "model_missing":
    obj = load_json()
    if obj is not None:
        error_shape(obj, "invalid_request_error", 404)
        err = obj.get("error") or {}
        if err.get("param") != "model":
            fail("error.param %r, expected 'model'" % err.get("param"))
        if err.get("code") != "model_not_found":
            fail("error.code %r, expected 'model_not_found'" % err.get("code"))
elif name == "error":
    obj = load_json()
    expect_type = sys.argv[4]
    expect_status = int(sys.argv[5])
    if obj is not None:
        error_shape(obj, expect_type, expect_status)
        err = obj.get("error") or {}
        needle = sys.argv[6] if len(sys.argv) > 6 else ""
        if needle and needle not in err.get("message", ""):
            fail("message does not contain %r" % needle)
        # "-" skips the check, "null" expects JSON null.
        for index, key in ((7, "code"), (8, "param")):
            if len(sys.argv) <= index or sys.argv[index] == "-":
                continue
            expect = None if sys.argv[index] == "null" else sys.argv[index]
            if err.get(key) != expect:
                fail("error.%s %r, expected %r" % (key, err.get(key), expect))
elif name == "anthropic_error":
    # Anthropic error object of the /v1/messages routes: argv 4 error.type, 5 status, 6 message text.
    obj = load_json()
    if obj is not None:
        if code != int(sys.argv[5]):
            fail("HTTP %s, expected %s" % (code, sys.argv[5]))
        err = obj.get("error") if isinstance(obj, dict) else None
        if not isinstance(err, dict) or obj.get("type") != "error":
            fail("expected {\"type\":\"error\",\"error\":{...}}, got %s" % raw[:200])
        else:
            if sorted(err.keys()) != ["message", "type"]:
                fail("error keys %s, expected message and type" % sorted(err.keys()))
            if err.get("type") != sys.argv[4]:
                fail("error.type %r, expected %r" % (err.get("type"), sys.argv[4]))
            if len(sys.argv) > 6 and sys.argv[6] not in err.get("message", ""):
                fail("message does not contain %r" % sys.argv[6])
        if "traceback" in raw.lower() or "std::" in raw:
            fail("body looks like a stack trace")
else:
    fail("unknown check %s" % name)

if errors:
    sys.stderr.write(name + " FAILED\n")
    for item in errors:
        sys.stderr.write("  " + item + "\n")
    if raw:
        sys.stderr.write(raw[:500] + "\n")
    sys.exit(1)
sys.exit(0)
PY

auth_args() {
  if [ -n "$API_KEY" ]; then
    printf '%s\0%s\0' -H "Authorization: Bearer ${API_KEY}"
  fi
}

# curl does not take NUL args from a function easily; build an array.
AUTH=()
if [ -n "$API_KEY" ]; then
  AUTH=(-H "Authorization: Bearer ${API_KEY}")
fi

record() {
  local name=$1
  if [ "$2" -eq 0 ]; then
    PASS=$((PASS + 1))
    echo "PASS  $name"
  else
    FAIL=$((FAIL + 1))
    echo "FAIL  $name"
  fi
}

request() {
  local method=$1 url=$2 outfile=$3
  shift 3
  curl -sS -m 180 -D "$TMP/headers" -o "$outfile" -w "%{http_code}" -X "$method" "$url" "$@"
}

run_check() {
  local title=$1
  shift
  if python3 "$TMP/check.py" "$@"; then
    record "$title" 0
  else
    record "$title" 1
  fi
}

echo "vart_llm_server curl smoke  ${BASE}  model=${MODEL}"

ready=0
for _ in 1 2 3 4 5 6 7 8 9 10 11 12; do
  code=$(request GET "${BASE}/health" "$TMP/body") || code=000
  if python3 "$TMP/check.py" health "$TMP/body" "$code" >/dev/null 2>&1; then
    ready=1
    break
  fi
  sleep 5
done
if [ "$ready" -eq 1 ]; then
  record "GET /health ready" 0
else
  record "GET /health ready" 1
fi

code=$(request GET "${BASE}/v1/models" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET /v1/models" models "$TMP/body" "$code" "$MODEL" "$OTHER"

code=$(request GET "${BASE}/v1/models/${MODEL}" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET /v1/models/{model}" model "$TMP/body" "$code" "$MODEL"
code=$(request GET "${BASE}/v1/models/no-such/model" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET /v1/models/{model} unknown id is 404" model_missing "$TMP/body" "$code"
code=$(request GET "${BASE}/v1/models/no-such%2Fmodel" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET /v1/models/{model} encoded unknown id is 404" model_missing "$TMP/body" "$code"
code=$(request GET "${BASE}/models/${MODEL}" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET /models/{model}" model "$TMP/body" "$code" "$MODEL"
code=$(request POST "${BASE}/v1/models/${MODEL}" "$TMP/body" "${AUTH[@]}") || code=000
run_check "POST /v1/models/{model} is 404 Invalid URL" error "$TMP/body" "$code" invalid_request_error 404 \
  "Invalid URL (POST /v1/models/${MODEL})"

if [ -z "$API_KEY" ]; then
  code=$(request GET "${BASE}/v1/models" "$TMP/body" -H "Authorization: Bearer unused-key") || code=000
  run_check "auth disabled ignores Bearer" models "$TMP/body" "$code" "$MODEL"
else
  code=$(request GET "${BASE}/v1/models" "$TMP/body") || code=000
  run_check "auth missing key is 401" error "$TMP/body" "$code" invalid_request_error 401 "You didn't provide an API key" null
  code=$(request GET "${BASE}/v1/models" "$TMP/body" -H "Authorization: Bearer ") || code=000
  run_check "auth empty Bearer is 401" error "$TMP/body" "$code" invalid_request_error 401 "You didn't provide an API key" null
  code=$(request GET "${BASE}/v1/models" "$TMP/body" -H "Authorization: Bearer wrong-key") || code=000
  run_check "auth wrong key is 401" error "$TMP/body" "$code" invalid_request_error 401 "Incorrect API key" invalid_api_key
  code=$(request POST "${BASE}/v1/messages" "$TMP/body" -H "Content-Type: application/json" --data-binary "{}") || code=000
  run_check "auth missing key on messages is 401" anthropic_error "$TMP/body" "$code" authentication_error 401 "x-api-key header is required"
  code=$(request POST "${BASE}/v1/messages" "$TMP/body" -H "x-api-key: wrong-key" -H "Content-Type: application/json" --data-binary "{}") || code=000
  run_check "auth wrong key on messages is 401" anthropic_error "$TMP/body" "$code" authentication_error 401 "invalid x-api-key"
  code=$(request GET "${BASE}/health" "$TMP/body") || code=000
  run_check "auth /health needs no key" health "$TMP/body" "$code"
fi

# OpenAI chat bodies. stop_kind: none, string, or array.
write_chat() {
  python3 - "$1" "$MODEL" "$2" "$3" "$4" "$5" "$6" << 'PY'
import json, sys
path, model, temp, top_p, max_tokens, stop_kind, stream = sys.argv[1:]
body = {
    "model": model,
    "messages": [{"role": "user", "content": "Say hello"}],
    "max_tokens": int(max_tokens),
    "temperature": float(temp),
    "top_p": float(top_p),
    "stream": stream == "true",
}
if stop_kind == "string":
    body["stop"] = "\n"
elif stop_kind == "array":
    body["stop"] = ["\n", "END"]
if stream == "true":
    body["stream_options"] = {"include_usage": True}
json.dump(body, open(path, "w"))
PY
}

post_chat() {
  local title=$1 limit=$2
  shift 2
  write_chat "$TMP/chat.json" "$@"
  code=$(request POST "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}" \
    -H "Content-Type: application/json" --data-binary @"$TMP/chat.json") || code=000
  if python3 "$TMP/check.py" chat "$TMP/body" "$code" "$limit" > "$TMP/tokens"; then
    if [ -z "${SINGLE_PROMPT_TOKENS}" ] || [ "${SINGLE_PROMPT_TOKENS}" = "0" ]; then
      SINGLE_PROMPT_TOKENS=$(cat "$TMP/tokens")
    fi
    record "$title" 0
  else
    record "$title" 1
  fi
}

# temperature, top_p, max_tokens, and stop each take a different OpenAI value.
post_chat "chat temperature=0.2 top_p=1 max_tokens=8" 8 0.2 1 8 none false
post_chat "chat temperature=0.7 top_p=0.9 max_tokens=4 stop=string" 4 0.7 0.9 4 string false
post_chat "chat temperature=1 top_p=0.5 max_tokens=6 stop=array" 6 1.0 0.5 6 array false

write_chat "$TMP/sse.json" 0.3 0.8 8 none true
code=$(request POST "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" -N --data-binary @"$TMP/sse.json") || code=000
run_check "chat stream=true temperature=0.3 top_p=0.8 include_usage" sse "$TMP/body" "$code"

# count_tokens counts what a cache-miss chat of the same message prefills.
python3 - "$TMP/count.json" "$MODEL" << 'PY'
import json, sys
json.dump({"model": sys.argv[2], "max_tokens": 8, "messages": [{"role": "user", "content": "Say hello"}]},
          open(sys.argv[1], "w"))
PY
code=$(request POST "${BASE}/v1/messages/count_tokens" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/count.json") || code=000
if [ "$code" = "200" ] && python3 -c '
import json, sys
tokens = json.load(open(sys.argv[1])).get("input_tokens")
sys.exit(0 if tokens == int(sys.argv[2]) else "input_tokens %r, chat prompt_tokens %s" % (tokens, sys.argv[2]))
' "$TMP/body" "${SINGLE_PROMPT_TOKENS:-0}"; then
  record "count_tokens equals chat prompt_tokens" 0
else
  record "count_tokens equals chat prompt_tokens" 1
fi

# count_tokens between two turns keeps the cache hit, and the hit does not change the count.
python3 - "$TMP/hit1.json" "$MODEL" << 'PY'
import json, sys
json.dump({"model": sys.argv[2], "max_tokens": 8, "temperature": 0,
           "messages": [{"role": "user", "content": "Say hello"}]}, open(sys.argv[1], "w"))
PY
code_turn1=$(request POST "${BASE}/v1/chat/completions" "$TMP/hit1_body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/hit1.json") || code_turn1=000
python3 - "$TMP/hit1_body" "$TMP/hit2.json" "$TMP/hit_count.json" "$MODEL" << 'PY'
import json, sys
try:
    reply = json.load(open(sys.argv[1]))["choices"][0]["message"]["content"] or ""
except Exception:
    reply = ""
messages = [{"role": "user", "content": "Say hello"},
            {"role": "assistant", "content": reply},
            {"role": "user", "content": "Say goodbye"}]
json.dump({"model": sys.argv[4], "max_tokens": 8, "temperature": 0, "messages": messages}, open(sys.argv[2], "w"))
json.dump({"model": sys.argv[4], "max_tokens": 8, "messages": messages}, open(sys.argv[3], "w"))
PY
code_before=$(request POST "${BASE}/v1/messages/count_tokens" "$TMP/count_before" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/hit_count.json") || code_before=000
code_turn2=$(request POST "${BASE}/v1/chat/completions" "$TMP/hit2_body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/hit2.json") || code_turn2=000
code_after=$(request POST "${BASE}/v1/messages/count_tokens" "$TMP/count_after" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/hit_count.json") || code_after=000
if python3 -c '
import json, sys
codes = sys.argv[1:5]
if codes != ["200"] * 4:
    sys.exit("HTTP turn1=%s count=%s turn2=%s count=%s" % tuple(codes))
before = json.load(open(sys.argv[5])).get("input_tokens")
cached = json.load(open(sys.argv[6]))["usage"]["prompt_tokens_details"]["cached_tokens"]
after = json.load(open(sys.argv[7])).get("input_tokens")
if not cached:
    sys.exit("second turn was not a cache hit (cached_tokens %r)" % cached)
if before != after:
    sys.exit("input_tokens %r before the hit, %r after" % (before, after))
' "$code_turn1" "$code_before" "$code_turn2" "$code_after" \
  "$TMP/count_before" "$TMP/hit2_body" "$TMP/count_after"; then
  record "count_tokens keeps the cache hit and its result" 0
else
  record "count_tokens keeps the cache hit and its result" 1
fi

python3 - "$TMP/cmpl.json" "$MODEL" << 'PY'
import json, sys
path, model = sys.argv[1], sys.argv[2]
json.dump({
    "model": model,
    "prompt": "Say hello",
    "max_tokens": 8,
    "temperature": 0.8,
    "top_p": 0.95,
}, open(path, "w"))
PY
code=$(request POST "${BASE}/v1/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/cmpl.json") || code=000
run_check "completions temperature=0.8 top_p=0.95 max_tokens=8" completion "$TMP/body" "$code" 8

python3 - "$TMP/cmpl_sse.json" "$MODEL" << 'PY'
import json, sys
path, model = sys.argv[1], sys.argv[2]
json.dump({
    "model": model,
    "prompt": "Say hello",
    "max_tokens": 8,
    "temperature": 0.8,
    "top_p": 0.95,
    "stream": True,
    "stream_options": {"include_usage": True},
}, open(path, "w"))
PY
code=$(request POST "${BASE}/v1/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" -N --data-binary @"$TMP/cmpl_sse.json") || code=000
run_check "completions stream=true temperature=0.8 top_p=0.95 include_usage" completion_sse "$TMP/body" "$code" 8

python3 - "$TMP/cmpl_sse_lp.json" "$MODEL" << 'PY'
import json, sys
path, model = sys.argv[1], sys.argv[2]
json.dump({
    "model": model,
    "prompt": "Say hello",
    "max_tokens": 8,
    "temperature": 0.8,
    "top_p": 0.95,
    "logprobs": 1,
    "stream": True,
}, open(path, "w"))
PY
code=$(request POST "${BASE}/v1/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" -N --data-binary @"$TMP/cmpl_sse_lp.json") || code=000
run_check "completions stream=true logprobs=1" completion_sse_logprobs "$TMP/body" "$code"

python3 - "$TMP/multi.json" "$MODEL" << 'PY'
import json, sys
path, model = sys.argv[1], sys.argv[2]
json.dump({
    "model": model,
    "messages": [
        {"role": "system", "content": "You are a concise assistant."},
        {"role": "user", "content": "The secret word is banana."},
        {"role": "assistant", "content": "The secret word is banana."},
        {"role": "user", "content": "What is the secret word?"},
    ],
    "max_tokens": 8,
    "temperature": 0.5,
    "top_p": 1,
    "stream": False,
}, open(path, "w"))
PY
code=$(request POST "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/multi.json") || code=000
run_check "multi-turn temperature=0.5 top_p=1" multi "$TMP/body" "$code" "${SINGLE_PROMPT_TOKENS:-0}"

code=$(request POST "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary "{") || code=000
run_check "malformed JSON" error "$TMP/body" "$code" invalid_request_error 400 "We could not parse the JSON body" null

HI="[{\"role\":\"user\",\"content\":\"hi\"}]"
# Requests that must fail. The table writes one body file per case and a manifest for the loop below.
python3 - "$TMP" "$MODEL" << 'PY'
import json, os, sys

tmp, model = sys.argv[1], sys.argv[2]
chat = "chat/completions"
hi = [{"role": "user", "content": "hi"}]


def user(content):
    return [{"role": "user", "content": content}]


# label, route, HTTP status, error.code (None is null), error.param (None is null), body
# The body gets "model" unless it sets one.
# The messages routes use Anthropic errors: error.code is not checked and error.param must appear in the message.
cases = [
    ("unknown model", chat, 404, "model_not_found", None, {"model": "no-such-model", "messages": hi}),
    ("missing messages", chat, 400, "missing_required_parameter", "messages", {}),
    ("empty messages", chat, 400, "empty_array", "messages", {"messages": []}),
    ("bad role", chat, 400, "invalid_value", "messages[0].role",
     {"messages": [{"role": "bot", "content": "hi"}]}),
    ("user message without content", chat, 400, "missing_required_parameter", "messages[0].content",
     {"messages": [{"role": "user"}]}),
    ("system-only messages", chat, 400, "invalid_value", "messages",
     {"messages": [{"role": "system", "content": "hi"}]}),
    ("trailing assistant message", chat, 400, "invalid_value", "messages",
     {"messages": hi + [{"role": "assistant", "content": "yo"}]}),
    ("max_tokens 0", chat, 400, "integer_below_min_value", "max_tokens", {"messages": hi, "max_tokens": 0}),
    ("max_tokens string", chat, 400, "invalid_type", "max_tokens", {"messages": hi, "max_tokens": "8"}),
    ("max_tokens above int range", chat, 400, "integer_above_max_value", "max_tokens",
     {"messages": hi, "max_tokens": 18446744073709551615}),
    ("temperature above 2", chat, 400, "decimal_above_max_value", "temperature",
     {"messages": hi, "temperature": 3}),
    ("top_p -0.1", chat, 400, "decimal_below_min_value", "top_p", {"messages": hi, "top_p": -0.1}),
    ("function_call auto", chat, 400, "unsupported_value", "function_call",
     {"messages": hi, "function_call": "auto"}),
    ("modalities audio", chat, 400, "unsupported_value", "modalities[0]",
     {"messages": hi, "modalities": ["audio"]}),
    ("prediction is a string", chat, 400, "invalid_type", "prediction",
     {"messages": hi, "prediction": "x"}),
    ("tools unsupported", chat, 400, "unsupported_parameter", "tools",
     {"messages": hi, "tools": [{"type": "function", "function": {"name": "f"}}]}),
    ("content part type foo", chat, 400, "invalid_value", "messages[0].content[0].type",
     {"messages": user([{"type": "foo", "text": "hi"}])}),
    ("content part image_url", chat, 400, "unsupported_value", "messages[0].content[0].type",
     {"messages": user([{"type": "image_url", "image_url": {"url": "x"}}])}),
    ("response_format json_object", chat, 400, "unsupported_value", "response_format.type",
     {"messages": hi, "response_format": {"type": "json_object"}}),
    ("response_format foo", chat, 400, "invalid_value", "response_format.type",
     {"messages": hi, "response_format": {"type": "foo"}}),
    ("presence_penalty 1", chat, 400, "unsupported_value", "presence_penalty",
     {"messages": hi, "presence_penalty": 1}),
    ("n 0", chat, 400, "integer_below_min_value", "n", {"messages": hi, "n": 0}),
    ("stream_options without stream", chat, 400, None, "stream_options",
     {"messages": hi, "stream_options": {"include_usage": True}}),
    ("stop with 5 entries", chat, 400, "array_above_max_length", "stop",
     {"messages": hi, "stop": ["a", "b", "c", "d", "e"]}),
    ("completions prompt is a number", "completions", 400, "invalid_type", "prompt", {"prompt": 5}),
    ("completions best_of not above n", "completions", 400, "invalid_value", "best_of",
     {"prompt": "a", "best_of": 3, "n": 3}),
    ("responses missing input", "responses", 400, "missing_required_parameter", "input", {}),
    ("responses bad role", "responses", 400, "invalid_value", "input[0].role",
     {"input": [{"role": "bot", "content": "hi"}]}),
    ("responses max_output_tokens 0", "responses", 400, "integer_below_min_value", "max_output_tokens",
     {"input": "hi", "max_output_tokens": 0}),
    ("responses function_call item", "responses", 400, "unsupported_value", "input[1].type",
     {"input": [{"role": "user", "content": "hi"},
                {"type": "function_call", "call_id": "c1", "name": "f", "arguments": "{}"}]}),
    ("responses input_image", "responses", 400, "unsupported_value", "input[0].content[0].type",
     {"input": [{"role": "user", "content": [{"type": "input_image", "image_url": "x"}]}]}),
    ("responses reasoning", "responses", 400, "unsupported_parameter", "reasoning",
     {"input": "hi", "reasoning": {"effort": "low"}}),
    ("responses text.format json_object", "responses", 400, "unsupported_value", "text.format.type",
     {"input": "hi", "text": {"format": {"type": "json_object"}}}),
    ("responses truncation auto", "responses", 400, "unsupported_value", "truncation",
     {"input": "hi", "truncation": "auto"}),
    ("responses truncation smart", "responses", 400, "invalid_value", "truncation",
     {"input": "hi", "truncation": "smart"}),
    ("responses include unknown value", "responses", 400, "invalid_value", "include[0]",
     {"input": "hi", "include": ["bogus"]}),
    ("responses previous_response_id not found", "responses", 400, None, "previous_response_id",
     {"input": "hi", "previous_response_id": "resp_missing"}),
    ("responses previous_response_id is a number", "responses", 400, "invalid_type", "previous_response_id",
     {"input": "hi", "previous_response_id": 7}),
    ("stop is an empty array", chat, 400, "empty_array", "stop", {"messages": hi, "stop": []}),
    ("user is a number", chat, 400, "invalid_type", "user", {"messages": hi, "user": 5}),
    ("store is a string", chat, 400, "invalid_type", "store", {"messages": hi, "store": "yes"}),
    ("service_tier unknown", chat, 400, "invalid_value", "service_tier",
     {"messages": hi, "service_tier": "bogus"}),
    ("metadata is a string", chat, 400, "invalid_type", "metadata", {"messages": hi, "metadata": "x"}),
    ("metadata value is a number", chat, 400, "invalid_type", "metadata.run",
     {"messages": hi, "metadata": {"run": 1}}),
    ("moderations capability", "moderations", 400, None, None, {"input": "hi"}),
    ("messages tool_use block", "messages", 400, None, "messages[1].content[0].type",
     {"max_tokens": 4,
      "messages": [{"role": "user", "content": "hi"},
                   {"role": "assistant",
                    "content": [{"type": "tool_use", "id": "t1", "name": "f", "input": {}}]},
                   {"role": "user", "content": "hi"}]}),
    ("messages unknown model", "messages", 404, None, "no-such-model",
     {"model": "no-such-model", "max_tokens": 4, "messages": hi}),
    ("messages missing messages", "messages", 400, None, "messages", {"max_tokens": 4}),
    ("count_tokens tool_result block", "messages/count_tokens", 400, None, "messages[0].content[0].type",
     {"messages": user([{"type": "tool_result", "tool_use_id": "t1", "content": "ok"}])}),
]
anthropic_routes = ("messages", "messages/count_tokens")
anthropic_types = {400: "invalid_request_error", 404: "not_found_error"}

# label|route|status|error.code|error.param|shape|error.type|body file
with open(os.path.join(tmp, "cases.txt"), "w") as manifest:
    for index, (label, route, status, code, param, body) in enumerate(cases):
        body_file = os.path.join(tmp, "case_%d.json" % index)
        with open(body_file, "w") as handle:
            json.dump({"model": model, **body}, handle)
        shape = "anthropic" if route in anthropic_routes else "openai"
        error_type = anthropic_types[status] if shape == "anthropic" else "invalid_request_error"
        manifest.write("|".join([label, route, str(status), code or "null", param or "null", shape, error_type,
                                 body_file]) + "\n")
PY
while IFS='|' read -r label route status err_code param shape err_type body_file; do
  code=$(request POST "${BASE}/v1/${route}" "$TMP/body" "${AUTH[@]}" \
    -H "Content-Type: application/json" --data-binary @"$body_file") || code=000
  if [ "$shape" = anthropic ]; then
    run_check "$label" anthropic_error "$TMP/body" "$code" "$err_type" "$status" "$param"
  else
    run_check "$label" error "$TMP/body" "$code" "$err_type" "$status" "" "$err_code" "$param"
  fi
done < "$TMP/cases.txt"

# Stored Responses: the object, its input items, previous_response_id, then DELETE and a 404 for the id.
python3 - "$TMP/resp.json" "$MODEL" << 'PY'
import json, sys
path, model = sys.argv[1], sys.argv[2]
json.dump({
    "model": model,
    "instructions": "Be brief.",
    "input": "Say hello",
    "max_output_tokens": 8,
    "metadata": {"run": "smoke"},
}, open(path, "w"))
PY
code=$(request POST "${BASE}/v1/responses" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/resp.json") || code=000
run_check "responses object fields, echo and store" response "$TMP/body" "$code" echo
RESP_ID=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("id", ""))' "$TMP/body" 2>/dev/null) || RESP_ID=""

code=$(request GET "${BASE}/v1/responses/${RESP_ID}" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET /v1/responses/{id} returns the stored object" object_id "$TMP/body" "$code" "$RESP_ID" response
code=$(request GET "${BASE}/v1/responses/${RESP_ID}/input_items" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET /v1/responses/{id}/input_items" items "$TMP/body" "$code"

python3 - "$TMP/resp2.json" "$MODEL" "$RESP_ID" << 'PY'
import json, sys
path, model, previous = sys.argv[1], sys.argv[2], sys.argv[3]
json.dump({
    "model": model,
    "input": "Repeat the word hello.",
    "max_output_tokens": 8,
    "previous_response_id": previous,
}, open(path, "w"))
PY
code=$(request POST "${BASE}/v1/responses" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/resp2.json") || code=000
run_check "responses previous_response_id continues the stored turn" response "$TMP/body" "$code"

code=$(request DELETE "${BASE}/v1/responses/${RESP_ID}" "$TMP/body" "${AUTH[@]}") || code=000
run_check "DELETE /v1/responses/{id}" deleted "$TMP/body" "$code" "$RESP_ID" response
code=$(request GET "${BASE}/v1/responses/${RESP_ID}" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET deleted response is 404" error "$TMP/body" "$code" invalid_request_error 404 "No response found" - -

python3 - "$TMP/resp_sse.json" "$MODEL" << 'PY'
import json, sys
path, model = sys.argv[1], sys.argv[2]
json.dump({"model": model, "input": "Say hello", "max_output_tokens": 8, "stream": True}, open(path, "w"))
PY
code=$(request POST "${BASE}/v1/responses" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" -N --data-binary @"$TMP/resp_sse.json") || code=000
run_check "responses stream event order and sequence_number" response_sse "$TMP/body" "$code"

# Stored chat completions: store=true is listed and readable; the default (no store) is not stored.
python3 - "$TMP/chat_store.json" "$TMP/chat_plain.json" "$MODEL" << 'PY'
import json, sys
stored, plain, model = sys.argv[1], sys.argv[2], sys.argv[3]
messages = [{"role": "user", "content": "Say hello"}]
json.dump({"model": model, "messages": messages, "max_tokens": 4, "store": True}, open(stored, "w"))
json.dump({"model": model, "messages": messages, "max_tokens": 4}, open(plain, "w"))
PY
code=$(request POST "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/chat_store.json") || code=000
run_check "chat store=true returns a stored completion" chat "$TMP/body" "$code" 4
CHAT_ID=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("id", ""))' "$TMP/body" 2>/dev/null) || CHAT_ID=""
code=$(request GET "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET /v1/chat/completions lists the stored completion" list "$TMP/body" "$code" "$CHAT_ID"
code=$(request GET "${BASE}/v1/chat/completions/${CHAT_ID}" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET /v1/chat/completions/{id}" object_id "$TMP/body" "$code" "$CHAT_ID" chat.completion
code=$(request DELETE "${BASE}/v1/chat/completions/${CHAT_ID}" "$TMP/body" "${AUTH[@]}") || code=000
run_check "DELETE /v1/chat/completions/{id}" deleted "$TMP/body" "$code" "$CHAT_ID" chat.completion.deleted
code=$(request GET "${BASE}/v1/chat/completions/${CHAT_ID}" "$TMP/body" "${AUTH[@]}") || code=000
run_check "GET deleted chat completion is 404" error "$TMP/body" "$code" invalid_request_error 404 "No chat completion found" - -
code=$(request POST "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/chat_plain.json") || code=000
PLAIN_ID=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("id", ""))' "$TMP/body" 2>/dev/null) || PLAIN_ID=""
code=$(request GET "${BASE}/v1/chat/completions/${PLAIN_ID}" "$TMP/body" "${AUTH[@]}") || code=000
run_check "chat without store is not stored (404)" error "$TMP/body" "$code" invalid_request_error 404 "No chat completion found" - -

python3 - "$TMP/unknown.json" "$MODEL" << 'PY'
import json, sys
path, model = sys.argv[1], sys.argv[2]
json.dump({
    "model": model,
    "messages": [{"role": "user", "content": "Say hello"}],
    "max_tokens": 4,
    "not_an_openai_parameter": True,
}, open(path, "w"))
PY
code=$(request POST "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/unknown.json") || code=000
if python3 "$TMP/check.py" chat "$TMP/body" "$code" 4 >/dev/null; then
  record "unknown parameter ignored" 0
else
  record "unknown parameter ignored" 1
fi

code=$(request POST "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}" -H "Content-Type: application/json" \
  --data-binary "{\"model\":\"${MODEL}\",\"messages\":${HI},\"max_tokens\":4,\"n\":1,\"presence_penalty\":0,\"frequency_penalty\":0}") || code=000
run_check "default n and penalties accepted" chat "$TMP/body" "$code" 4

python3 - "$TMP/huge.json" "$MODEL" << 'PY'
import json, sys
path, model = sys.argv[1], sys.argv[2]
json.dump({
    "model": model,
    "messages": [{"role": "user", "content": "hello " * 20000}],
    "max_tokens": 1,
    "temperature": 0.7,
    "top_p": 0.9,
}, open(path, "w"))
PY
code=$(request POST "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/huge.json") || code=000
run_check "oversize context" context "$TMP/body" "$code"

# The prompt is refused before the first event, so a stream gets a plain HTTP 400 body.
python3 - "$TMP/huge.json" "$TMP/huge_stream.json" "$TMP/huge_responses.json" "$TMP/huge_messages.json" << 'PY'
import json, sys
body = json.load(open(sys.argv[1]))
json.dump(dict(body, stream=True), open(sys.argv[2], "w"))
json.dump({"model": body["model"], "input": body["messages"][0]["content"], "max_output_tokens": 1},
          open(sys.argv[3], "w"))
json.dump({"model": body["model"], "messages": body["messages"], "max_tokens": 1}, open(sys.argv[4], "w"))
PY
code=$(request POST "${BASE}/v1/chat/completions" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/huge_stream.json") || code=000
run_check "oversize context stream=true" context "$TMP/body" "$code"
code=$(request POST "${BASE}/v1/responses" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/huge_responses.json") || code=000
run_check "oversize context responses" context "$TMP/body" "$code" input
code=$(request POST "${BASE}/v1/messages" "$TMP/body" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/huge_messages.json") || code=000
run_check "oversize context messages" anthropic_error "$TMP/body" "$code" invalid_request_error 400 "maximum context length"

python3 - "$TMP/other.json" "$OTHER" << 'PY'
import json, sys
path, model = sys.argv[1], sys.argv[2]
json.dump({
    "model": model,
    "messages": [{"role": "user", "content": "Say hello"}],
    "max_tokens": 8,
    "temperature": 0.2,
    "top_p": 1,
    "stream": False,
}, open(path, "w"))
PY
# Model switch loads the other catalog model before the first token.
code=$(curl -sS -m 300 -o "$TMP/body" -w "%{http_code}" -X POST \
  "${BASE}/v1/chat/completions" "${AUTH[@]}" \
  -H "Content-Type: application/json" --data-binary @"$TMP/other.json") || code=000
run_check "chat model=${OTHER}" chat "$TMP/body" "$code" 8

echo
echo "${PASS} passed, ${FAIL} failed"
[ "$FAIL" -eq 0 ]
