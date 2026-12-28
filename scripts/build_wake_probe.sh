#!/bin/sh
# Host cross-build of the isolated vendor wake probe (WSL Ubuntu).
set -e
ROOT=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
cd "$ROOT"
ZIG=${ZIG:-zig}
export ZIG_GLOBAL_CACHE_DIR="$ROOT/.zig_cache"
export ZIG_LOCAL_CACHE_DIR="$ROOT/.zig_cache"
mkdir -p build
"$ZIG" c++ -target aarch64-linux-gnu.2.23 -std=c++17 -O2 -I src \
  tools/wake_probe.cpp src/wake_vendor.cpp src/wake_words.cpp src/alsa_io.cpp \
  -o build/wake_probe -lm -ldl -pthread
ls -l build/wake_probe
