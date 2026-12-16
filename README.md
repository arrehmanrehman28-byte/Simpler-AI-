# Simpler AI

A fast, ultra-lightweight, open-source local LLM runner (inspired by Ollama) focused on **peak out-of-the-box model quality** and **strict, user-controlled RAM/VRAM limits**.

## Why Simpler AI?

- **Minimal footprint:** Single compiled C++17 binary (**704 KB** stripped on Linux x86_64, including the embedded Web Studio), **~1.9 MiB** idle daemon RAM (`VmRSS: 1944 kB`), **~1.9 ms** median CLI startup, and zero third-party runtime dependencies.
- **Built-in Web Studio:** Clean, offline-safe single-page studio embedded straight into `.rodata` (104 KB raw, zero Node/npm runtime, zero CDN calls). Open at `http://127.0.0.1:11434/` (or `/ui`) via `simpler ui` for streaming Markdown chat (GFM tables, code copy, collapsible `<think>` blocks, saved local conversations, live controls drawer), interactive RAM/context planning, async Hugging Face pulls with a searchable alias catalog, backend logs, dark/light themes, and a pinned live RAM/expiry telemetry card. Disable with `--no-webui` or `server.webui: false`.
- **Strict RAM control:** Cap RAM (`--max-ram 6GB`) and VRAM (`--max-vram 8GB`), load weights with `mmap` (never `mlock`ed unless asked), monitor live RSS with a watchdog, and automatically unload idle models after 5 minutes (configurable via `--keep-alive`).
- **Peak intelligence inside your budget:** Reads the real GGUF v2/v3 header in <1 ms (zero weights loaded) to calculate exact KV-cache memory per token, maximize `n_ctx` and GPU layer offload (`n_gpu_layers`), auto-select KV-cache quantization (`f16` → `q8_0` → `q4_0`) with Flash Attention when tight, enable embedded Jinja chat templates (`--jinja`), and apply model-family sampling defaults (Llama 3, Qwen 2.5/3, DeepSeek-R1, Gemma, Phi, Mistral, SmolLM2).
- **Simple UX + OpenAI-compatible API:** Clean, ANSI-polished CLI (`NO_COLOR` & TTY aware: `simpler app`/`agent`, `run`, `ui`, `pull`, `list`, `ps`, `stop`, `plan`, `logs`) plus `http://127.0.0.1:11434/v1/chat/completions` (streaming SSE and non-streaming JSON). The standalone `app`/`agent` terminal workspace can propose project file reads/writes, reviewable unified-diff patches, directory listings, literal search, Git status/diff inspection, shell commands, and PC status/open actions; each proposed tool call requires interactive approval, write previews show the existing and proposed contents, and overwritten files receive a timestamped backup. Project file tools are confined to the current working directory.

## Architecture

```
simpler CLI (run / ui / ps / logs / ...)   Browser (http://127.0.0.1:11434/ui)
   │ HTTP/1.1 (auto-starts daemon)            │ embedded .rodata (web/*)
   └──────────────────┬───────────────────────┘
                      ▼
simpler serve (ApiServer + HttpServer, ~1.9 MiB idle RSS, 704 KB binary)
   ├── WebAssets       ──► scripts/embed_web.py packs web/* into build/web_assets.cpp
   ├── ModelRegistry   ──► ~/.simpler-ai/models/ (GGUF files + atomic manifest.json)
   │                       Resumable downloads via curl (HF_TOKEN piped over stdin)
   ├── Optimizer       ──► GGUF v2/v3 header reader + Hardware probe (RAM, cgroup, GPU)
   │                       Jointly solves (kv_cache, flash_attn, n_gpu_layers, n_ctx)
   └── Engine          ──► Supervises 1 isolated `llama-server` process group on 127.0.0.1:0
                           1s watchdog: idle auto-unload + live RSS enforcement
```

**Why C++17 + `llama-server`?**
- Lowest possible idle overhead and instant startup—no Go GC runtime, Python interpreter, or Node/Electron bundle.
- Isolating inference in a child `llama-server` process means unloading an idle model immediately returns **100%** of its RSS, `mmap` mappings, and CUDA/Metal/ROCm VRAM contexts to the OS, and a backend crash never kills the daemon.
- Upgrading `llama.cpp` requires replacing only `llama-server`, not recompiling Simpler AI.

**Platform support:** Native Linux, macOS, and Windows 10/11 (`simpler.exe`, statically linked with no extra runtime DLLs). Requires `curl` on `PATH` for remote `simpler pull` (preinstalled on Windows 10/11, macOS, and most Linux distros).

