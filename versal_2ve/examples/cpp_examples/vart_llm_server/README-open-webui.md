# Open WebUI with vart_llm_server (VEK385)

Open WebUI is a free, open-source, and self-hosted web-based graphical user interface (GUI) that lets you interact with large language models (LLMs) like a private version of ChatGPT. Rather than relying on command-line tools or sending all your data to third-party cloud services, it gives you a clean browser interface to run and manage AI on your own hardware or private servers.

Finish the first curl in [README.md](README.md) before this page. That page starts the server. This page adds a browser chat on your PC.

The VEK385 running `vart_llm_server` is the model server. Open WebUI runs on the host PC. Two Firefox clients can open the same Open WebUI: `Firefox client` on the host PC, and `Firefox client 2` on Host PC 2, another PC on the ethernet. Only Open WebUI talks to `vart_llm_server`. Shell examples that use curl are in [README.md](README.md).

## 1. Setup

Boot the board with the ethernet cable connected. The addresses below are examples. Replace `192.168.1.10` with the board address. `192.168.1.20` is the example address of Host PC 2, the second PC that runs `Firefox client 2`. Replace it with that PC's address.

![Open WebUI setup](images/OpenWebUI_bd.png)

| Role | Where it runs | Listen |
| --- | --- | --- |
| Firefox client | Host PC (the PC running Open WebUI) | none |
| Open WebUI | Host PC | `0.0.0.0:8080` |
| Firefox client 2 | Host PC 2 (another PC on the ethernet) | none |
| `vart_llm_server` | VEK385 | `0.0.0.0:8083` |

Start the server with `--port 8083`, the same port as [README.md](README.md). Every board URL on this page uses `8083`. Open WebUI listens on port `8080` on the PC. If your server is on another port, change `8083` in each board URL.

The PC that runs Open WebUI must be able to reach the board. From that PC:

```bash
ping -c 3 192.168.1.10
```

A reply means the board is reachable from the PC that runs Open WebUI.

## 2. Install

Install Open WebUI and Firefox on the PC that will run the chat UI. Python 3.11 or newer is required for Open WebUI 0.12.4.

### 2.1 Open WebUI

```bash
python3 -m venv open-webui-env
./open-webui-env/bin/pip install --upgrade pip
./open-webui-env/bin/pip install --no-cache-dir 'open-webui==0.12.4'
./open-webui-env/bin/open-webui --help
```

The install is about 2.4 GB and takes 10 to 15 minutes. `open-webui --help` printing usage means the package is in place.

### 2.2 Firefox

Open WebUI needs Firefox 115 or newer. An older Firefox shows `500: Internal Error` on the chat page.

Check the browser already on the PC:

```bash
firefox --version
```

If the version is 115 or newer, use that `firefox`. Otherwise install one.

Ubuntu or Debian:

```bash
sudo apt update
sudo apt install firefox
firefox --version
```

A PC where the package Firefox is older than 115, or where packages cannot be installed, can use the Firefox 115 ESR tarball:

```bash
mkdir -p "$HOME/firefox-esr115"
cd "$HOME/firefox-esr115"
curl -fL -o ff.tar.bz2 \
  https://ftp.mozilla.org/pub/firefox/releases/115.44.0esr/linux-x86_64/en-US/firefox-115.44.0esr.tar.bz2
tar xjf ff.tar.bz2 && rm ff.tar.bz2
./firefox/firefox --version
```

Expected: `Mozilla Firefox 115.44.0esr`. Later steps call this binary `$HOME/firefox-esr115/firefox/firefox`. If `firefox --version` is already 115 or newer, call `firefox` instead.

## 3. Run

Boot the board with the ethernet cable connected, then start the server, then Open WebUI, then Firefox.

### 3.1 Start vart_llm_server on the board

On the board, confirm the ethernet interface has an address. On VEK385 that interface is often `end0`.

```bash
ip -4 addr show end0
```

