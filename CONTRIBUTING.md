# Contributing to Simpler AI

Thanks for helping keep Simpler AI fast, minimal, and rock-solid.

## Design Principles

1. **Zero bloat:** No external C++ library dependencies, no Node/npm build pipeline, and no external CDN requests inside the Web Studio. Keep idle daemon RSS around a few megabytes.
2. **Safety first:** Never execute user-controlled strings through a shell (`fork`/`execvp` only), never leak `HF_TOKEN` into `argv`, use atomic writes for `manifest.json`, and keep `mmap` weight loading safe (avoid `RLIMIT_AS`).
3. **Strict memory honesty:** Base context and layer calculations on real GGUF v2/v3 metadata and exact `ggml` block sizes rather than optimistic guesses.

## Local Development

```bash
# Build release binary (auto-embeds web/ into build/web_assets.cpp)
make -j

# Run C++ unit tests + Python E2E integration tests
make test

# Run the full suite under AddressSanitizer + UndefinedBehaviorSanitizer
make asan

# Check Web Studio JS syntax (if Node.js is installed)
node --check web/app.js
```

### Editing the Web Studio

Source files live in `web/` (`index.html`, `app.css`, `app.js`, `favicon.svg`). Running `make` invokes `scripts/embed_web.py` to compile them into `.rodata` inside the single `simpler` binary so it runs from any directory.

- Use **relative URLs** (`/api/...`, `/v1/...`) so reverse proxies work cleanly.
- Escape all untrusted text before inserting into HTML.
- Keep both dark and light themes legible via the CSS custom properties in `web/app.css`.

### Adding Model Aliases

Curated aliases live in `builtin_aliases()` in `src/registry.cpp`. Please verify the exact Hugging Face repository and GGUF filename (prefer `Q4_K_M` single-file weights) and run `make test` before opening a pull request.
