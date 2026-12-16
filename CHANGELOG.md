# Changelog

All notable changes to **Simpler AI** are documented here.

## [0.2.0] - 2026-12-16

### Added
- Optional Bearer / `X-API-Key` authentication for API routes, masked API-key reporting, runtime configuration updates, version/model-detail endpoints, daemon/backend log selection, and OpenAI-compatible embeddings.
- External OpenAI-compatible providers stored locally in `~/.simpler-ai/providers.json`; keys are masked in responses and never placed in curl arguments. Requests support non-streaming JSON and streaming SSE through `api:<provider>/<model>` model IDs.
- Cross-platform PC-control API for status, launch, volume, processes, files, clipboard, screenshots, power, and command execution. Privileged actions require explicit confirmation, controls can be disabled, and controller endpoints are loopback-restricted.
- Async one-click llama.cpp backend installation endpoint, mock embeddings and PC-action demo responses, API-key session prompt, and refined reduced-motion-aware visual styling.
- Native Windows desktop coding-agent window and terminal agent workflows. Agent tools include project listing/reading/search, Git status/diff, approval-gated unified patches and shell commands, PC status, and target opening. Patch changes are prechecked and existing files receive timestamped safety backups.

### Security
- API-key-protected server routes remain optional for backward compatibility. Health and static Web Studio delivery remain available without a key.
- PC control, provider management, configuration writes, and backend installation are localhost-only; power, process termination, and command execution require explicit confirmation.

## [0.1.1] - 2026-12-16

### Fixed
- **Windows double-click launch:** Double-clicking `simpler.exe` from Explorer (or a browser download bar) previously printed CLI usage and exited immediately, making the console window flash and close. When launched in its own console with no arguments, `simpler.exe` now starts the server, opens the embedded **Web Studio** (`http://127.0.0.1:11434/ui`) in your default browser, and stays open until you press `Ctrl+C` or close the window (running `simpler.exe` from PowerShell/`cmd` with no arguments still prints usage and exits immediately).
- **Windows console shutdown & crash reporting:** Added `SetConsoleCtrlHandler` for clean shutdown when closing the window (`X`), clear port-in-use guidance (e.g. if Ollama is already using port `11434`), a top-level exception handler + Win32 `SetUnhandledExceptionFilter` that logs fatal crashes to `%USERPROFILE%\.simpler-ai\crash.log`, and an `Enter`-to-close pause on errors when launched outside a terminal.
- **Windows compatibility & static linking:** Compiled `simpler.exe` with baseline `-march=x86-64 -mtune=generic` (works on older CPUs without AVX/AVX2) and explicit static `libgcc`/`libstdc++`/`libwinpthread` linking, dropped the mutually exclusive `CREATE_NO_WINDOW` flag alongside `DETACHED_PROCESS`, checked `/health` JSON body in `daemon_alive`, updated the Windows `simpler info` backend hint to `.\install-backend.ps1`, and added `scripts/check_pe.py` plus a stock-`PATH` smoke test in CI and Release workflows.

## [0.1.0] - 2026-12-16

### Added
- Single-binary zero-dependency C++17 CLI and HTTP daemon supervising an isolated `llama-server` process group.
- Built-in, offline-safe **Web Studio** (`/` in browsers and `/ui`, embedded directly into `.rodata`, disable via `--no-webui` or `server.webui: false`) featuring:
  - Streaming Markdown chat with fenced code copy, GFM tables, collapsible `<think>` reasoning blocks, saved local conversations, and live inference controls drawer.
  - Model manager with async resumable Hugging Face pulls, progress indicator, installed models table, and searchable verified alias catalog.
  - Interactive RAM & context optimizer with stacked memory allocation breakdown, hardware telemetry, live backend logs viewer, and one-click CLI command copy.
  - Dark and light themes, responsive mobile layout, and pinned live RAM/expiry telemetry card.
- Native GGUF v2/v3 header reader with zero-allocation skipping of tokenizer vocabulary arrays and exact `ggml` KV-cache sizing (`f16`, `q8_0`, `q4_0`, etc.).
- Smart Memory Manager (`simpler plan` and automatic load planning) covering CPU, discrete GPU (NVIDIA/AMD), and Apple Silicon unified memory, plus Linux cgroup v1/v2 detection.
- Automatic model-family sampling presets (Llama 3, Qwen 2.5/3, DeepSeek-R1, Gemma, Phi-3/4, Mistral, SmolLM2) and `--jinja` / fallback chat template selection.
- 1-second background watchdog for idle auto-unload (`--keep-alive`, default `5m`) and live RSS enforcement (`--strict-ram`, default enabled; opt-in `--allow-mmap-overflow`).
- CLI commands: `run`, `serve`, `ui`, `pull`, `list`, `ps`, `stop`, `rm`, `plan`, `logs`, `info`, `aliases`, with TTY-aware color styling (`NO_COLOR` compliant) and RAM meters.
- OpenAI-compatible and control REST API (`/v1/chat/completions`, `/v1/completions`, `/v1/models`, `/health`, `/api/models`, `/api/aliases`, `/api/ps`, `/api/system`, `/api/plan`, `/api/pull`, `/api/rm`, `/api/logs`, `/api/load`, `/api/stop`, `/api/shutdown`).
- YAML configuration (`~/.simpler-ai/config.yaml`) and `SIMPLER_*` environment variable overrides.
- Native **Windows 10/11** support (`simpler.exe`, statically linked PE32+ x64 binary with Win32/Winsock2/Job Object supervision and no extra runtime DLLs) plus `scripts/install-backend.ps1` (CPU and `-Vulkan`).
- Unit tests, end-to-end integration tests with a mock `llama-server`, ASan/UBSan support, and GitHub Actions CI & Release workflows (Windows, Linux, and macOS).
