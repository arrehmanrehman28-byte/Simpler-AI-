#!/usr/bin/env python3
"""Minimal mock llama-server for deterministic Simpler AI end-to-end tests."""
import argparse
import http.server
import json
import os
import signal
import sys
import time

LAUNCH_ARGS = []
DEMO_MODE = os.environ.get("SIMPLER_MOCK_DEMO") == "1"


def build_demo_reply(prompt: str, model: str, temp) -> tuple[str, str]:
    low = prompt.lower()
    if "kv-cache" in low or "q8_0" in low:
        return (
            "Checking ggml block layouts: f16 uses 2 B/el, q8_0 uses 34 B per 32 elems, q4_0 uses 18 B per 32 elems.",
            "Here is how Simpler AI sizes KV-cache quantization types using exact `ggml` block ratios:\n\n"
            "| Type | Bytes / elem | Savings vs f16 | Flash Attn | Best for |\n"
            "| --- | --- | --- | --- | --- |\n"
            "| `f16` | 2.00 | 1.0x | Auto | Lossless quality when RAM is comfortable |\n"
            "| `q8_0` | 1.0625 | ~1.88x | Required for V | Negligible quality drop, nearly 2x context |\n"
            "| `q4_0` | 0.5625 | ~3.55x | Required for V | Maximum context under very tight RAM caps |\n\n"
            "> In **auto** mode, Simpler AI stays on `f16` whenever 8K context fits, stepping down only when memory is tight.",
        )
    if "mmap" in low:
        return (
            "Summarizing POSIX mmap + no-mlock behavior in llama.cpp.",
            "- **Instant startup:** Maps the `.gguf` file directly into virtual address space instead of copying gigabytes into heap RAM.\n"
            "- **OS-reclaimable pages:** Because Simpler AI keeps `mlock` disabled by default, the kernel can cleanly drop cold weight pages under memory pressure.\n"
            "- **Strict guardrails:** Combined with Simpler AI's pre-load budget check and live RSS watchdog, systems avoid sudden freezes or OOM kills.",
        )
    if "python" in low:
        return (
            "Writing a zero-dependency stdlib streaming client for /v1/chat/completions.",
            "You can stream tokens using only Python's standard library:\n\n"
            "```python\n"
            "import json, urllib.request\n\n"
            "req = urllib.request.Request(\n"
            "    'http://127.0.0.1:11434/v1/chat/completions',\n"
            "    data=json.dumps({\n"
            f"        'model': '{model}',\n"
            "        'stream': True,\n"
            "        'messages': [{'role': 'user', 'content': 'Hello!'}],\n"
            "    }).encode(),\n"
            "    headers={'Content-Type': 'application/json'},\n"
            ")\n"
            "with urllib.request.urlopen(req) as r:\n"
            "    for raw in r:\n"
            "        line = raw.decode().strip()\n"
            "        if line.startswith('data:') and line != 'data: [DONE]':\n"
            "            ev = json.loads(line[5:])\n"
            "            print(ev['choices'][0]['delta'].get('content', ''), end='', flush=True)\n"
            "```",
        )
    return (
        "",
        f"Received on **{model}** (`temp={temp}`) via the mock preview backend:\n\n"
        f"> {prompt}\n\n"
        "Install `llama-server` (`./scripts/install-backend.sh` or `brew install llama.cpp`) to run real local GGUF inference.",
    )


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        sys.stderr.write("[mock-llama] " + (fmt % args) + "\n")
        sys.stderr.flush()

    def do_GET(self):
        if self.path == "/health":
            body = json.dumps({"status": "ok", "args": LAUNCH_ARGS}).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(length) if length > 0 else b"{}"
        req = json.loads(raw.decode("utf-8"))
        messages = req.get("messages", [])
        last_user = messages[-1]["content"] if messages else req.get("prompt", "")
        model = req.get("model", "mock")
        reasoning = ""
        if DEMO_MODE:
            reasoning, reply = build_demo_reply(last_user, model, req.get("temperature"))
        else:
            reply = f"echo:{last_user} (temp={req.get('temperature')})"

        if self.path in ("/v1/chat/completions", "/v1/completions") and req.get("stream"):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Connection", "close")
            self.end_headers()
            if reasoning:
                for i in range(0, len(reasoning), 10):
                    rchunk = {
                        "id": "chatcmpl-mock",
                        "object": "chat.completion.chunk",
                        "model": model,
                        "choices": [{"index": 0, "delta": {"reasoning_content": reasoning[i : i + 10]}, "finish_reason": None}],
                    }
                    self.wfile.write(f"data: {json.dumps(rchunk)}\n\n".encode())
                    self.wfile.flush()
                    time.sleep(0.015)
            tokens = [reply[i : i + 6] for i in range(0, len(reply), 6)]
            for tok in tokens:
                chunk = {
                    "id": "chatcmpl-mock",
                    "object": "chat.completion.chunk",
                    "model": model,
                    "choices": [{"index": 0, "delta": {"content": tok}, "finish_reason": None}],
                }
                self.wfile.write(f"data: {json.dumps(chunk)}\n\n".encode())
                self.wfile.flush()
                time.sleep(0.015)
            done_chunk = {
                "id": "chatcmpl-mock",
                "object": "chat.completion.chunk",
                "model": model,
                "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}],
            }
            self.wfile.write(f"data: {json.dumps(done_chunk)}\n\ndata: [DONE]\n\n".encode())
            self.wfile.flush()
            return

        body = json.dumps(
            {
                "id": "chatcmpl-mock",
                "object": "chat.completion",
                "model": model,
                "choices": [
                    {
                        "index": 0,
                        "message": {"role": "assistant", "content": reply},
                        "finish_reason": "stop",
                    }
                ],
                "received_request": req,
                "launch_args": LAUNCH_ARGS,
            }
        ).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def main():
    global LAUNCH_ARGS
    LAUNCH_ARGS = sys.argv[1:]
    p = argparse.ArgumentParser()
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    args, _ = p.parse_known_args()

    class FastHTTPServer(http.server.ThreadingHTTPServer):
        def server_bind(self):
            http.server.socketserver.TCPServer.server_bind(self)
            self.server_name = str(self.server_address[0])
            self.server_port = int(self.server_address[1])

    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    srv = FastHTTPServer((args.host, args.port), Handler)
    sys.stderr.write(f"[mock-llama] listening on {args.host}:{args.port}\n")
    sys.stderr.flush()
    srv.serve_forever()


if __name__ == "__main__":
    main()
