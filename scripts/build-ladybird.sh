#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
UPSTREAM="$ROOT/upstream"
BUILD_DIR="$ROOT/build/ladybird-release"
VCPKG_DIR="$ROOT/build/vcpkg"
LADYBIRD_REPO="${LADYBIRD_REPO:-https://github.com/LadybirdBrowser/ladybird.git}"
LADYBIRD_REF="${LADYBIRD_REF:-master}"

if [ ! -d "$UPSTREAM/.git" ]; then
    echo "==> Cloning Ladybird ($LADYBIRD_REF) into $UPSTREAM..."
    git clone --depth 1 --branch "$LADYBIRD_REF" "$LADYBIRD_REPO" "$UPSTREAM"
fi

echo "==> Installing pinned Rust toolchain from rust-toolchain.toml..."
if [ -f "$UPSTREAM/rust-toolchain.toml" ]; then
    TC=$(grep -E '^channel' "$UPSTREAM/rust-toolchain.toml" | head -n1 | cut -d'"' -f2 || true)
    if [ -n "$TC" ]; then
        rustup toolchain install "$TC" --profile minimal
    fi
fi

echo "==> Bootstrapping vcpkg (musl) into $VCPKG_DIR..."
python3 -c "
import pathlib, sys
sys.path.insert(0, '$UPSTREAM/Meta')
from Utils.build_vcpkg import build_vcpkg
build_vcpkg(pathlib.Path('$VCPKG_DIR'))
"

echo "==> Configuring Ladybird (aarch64-alpine-linux-musl, headless, shared libs, JIT=OFF)..."
export CC=clang
export CXX=clang++
export VCPKG_FORCE_SYSTEM_BINARIES=1
export VCPKG_ROOT="$VCPKG_DIR"

cmake -S "$UPSTREAM" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$VCPKG_DIR/scripts/buildsystems/vcpkg.cmake" \
    -DLADYBIRD_VCPKG_TYPE=release \
    -DCMAKE_C_COMPILER=clang \
    -DCMAKE_CXX_COMPILER=clang++ \
    -DLAGOM_USE_LINKER=lld \
    -DBUILD_SHARED_LIBS=ON \
    -DENABLE_JS_JIT=OFF \
    -DENABLE_GUI_TARGETS=OFF \
    -DLADYBIRD_BUILD_QT=OFF \
    -DLADYBIRD_ENABLE_CPPTRACE=OFF \
    -DLADYBIRD_ENABLE_UPDATE_CHECK=OFF \
    -DLADYBIRD_BASELINE_CPU_TARGET=ON \
    -DBUILD_TESTING=OFF \
    -DLADYBIRD_CACHE_DIR="$ROOT/build/ladybird-cache"

echo "==> Building LibWebView, WebContent, RequestServer, ImageDecoder..."
cmake --build "$BUILD_DIR" --target WebContent RequestServer ImageDecoder LibWebView -j"$(nproc)"
