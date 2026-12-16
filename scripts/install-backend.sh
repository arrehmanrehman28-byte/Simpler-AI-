#!/usr/bin/env bash
# Install the llama.cpp `llama-server` inference backend for Simpler AI.
set -euo pipefail

DEST_DIR="${SIMPLER_HOME:-$HOME/.simpler-ai}/bin"
mkdir -p "$DEST_DIR"

echo "Checking for existing llama-server..."
if command -v llama-server >/dev/null 2>&1; then
  echo "Found llama-server at $(command -v llama-server)"
  exit 0
fi

OS="$(uname -s)"
ARCH="$(uname -m)"

if [[ "$OS" == "Darwin" ]]; then
  if command -v brew >/dev/null 2>&1; then
    echo "Installing llama.cpp via Homebrew..."
    brew install llama.cpp
    echo "Installed: $(command -v llama-server)"
    exit 0
  else
    echo "Homebrew not found. Install from https://brew.sh or download a macOS release from:"
    echo "  https://github.com/ggml-org/llama.cpp/releases"
    exit 1
  fi
fi

if [[ "$OS" == "Linux" && "$ARCH" == "x86_64" ]]; then
  echo "Fetching latest ggml-org/llama.cpp release metadata..."
  TAG="$(curl -fsSL https://api.github.com/repos/ggml-org/llama.cpp/releases/latest \
    | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n1)"
  if [[ -z "$TAG" ]]; then
    echo "Failed to resolve latest llama.cpp tag." >&2
    exit 1
  fi
  PATTERN="ubuntu-x64"
  if [[ "${1:-}" == "--vulkan" ]]; then PATTERN="ubuntu-vulkan-x64"; fi
  if [[ "${1:-}" == "--rocm" ]]; then PATTERN="ubuntu-rocm"; fi
  URL="$(curl -fsSL "https://api.github.com/repos/ggml-org/llama.cpp/releases/tags/$TAG" \
    | sed -n 's/.*"browser_download_url"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' \
    | grep -E "${PATTERN}.*\.(tar\.gz|zip)$" | head -n1 || true)"
  if [[ -n "$URL" ]]; then
    TMP="$(mktemp -d)"
    trap 'rm -rf "$TMP"' EXIT
    echo "Downloading $URL..."
    curl -fSL --progress-bar "$URL" -o "$TMP/pkg"
    if [[ "$URL" == *.tar.gz ]]; then
      tar -xzf "$TMP/pkg" -C "$TMP"
    else
      unzip -q "$TMP/pkg" -d "$TMP"
    fi
    BIN="$(find "$TMP" -type f -name 'llama-server' | head -n1)"
    if [[ -n "$BIN" ]]; then
      BIN_DIR="$(dirname "$BIN")"
      cp -a "$BIN_DIR"/* "$DEST_DIR/"
      chmod +x "$DEST_DIR/llama-server"
      echo "Installed llama-server to $DEST_DIR/llama-server"
      exit 0
    fi
  fi
fi

cat <<EOF
Could not auto-install a prebuilt llama-server for ${OS}/${ARCH}.
Build from source or grab a release from https://github.com/ggml-org/llama.cpp/releases:

  git clone --depth 1 https://github.com/ggml-org/llama.cpp
  cmake -S llama.cpp -B llama.cpp/build -DGGML_CUDA=ON   # omit for CPU-only
  cmake --build llama.cpp/build --target llama-server -j
  cp llama.cpp/build/bin/llama-server "$DEST_DIR/"
EOF
exit 1