## Installation

### 1. Download a prebuilt release (recommended)

Grab the latest standalone binary directly from **[GitHub Releases](https://github.com/arrehmanrehman28-byte/Simpler-AI-/releases/latest)** (no compiler or extra runtime DLLs required):

- **Windows (x64):** Download `simpler.exe` (`simpler.exe app` opens the native Windows desktop coding agent with confirmation dialogs for file/shell tools; `simpler.exe agent` starts the terminal agent; `simpler.exe ui` opens the optional Web Studio) and `install-backend.ps1` — verify with `SHA256SUMS.txt`.
- **Linux (x64):** Download `simpler-linux-x86_64`, then `chmod +x simpler-linux-x86_64 && mv simpler-linux-x86_64 ~/.local/bin/simpler`.
- **macOS (Apple Silicon):** Download `simpler-macos-arm64`, then `chmod +x simpler-macos-arm64 && mv simpler-macos-arm64 /usr/local/bin/simpler`.

Or build from source (requires a C++17 compiler `g++`/`clang++`, `make`, and `python3` for build-time asset embedding and E2E tests — no external libraries or Node.js required):

```bash
git clone https://github.com/arrehmanrehman28-byte/Simpler-AI-.git
cd Simpler-AI-
make
sudo make install   # installs to /usr/local/bin/simpler (or set PREFIX=~/.local)

# Or cross-compile standalone Windows x64 binary (simpler.exe) from Linux/macOS:
make windows                                               # uses x86_64-w64-mingw32-g++
make windows WIN_CXX="zig c++ -target x86_64-windows-gnu"  # or using Zig
```

### 2. Install the `llama-server` backend

```bash
# Windows (PowerShell — downloads latest ggml-org/llama.cpp into %USERPROFILE%\.simpler-ai\bin)
.\scripts\install-backend.ps1          # CPU
.\scripts\install-backend.ps1 -Vulkan  # Vulkan GPU

# macOS (Homebrew)
brew install llama.cpp

# Linux (downloads latest prebuilt ggml-org/llama.cpp into ~/.simpler-ai/bin)
./scripts/install-backend.sh          # CPU
./scripts/install-backend.sh --vulkan # Vulkan GPU
./scripts/install-backend.sh --rocm   # AMD ROCm
```

Or build `llama-server` from source with CUDA (`-DGGML_CUDA=ON`) and point `SIMPLER_BACKEND=/path/to/llama-server` or place it in `~/.simpler-ai/bin/`.

## Quickstart

```bash
# Inspect detected hardware (CPU cores, RAM/cgroup limit, GPU VRAM, backend)
simpler info

# Browse verified Hugging Face short aliases
simpler aliases

# Pull a model (alias, hf:<org>/<repo>[:quant], direct HF URL, or local .gguf)
simpler pull llama3.2:3b

# Dry-run the Smart Memory Manager before loading
simpler plan llama3.2:3b --max-ram 6GB

# Open the native desktop app on Windows (Linux/macOS use the terminal workspace)
simpler app

# Coding-agent terminal workspace with approval-gated project and shell tools
simpler agent

# Chat interactively (auto-starts daemon, unloads after 5m idle)
simpler run llama3.2:3b --max-ram 6GB

# One-shot prompt with explicit KV-cache quantization and 2m timeout
simpler run llama3.2:3b --max-ram 4GB --kv-cache q8_0 --keep-alive 2m "Explain mmap in two sentences."

# Pull any GGUF directly from Hugging Face (set HF_TOKEN for gated repos)
simpler pull hf:bartowski/Qwen_Qwen3-4B-GGUF:Q4_K_M --name qwen3

# Inspect running model, RSS, budget, and unload timer
simpler ps

# Open the built-in Web Studio in your browser (auto-starts daemon)
simpler ui

# View recent llama-server backend logs (or --daemon for daemon logs)
simpler logs -n 50

# Unload active model (or stop the background daemon too)
simpler stop
simpler stop --daemon
```

## OpenAI-Compatible REST API

Start in the foreground (or let `simpler run` spawn it automatically):

```bash
simpler serve --host 127.0.0.1 --port 11434 --max-ram 6GB --keep-alive 5m
# Headless API-only mode:
simpler serve --no-webui
```

```bash
curl http://127.0.0.1:11434/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{
    "model": "llama3.2:3b",
    "stream": true,
    "messages": [
      {"role": "system", "content": "Be concise."},
      {"role": "user", "content": "Why does KV-cache quantization save RAM?"}
    ]
  }'
```

Works directly with the official OpenAI SDKs (`base_url="http://127.0.0.1:11434/v1"`, any dummy `api_key`).

### Endpoints

| Method | Path | Description |
| --- | --- | --- |
| `GET` | `/` | Web Studio HTML when `Accept: text/html` and `webui: true`; otherwise JSON health |
| `GET` | `/ui` | Built-in Web Studio (404 when `--no-webui`) |
| `GET` | `/health` | Daemon status, version, PID, active model |
| `GET` | `/v1/models` | OpenAI-compatible list of local models |
| `POST` | `/v1/chat/completions` | Chat completions (`stream: true` SSE or JSON) |
| `POST` | `/v1/completions` | Legacy text completions |
| `GET` | `/api/models` | Detailed local manifest entries |
| `GET` | `/api/aliases` | Curated and custom Hugging Face model aliases |
| `GET` | `/api/ps` | Active model PID, live RSS, plan, idle/expiry timers |
| `POST` | `/api/plan` | Dry-run RAM/VRAM/context optimizer (`{"model","options"}`) |
| `POST` | `/api/pull` | Start async background model pull (`202 Accepted`, `409` if busy) |
| `GET` | `/api/pull` | Poll active/last pull status, downloaded bytes, and elapsed time |
| `POST` | `/api/rm` | Unload (if active) and delete a local model |
| `DELETE` | `/api/models/<name>` | Delete a local model (URL-encode `:` as `%3A`) |
| `GET` | `/api/logs?lines=100` | Tail of `llama-server.log` (capped at 500 lines) |
| `POST` | `/api/load` | Explicitly load a model with optional `options` overrides |
| `POST` | `/api/stop` | Unload the active model |
| `POST` | `/api/shutdown` | Unload model and stop daemon |
| `GET` | `/api/system` | Hardware probe + effective configuration |

## Configuration

Copy [`config.example.yaml`](config.example.yaml) to `~/.simpler-ai/config.yaml` (or pass `--config` / `SIMPLER_CONFIG`). Precedence: **CLI flags > environment variables > `config.yaml` > defaults**.

Key environment variables: `SIMPLER_HOME`, `SIMPLER_HOST`, `SIMPLER_PORT`, `SIMPLER_WEBUI`, `SIMPLER_BACKEND`, `SIMPLER_MAX_RAM`, `SIMPLER_MAX_VRAM`, `SIMPLER_KEEP_ALIVE`, `SIMPLER_STRICT_RAM`, `SIMPLER_KV_CACHE`, `SIMPLER_KV_CACHE_K`, `SIMPLER_KV_CACHE_V`, `SIMPLER_FLASH_ATTN`, `SIMPLER_CTX_SIZE`, `SIMPLER_GPU_LAYERS`, `SIMPLER_THREADS`, `SIMPLER_MMAP`, `SIMPLER_MLOCK`, `SIMPLER_MODELS_DIR`, `SIMPLER_CONFIG`, `HF_TOKEN`.

### How RAM & Context Optimization Works

1. **Exact GGUF inspection:** Reads `block_count`, `attention.head_count_kv` (scalar or per-layer array), `key_length`, `value_length`, `context_length`, `embedding_length`, and `tokenizer.chat_template`.
2. **Exact `ggml` KV-cache sizing:** Uses real block ratios (`f16` = 2.0 B/elem, `q8_0` = 34/32 = 1.0625 B/elem, `q4_0` = 18/32 = 0.5625 B/elem) plus compute scratchpad and runtime overhead.
3. **GPU placement:** On discrete GPUs, locks in the highest `n_gpu_layers` achievable at baseline context (up to 4096) so speed isn't sacrificed by spilling layers to CPU, then maximizes `n_ctx`. On Apple Silicon unified memory, RAM and VRAM share one pool without double-counting.
4. **Quality-first KV quantization (`auto`):** Keeps lossless `f16` when it reaches 8K context at peak GPU offload; steps down to `q8_0` (then `q4_0`) with `--flash-attn on` only when memory is tight.
5. **Strict guardrails:** Refuses loads that exceed `--max-ram` by default (pass `--allow-mmap-overflow` to permit `mmap` demand-paging from SSD). Uses a live RSS watchdog rather than `RLIMIT_AS` so `mmap` mappings of large GGUF files are never prematurely killed.

## Development & Tests

```bash
make test   # builds & runs C++ unit tests + Python E2E tests (with mock llama-server)
make asan   # runs tests under AddressSanitizer + UndefinedBehaviorSanitizer
make clean
```

## License

Apache License 2.0 — see [LICENSE](LICENSE).
