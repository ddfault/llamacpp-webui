#!/usr/bin/env bash
# Build the Linux standalone webui proxy (llama-webui).
#
# No CUDA. No GPU. No libcurl. No OpenSSL. It is pure HTTP, so it only needs a
# C++ compiler and the Python that ships with Ubuntu. On Ubuntu 24.04:
#
#     sudo apt-get install -y build-essential python3 curl tar
#     ./build.sh
#
# The UI dist is downloaded from the official ggml llama.cpp GitHub release for the
# chosen tag (llama-<tag>-ui.tar.gz) and baked into the binary (base64 blob). That
# tarball nests everything under a llama-<tag>/ folder; build.sh flattens it. To pin
# a different release use UI_TAG, or to build offline set UI_DIR to a directory that
# already contains index.html at its root:
#
#     UI_TAG=b13714 ./build.sh
#     UI_DIR=/path/to/ui-dist ./build.sh
set -euo pipefail
cd "$(dirname "$0")"

UI_TAG="${UI_TAG:-b13714}"
UI_DIR="${UI_DIR:-ui-dist-${UI_TAG}}"
DIST_URL="https://github.com/ggml-org/llama.cpp/releases/download/${UI_TAG}/llama-${UI_TAG}-ui.tar.gz"

command -v g++     >/dev/null 2>&1 || { echo "error: g++ not found.     sudo apt-get install -y build-essential"; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "error: python3 not found. sudo apt-get install -y python3"; exit 1; }

fetch() {
  if command -v curl >/dev/null 2>&1; then curl -L --fail -o "$1" "$2"
  elif command -v wget >/dev/null 2>&1; then wget -O "$1" "$2"
  else echo "error: need curl or wget to download the UI"; exit 1; fi
}

# 1. Fetch the UI dist if not already present.
if [ ! -f "$UI_DIR/index.html" ]; then
  echo "==> downloading llama-ui ${UI_VERSION} ..."
  tmp="$(mktemp)"
  fetch "$tmp" "$DIST_URL"
  mkdir -p "$UI_DIR"
  tar -xzf "$tmp" -C "$UI_DIR"
  rm -f "$tmp"
  # Some archives nest everything under one folder; normalize so index.html is at the root.
  if [ ! -f "$UI_DIR/index.html" ]; then
    inner="$(find "$UI_DIR" -maxdepth 3 -name index.html -printf '%h\n' | head -n1)"
    if [ -n "$inner" ] && [ "$inner" != "$UI_DIR" ]; then
      shopt -s dotglob
      mv "$inner"/* "$UI_DIR"/ 2>/dev/null || true
      rmdir "$inner" 2>/dev/null || true
    fi
  fi
fi
[ -f "$UI_DIR/index.html" ] || { echo "error: no index.html under $UI_DIR"; exit 1; }

# 2. Generate the embedded-asset source (base64 blob + manifest).
echo "==> generating assets_embed.{h,cpp} from $UI_DIR ..."
python3 gen_assets.py --dist "$UI_DIR" --out . --version "$UI_TAG"

# 3. Compile. Pure glibc + pthreads; no external libraries.
echo "==> compiling ..."
g++ -std=c++17 -O2 -pthread -o llama-webui main.cpp assets_embed.cpp

echo "==> built: $(pwd)/llama-webui"
echo "    run:   ./llama-webui --backend http://127.0.0.1:8080 --port 7860"