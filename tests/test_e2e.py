#!/usr/bin/env python3
"""End-to-end integration tests for Simpler AI CLI, REST API, pull, and auto-unload."""
import hashlib
import http.server
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def write_gguf(path: str, arch="qwen2", name="Qwen2.5-3B-Instruct", layers=36, ctx=32768,
               embd=2048, heads=16, kv_heads=2, ft=15):
    def s_bytes(s: str) -> bytes:
        b = s.encode()
        return struct.pack("<Q", len(b)) + b

    def kv_str(k: str, v: str) -> bytes:
        return s_bytes(k) + struct.pack("<I", 8) + s_bytes(v)

    def kv_u32(k: str, v: int) -> bytes:
        return s_bytes(k) + struct.pack("<II", 4, v)

    kvs = [
        kv_str("general.architecture", arch),
        kv_str("general.name", name),
        kv_u32("general.file_type", ft),
        kv_u32(f"{arch}.block_count", layers),
        kv_u32(f"{arch}.context_length", ctx),
        kv_u32(f"{arch}.embedding_length", embd),
        kv_u32(f"{arch}.attention.head_count", heads),
        kv_u32(f"{arch}.attention.head_count_kv", kv_heads),
        kv_str("tokenizer.chat_template", "{{ messages }}"),
    ]
    with open(path, "wb") as f:
        f.write(b"GGUF")
        f.write(struct.pack("<IQQ", 3, 0, len(kvs)))
        for kv in kvs:
            f.write(kv)


def run_cli(bin_path, args, env, check=True):
    try:
        res = subprocess.run(
            [bin_path] + args,
            env=env,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=30,
        )
    except subprocess.TimeoutExpired as e:
        extra = ""
        home = env.get("SIMPLER_HOME", "")
        for lf in ("daemon.log", "llama-server.log"):
            lp = os.path.join(home, lf)
            if os.path.isfile(lp):
                with open(lp, "r", encoding="utf-8", errors="replace") as f:
                    extra += f"\n--- {lf} ---\n{f.read()[-400:]}"
        if sys.platform != "win32":
            ps = subprocess.run(["ps", "-eo", "pid,ppid,stat,args"], capture_output=True, text=True)
            lines = [ln for ln in ps.stdout.splitlines() if "simpler" in ln or "mock_llama" in ln]
            extra += "\n--- ps ---\n" + "\n".join(lines[-8:])
        raise AssertionError(
            f"CLI timed out: {args}\nSTDOUT: {e.stdout!r}\nSTDERR: {e.stderr!r}{extra}"
        ) from None
    if check and res.returncode != 0:
        raise AssertionError(
            f"CLI failed ({res.returncode}): {args}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return res


def http_json(port, method, path, payload=None, headers=None):
    data = json.dumps(payload).encode() if payload is not None else None
    req_headers = dict(headers or {})
    if data is not None:
        req_headers["Content-Type"] = "application/json"
    req = urllib.request.Request(
        f"http://127.0.0.1:{port}{path}",
        data=data,
        method=method,
        headers=req_headers,
    )
    try:
        with urllib.request.urlopen(req, timeout=15) as r:
            return r.status, json.loads(r.read().decode())
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read().decode())


def http_raw(port, method, path, headers=None):
    req = urllib.request.Request(
        f"http://127.0.0.1:{port}{path}",
        method=method,
        headers=headers or {},
    )
    try:
        with urllib.request.urlopen(req, timeout=15) as r:
            return r.status, dict(r.headers.items()), r.read()
    except urllib.error.HTTPError as e:
        return e.code, dict(e.headers.items()), e.read()