Build, copy, the overlay, and the ready `/health` body are in [Running on the Board](README.md#running-on-the-board). Start the server only after that page's `/health` line is `idle` and `ready` true.

```bash
vart_llm_server --config /etc/vai/vart_llm_server/json_configs/server.json --port 8083
```

The log line `listening on 0.0.0.0:8083` means the port is open on the board ethernet. The default catalog starts `AMD-OLMo-1B-SFT-DPO_E2E` and also lists `Llama3.2-1B_E2E`. The first model load takes 1 to 3 minutes. During that time `/health` returns `"status":"loading"` and `"ready":false`.

From the host PC (the shell on the board does not prove the port is reachable on ethernet):

```bash
curl -s http://192.168.1.10:8083/health
```

Ready:

```json
{"status":"idle","ready":true,"model":"AMD-OLMo-1B-SFT-DPO_E2E"}
```

To require a key:

```bash
vart_llm_server --config /etc/vai/vart_llm_server/json_configs/server.json --port 8083 --api-key <key>
```

Pass the same key to Open WebUI as `OPENAI_API_KEY`. With the command that has no `--api-key`, use `OPENAI_API_KEY=none`.

### 3.2 Start Open WebUI on the host PC

Change `192.168.1.10` to the VEK385 address where `vart_llm_server` is running.

```bash
source open-webui-env/bin/activate

export OPENAI_API_BASE_URL=http://192.168.1.10:8083/v1
# No key was passed to vart_llm_server. If you used --api-key, put that key here.
export OPENAI_API_KEY=none
export ENABLE_OLLAMA_API=false
export WEBUI_AUTH=false
export ENABLE_PERSISTENT_CONFIG=false

# The board runs one request at a time. These flags stop extra requests.
export ENABLE_TITLE_GENERATION=false
export ENABLE_TAGS_GENERATION=false
export ENABLE_FOLLOW_UP_GENERATION=false
export ENABLE_AUTOCOMPLETE_GENERATION=false
export ENABLE_RETRIEVAL_QUERY_GENERATION=false
export ENABLE_SEARCH_QUERY_GENERATION=false

# Skip a proxy for the board, if the PC has one set.
export NO_PROXY=192.168.1.10,localhost,127.0.0.1
export no_proxy=$NO_PROXY

open-webui serve --host 0.0.0.0 --port 8080
```

`WEBUI_AUTH=false` opens the chat page with no login. Be patient on the first start. Open WebUI creates its database, and that takes a few minutes. Leave this terminal running.

Wait until the log prints this banner. That means the program has finished starting:

```text
 ██████╗ ██████╗ ███████╗███╗   ██╗    ██╗    ██╗███████╗██████╗ ██╗   ██╗██╗
██╔═══██╗██╔══██╗██╔════╝████╗  ██║    ██║    ██║██╔════╝██╔══██╗██║   ██║██║
██║   ██║██████╔╝█████╗  ██╔██╗ ██║    ██║ █╗ ██║█████╗  ██████╔╝██║   ██║██║
██║   ██║██╔═══╝ ██╔══╝  ██║╚██╗██║    ██║███╗██║██╔══╝  ██╔══██╗██║   ██║██║
╚██████╔╝██║     ███████╗██║ ╚████║    ╚███╔███╔╝███████╗██████╔╝╚██████╔╝██║
 ╚═════╝ ╚═╝     ╚══════╝╚═╝  ╚═══╝     ╚══╝╚══╝ ╚══════╝╚═════╝  ╚═════╝ ╚═╝
```

After the banner, open another terminal on the same PC and check that Open WebUI answers:

```bash
curl -s http://localhost:8080/health
```

`{"status":true}` means Open WebUI is up. Do this before you open Firefox.

A PC with no internet can also set `HF_HUB_OFFLINE=1`. Open WebUI may print `LocalEntryNotFoundError` for a missing download. Chat still works. This board cannot search uploaded files.

`[Errno 98] address already in use` means port 8080 is already taken. Use the running UI, or stop it and start once:

```bash
pkill -f "open-webui serve"
```

### 3.3 Open Firefox

On the same PC:

```bash
firefox http://localhost:8080
```

Or, if step 2.2 installed the tarball:

```bash
"$HOME/firefox-esr115/firefox/firefox" http://localhost:8080
```

### 3.4 Open Firefox client 2 on Host PC 2

Host PC 2 is any other PC on the same ethernet network. It runs only Firefox. Open WebUI does not need to be installed there, and the board is not contacted from Host PC 2. Its browser talks only to Open WebUI on the host PC. Section 2.2 applies to Host PC 2 too: Firefox must be 115 or newer.

Replace `<host-pc-ip>` below with the address of the host PC that runs Open WebUI. Use the real address on your network, not `192.168.1.10`, which is the board.

On Host PC 2, check that Open WebUI answers:

```bash
ping -c 3 <host-pc-ip>
curl -s http://<host-pc-ip>:8080/health
```

`{"status":true}` means Open WebUI is reachable from Host PC 2. Then open Firefox on Host PC 2 at:

```bash
firefox http://<host-pc-ip>:8080
```

The URL has no `/v1`. The browser opens the Open WebUI chat page. `/v1` is only used by the server-side client of `vart_llm_server`.

## 4. Model settings

Set this once for `AMD-OLMo-1B-SFT-DPO_E2E`. Repeat it for `Llama3.2-1B_E2E`.

This server cannot use tools or file upload. If those stay on, the chat fails with `is not supported with this model`. Turn streaming off so the whole answer arrives at once.

1. Open the chat page. The model name is above the message box. Controls are on the right.

![Chat page](images/01-chat-page.png)

2. Open the model menu and choose **Edit**.

![Model menu](images/02-models-list.png)

3. In the model editor, set **Builtin Tools** to **None**. Select **Save & Update**.

![Model editor, Builtin Tools none](images/03-capabilities.png)

4. Open **Controls**. Set **Stream Chat Response** to **Off**.

![Stream Chat Response off](images/04-disable-stream.png)

In each chat, leave the controls under the message box off: Web Search, Code Interpreter, Image Generation, and Memory. Do not attach tools.

## 5. What a chat looks like

With **Stream Chat Response** set to **Off**, wait. The answer appears in one piece. The first question in a new chat is answered from that question alone.

![First answer](images/06-reply.png)

Ask the next question in the same chat. The board keeps the earlier question and answer in memory. That memory is the KV cache. Open WebUI sends the whole chat again, and the server adds only the new question onto the memory it already has. The picture shows `1 + 1 = ?` answered with `2`, then `what was last answer` in the same chat.

![Follow-up in the same chat](images/07-reply2.png)

The board answers one question at a time. While an answer is running, do not send another. From another terminal on the host PC you can see that:

```bash
curl -s http://192.168.1.10:8083/health
```

`"status":"busy"` means an answer is still running. `"status":"idle"` means the board is free. If you send a second question while the status is busy, the board replies HTTP 503, `The VART queue is full`. Wait until the first answer is on the page, then send the next one.

This Olmo model fits only a short chat, 128 tokens. When the chat is longer than that, the answer stops and the page says the maximum length was reached. Click **New Chat**. A new chat starts with empty memory, so you can ask again.

File upload, web search, and document search do not work here. The board has no place to store or search documents.

## 6. Troubleshooting

| Symptom | Cause | Fix |
| --- | --- | --- |
| Browser shows `500: Internal Error` | Firefox older than 115 | Section 2.2 |
| `ping 192.168.1.10` gets no reply | The PC cannot reach the board | Check the cable and the board address, then ping again |
| `curl http://192.168.1.10:8083/health` fails from the PC | No IP, or the server is still down | Section 3.1. Confirm `ip -4 addr` on the board and the log line `listening on 0.0.0.0:8083` |
| `/health` stays `"ready":false` | Model still loading | Wait 1 to 3 minutes |
| Model list empty, or a connection error | Wrong board address, server down, or a proxy | `curl -s http://192.168.1.10:8083/health` from the PC. Put the board address in `NO_PROXY` |
| `Unsupported parameter: 'tools' is not supported with this model.` | Builtin Tools is on | Section 4, step 3 |
| HTTP 503, queue is full | A second question was sent while the first answer was still running | Wait until `/health` says `"status":"idle"`, then send the next question |
| `LocalEntryNotFoundError` for MiniLM | No internet and no cached embedding model | Chat works once port 8080 returns `{"status":true}` |
| `[Errno 98] address already in use` on 8080 | Open WebUI is already running | `curl -s http://localhost:8080/health` |
| Open WebUI health stays silent after start | The first start is still creating its database | Wait for the OPEN WEBUI banner, then run `curl` again from the other terminal |
| Firefox client 2 on Host PC 2 cannot open `http://<host-pc-ip>:8080` | Host PC 2 cannot reach the Open WebUI host, or a firewall blocks port 8080 on that host | From Host PC 2 run `ping -c 3 <host-pc-ip>` and `curl -s http://<host-pc-ip>:8080/health`. Allow TCP 8080 on the Open WebUI host, and check that Open WebUI runs with `--host 0.0.0.0` |
