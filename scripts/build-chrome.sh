#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LADYBIRD_BUILD="$ROOT/build/ladybird-release"
SHIM_BUILD="$ROOT/build/shim"

echo "==> Building C FFI shim (libviolet_webview.so)..."
cmake -S "$ROOT/shim" -B "$SHIM_BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_COMPILER=clang++ \
    -DLADYBIRD_SRC="$ROOT/upstream" \
    -DLADYBIRD_BUILD="$LADYBIRD_BUILD"
cmake --build "$SHIM_BUILD" -j"$(nproc)"

echo "==> Building Rust mobile chrome (violet-ladybird)..."
export SHIM_BUILD_DIR="$SHIM_BUILD"
export RUSTFLAGS="-C target-feature=-crt-static"
cd "$ROOT/chrome"
cargo build --release --target aarch64-unknown-linux-musl