def main():
    bin_path = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./simpler")
    mock_py = os.path.abspath(os.path.join(os.path.dirname(__file__), "mock_llama_server.py"))
    if sys.platform != "win32":
        os.chmod(mock_py, 0o755)

    with tempfile.TemporaryDirectory(prefix="simpler_e2e_") as tmp:
        if sys.platform == "win32":
            mock_backend = os.path.join(tmp, "mock_llama_server.cmd")
            with open(mock_backend, "w", encoding="utf-8", newline="\r\n") as wf:
                wf.write(f'@echo off\r\n"{sys.executable}" "{mock_py}" %*\r\n')
        else:
            mock_backend = mock_py
        home = os.path.join(tmp, "home")
        serve_dir = os.path.join(tmp, "hf")
        os.makedirs(serve_dir)
        gguf_src = os.path.join(serve_dir, "demo-qwen-Q4_K_M.gguf")
        write_gguf(gguf_src)
        with open(gguf_src, "rb") as gf:
            digest = hashlib.sha256(gf.read()).hexdigest()

        # Start local HTTP server pretending to host a GGUF file.
        hf_port = free_port()

        class QuietHandler(http.server.SimpleHTTPRequestHandler):
            def __init__(self, *a, **kw):
                super().__init__(*a, directory=serve_dir, **kw)

            def log_message(self, *a):
                pass

        hf_srv = http.server.ThreadingHTTPServer(("127.0.0.1", hf_port), QuietHandler)
        threading.Thread(target=hf_srv.serve_forever, daemon=True).start()

        port = free_port()
        env = os.environ.copy()
        env["SIMPLER_HOME"] = home
        env["SIMPLER_BACKEND"] = mock_backend
        env["SIMPLER_PORT"] = str(port)
        env["SIMPLER_HOST"] = "127.0.0.1"

        try:
            # 1. Version, info, aliases.
            assert "simpler 0.2.0" in run_cli(bin_path, ["--version"], env).stdout
            help_text = run_cli(bin_path, ["--help"], env).stdout
            assert "app [model]" in help_text and "agent [model]" in help_text
            info = json.loads(run_cli(bin_path, ["info", "--json"], env).stdout)
            assert info["hardware"]["ram_total_bytes"] > 0
            assert "llama3.2:3b" in run_cli(bin_path, ["aliases"], env).stdout

            # 2. Pull over HTTP with SHA-256 verification + manifest check.
            url = f"http://127.0.0.1:{hf_port}/demo-qwen-Q4_K_M.gguf"
            bad = run_cli(bin_path, ["pull", url, "--name", "demo", "--sha256", "0" * 64, "-q"], env, check=False)
            assert bad.returncode != 0 and "SHA-256 mismatch" in bad.stderr

            out = run_cli(bin_path, ["pull", url, "--name", "demo", "--sha256", digest, "-q"], env).stdout
            assert "Pulled demo" in out
            listed = json.loads(run_cli(bin_path, ["list", "--json"], env).stdout)
            assert len(listed) == 1 and listed[0]["name"] == "demo"
            assert listed[0]["architecture"] == "qwen2"

            # 3. Dry-run optimizer `simpler plan`.
            plan_out = json.loads(
                run_cli(bin_path, ["plan", "demo", "--max-ram", "1GB", "--kv-cache", "q8_0", "--json"], env).stdout
            )
            assert plan_out["plan"]["ok"] is True
            assert plan_out["plan"]["kv_cache_k"] == "q8_0"
            assert plan_out["plan"]["flash_attn"] == "on"
            assert plan_out["plan"]["sampling"]["family"] == "qwen2.5"

            # 4. Strict RAM refusal when cap is tiny (10 MB < 96 MB overhead).
            tiny = run_cli(bin_path, ["plan", "demo", "--max-ram", "10MB"], env, check=False)
            assert tiny.returncode != 0 and "CANNOT FIT" in tiny.stdout

            # 5. One-shot `simpler run` auto-starts daemon, loads model, streams response.
            run_res = run_cli(
                bin_path,
                ["run", "demo", "--max-ram", "1GB", "--kv-cache", "q8_0", "--keep-alive", "3s", "hello world"],
                env,
            )
            assert "echo:hello world (temp=0.7)" in run_res.stdout, run_res.stdout
            assert "Ready: demo" in run_res.stderr

            # 5b. Agent applies a proposed unified diff only after an explicit approval.
            project = os.path.join(tmp, "agent-project")
            os.makedirs(project)
            with open(os.path.join(project, "hello.txt"), "w", encoding="utf-8") as f:
                f.write("old\n")
            subprocess.run(["git", "init", "-q"], cwd=project, check=True)
            agent = subprocess.run(
                [os.path.abspath(bin_path), "agent", "demo"], cwd=project, env=env,
                input="agent patch test\ny\n/bye\n", capture_output=True, text=True,
                encoding="utf-8", errors="replace", timeout=40,
            )
            assert agent.returncode == 0, agent.stdout + agent.stderr
            with open(os.path.join(project, "hello.txt"), encoding="utf-8") as f:
                assert f.read() == "new\n", agent.stdout + agent.stderr
            backups = [n for n in os.listdir(project) if n.startswith("hello.txt.simpler-backup-")]
            assert len(backups) == 1

            # 6. `simpler ps` shows active model + OpenAI `/v1/models` lists it.
            ps = json.loads(run_cli(bin_path, ["ps", "--json"], env).stdout)
            assert len(ps["models"]) == 1 and ps["models"][0]["name"] == "demo"
            assert ps["models"][0]["plan"]["kv_cache_k"] == "q8_0"

            st, models = http_json(port, "GET", "/v1/models")
            assert st == 200 and models["data"][0]["id"] == "demo"
            st, model_detail = http_json(port, "GET", "/v1/models/demo")
            assert st == 200 and model_detail["id"] == "demo"
            st, version = http_json(port, "GET", "/api/version")
            assert st == 200 and version["version"] == "0.2.0"
            st, pc_status = http_json(port, "GET", "/api/pc/status")
            assert st == 200 and isinstance(pc_status, dict)

            # 7. Non-streaming OpenAI chat completion + caller temperature override + Simpler key stripping.
            st, comp = http_json(
                port,
                "POST",
                "/v1/chat/completions",
                {
                    "model": "demo",
                    "messages": [{"role": "user", "content": "ping"}],
                    "temperature": 0.2,
                    "keep_alive": "2s",
                },
            )
            assert st == 200
            assert comp["choices"][0]["message"]["content"] == "echo:ping (temp=0.2)"
            assert "keep_alive" not in comp["received_request"]
            assert "--cache-type-k" in comp["launch_args"]
            assert "q8_0" in comp["launch_args"]
            assert "--jinja" in comp["launch_args"]
            assert "--no-webui" in comp["launch_args"]

            # 8. Streaming OpenAI chat completion via SSE.
            req = urllib.request.Request(
                f"http://127.0.0.1:{port}/v1/chat/completions",
                data=json.dumps({
                    "model": "demo",
                    "messages": [{"role": "user", "content": "stream-me"}],
                    "stream": True,
                }).encode(),
                method="POST",
                headers={"Content-Type": "application/json"},
            )
            chunks = []
            with urllib.request.urlopen(req, timeout=15) as r:
                assert r.status == 200
                assert "text/event-stream" in r.headers.get("Content-Type", "")
                for raw_line in r:
                    line = raw_line.decode().strip()
                    if line.startswith("data:") and line != "data: [DONE]":
                        ev = json.loads(line[5:].strip())
                        c = ev["choices"][0]["delta"].get("content")
                        if c:
                            chunks.append(c)
            assert len(chunks) >= 2
            assert "".join(chunks) == "echo:stream-me (temp=0.7)"

            # 9. Missing model returns OpenAI-style 404.
            st, err_body = http_json(
                port, "POST", "/v1/chat/completions",
                {"model": "does-not-exist", "messages": [{"role": "user", "content": "hi"}]},
            )
            assert st == 404 and "error" in err_body

            # 10. Auto-unload after 2s idle keep-alive.
            time.sleep(3.5)
            ps_after = json.loads(run_cli(bin_path, ["ps", "--json"], env).stdout)
            assert len(ps_after["models"]) == 0, f"expected auto-unload, got {ps_after}"

            # 11. Explicit load + idempotent reload check (same PID) + manual `simpler stop`.
            st, ld1 = http_json(port, "POST", "/api/load", {"model": "demo", "max_ram": "1GB", "keep_alive": "5m"})
            assert st == 200
            pid1 = ld1["model"]["pid"]
            st, ld2 = http_json(port, "POST", "/api/load", {"model": "demo", "max_ram": "1GB", "keep_alive": "5m"})
            assert st == 200 and ld2["model"]["pid"] == pid1, "expected warm model reuse without respawn"
            stop_out = run_cli(bin_path, ["stop"], env).stdout
            assert "Unloaded demo" in stop_out
            st, _ = http_json(port, "POST", "/api/load", {"model": "demo", "max_ram": "1GB", "keep_alive": "5m"})
            assert st == 200

            # 12. Web Studio HTML content negotiation + embedded assets.
            st, hdrs, body = http_raw(port, "GET", "/", {"Accept": "text/html,application/xhtml+xml"})
            assert st == 200 and "text/html" in hdrs.get("Content-Type", "") and b"Simpler AI" in body
            st, hdrs, body = http_raw(port, "GET", "/", {"Accept": "application/json"})
            assert st == 200 and "application/json" in hdrs.get("Content-Type", "") and b'"ok"' in body
            for asset_path, mime in [
                ("/ui", "text/html"),
                ("/assets/app.css", "text/css"),
                ("/assets/app.js", "application/javascript"),
                ("/favicon.svg", "image/svg+xml"),
            ]:
                st, hdrs, abody = http_raw(port, "GET", asset_path)
                assert st == 200 and mime in hdrs.get("Content-Type", "") and len(abody) > 50

            # 13. /api/aliases, /api/plan, /api/logs, and `simpler logs`.
            st, aliases = http_json(port, "GET", "/api/aliases")
            assert st == 200 and any(a["name"] == "llama3.2:3b" for a in aliases["aliases"])

            st, plan_api = http_json(port, "POST", "/api/plan", {"model": "demo", "options": {"max_ram": "1GB", "kv_cache": "q4_0"}})
            assert st == 200 and plan_api["plan"]["ok"] is True and plan_api["plan"]["kv_cache_k"] == "q4_0"

            st, plan_fail = http_json(port, "POST", "/api/plan", {"model": "demo", "options": {"max_ram": "10MB"}})
            assert st == 200 and plan_fail["plan"]["ok"] is False

            st, logs = http_json(port, "GET", "/api/logs?lines=20")
            assert st == 200 and "logs" in logs
            run_cli(bin_path, ["logs", "-n", "10"], env)

            # 14. `simpler ui --no-open` prints Web Studio URL.
            ui_out = run_cli(bin_path, ["ui", "--no-open"], env).stdout
            assert f"http://127.0.0.1:{port}/ui" in ui_out

            # 15. Async POST /api/pull + GET /api/pull polling + POST /api/rm (unloading active model).
            st, _ = http_json(port, "POST", "/api/pull", {"spec": url, "name": "demo:v2", "sha256": digest})
            assert st == 202
            for _ in range(40):
                st, pst = http_json(port, "GET", "/api/pull")
                assert st == 200
                if pst["status"] in ("done", "error"):
                    break
                time.sleep(0.1)
            assert pst["status"] == "done" and pst["name"] == "demo:v2", pst

            # DELETE with URL-encoded colon.
            st, _, _ = http_raw(port, "DELETE", "/api/models/demo%3Av2")
            assert st == 200

            # POST /api/rm on currently active model stops & deletes it cleanly.
            st, rm_res = http_json(port, "POST", "/api/rm", {"model": "demo"})
            assert st == 200 and rm_res["status"] == "removed"
            assert json.loads(run_cli(bin_path, ["list", "--json"], env).stdout) == []
            assert json.loads(run_cli(bin_path, ["ps", "--json"], env).stdout)["models"] == []

            # 16. Stop daemon and verify --no-webui disables Web Studio.
            run_cli(bin_path, ["stop", "--daemon"], env)
            for _ in range(30):
                try:
                    http_json(port, "GET", "/health")
                    time.sleep(0.1)
                except Exception:
                    break
            time.sleep(0.2)

            env_noweb = env.copy()
            noweb_port = free_port()
            env_noweb["SIMPLER_PORT"] = str(noweb_port)
            env_noweb["SIMPLER_API_KEY"] = "integration-test-key"
            proc = subprocess.Popen(
                [bin_path, "serve", "--host", "127.0.0.1", "--port", str(noweb_port), "--no-webui"],
                env=env_noweb,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            try:
                for _ in range(30):
                    try:
                        st, _ = http_json(noweb_port, "GET", "/health")
                        if st == 200:
                            break
                    except Exception:
                        time.sleep(0.1)
                st, health = http_json(noweb_port, "GET", "/health")
                assert st == 200 and health["auth_required"] is True
                st, unauth = http_json(noweb_port, "GET", "/api/version")
                assert st == 401 and "authentication" in unauth["error"]["type"]
                st, version = http_json(noweb_port, "GET", "/api/version", headers={"X-API-Key": "integration-test-key"})
                assert st == 200 and version["version"] == "0.2.0"
                st, hdrs, _ = http_raw(noweb_port, "GET", "/", {"Accept": "text/html"})
                assert st == 200 and "application/json" in hdrs.get("Content-Type", "")
                st, _, _ = http_raw(noweb_port, "GET", "/ui")
                assert st == 404
            finally:
                try:
                    http_json(noweb_port, "POST", "/api/shutdown", {}, headers={"Authorization": "Bearer integration-test-key"})
                except Exception:
                    pass
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.terminate()
                    proc.wait(timeout=5)

            print("E2E tests: all 16 scenarios passed.")
        finally:
            subprocess.run([bin_path, "stop", "--daemon"], env=env, capture_output=True)
            hf_srv.shutdown()


if __name__ == "__main__":
    main()
