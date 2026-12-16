# Changelog

All notable changes to **Simpler AI** are documented here.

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
