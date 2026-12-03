#!/usr/bin/env bash
# Build the C FFI shim (build/shim/libviolet_webview.so) and the Rust mobile
# chrome (build/chrome-target/aarch64-unknown-linux-musl/release/violet-ladybird):
# a dynamically linked, position-independent AArch64 musl executable with
# PT_INTERP /lib/ld-musl-aarch64.so.1 and RUNPATH $ORIGIN/../lib:/apps/NAME/lib.
#
# In the builder container (it needs build/ladybird-release for the shim):
#   VIOLETOS_DIR=<VioletOS checkout> ./scripts/run-docker.sh /workspace/scripts/build-chrome.sh
# On the Mac, a type check of the chrome only (no shim, no link):
#   VIOLETOS_DIR=<VioletOS checkout> ./scripts/build-chrome.sh --check
#
# Environment:
#   VIOLETOS_DIR     VioletOS checkout whose apps/lib/violet the chrome uses
#                    (default /violetos, where run-docker.sh mounts it)
#   VIOLET_APP_NAME  the bundle-push NAME (default ladybird-web; 1-12 of a-z0-9-_)
#   SKIP_SHIM=1      reuse build/shim as it is
#   RUST_TOOLCHAIN   rustup toolchain for cargo (default: rustup's default)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LADYBIRD_BUILD="${LADYBIRD_BUILD:-$ROOT/build/ladybird-release}"
SHIM_BUILD="${SHIM_BUILD:-$ROOT/build/shim}"
TARGET=aarch64-unknown-linux-musl
export VIOLET_APP_NAME="${VIOLET_APP_NAME:-ladybird-web}"
CHECK=0
[ "${1:-}" = "--check" ] && CHECK=1

VIOLETOS_DIR="${VIOLETOS_DIR:-/violetos}"
VIOLET_CRATE="$VIOLETOS_DIR/apps/lib/violet"
if [ ! -f "$VIOLET_CRATE/Cargo.toml" ]; then
    echo "error: $VIOLET_CRATE/Cargo.toml not found; set VIOLETOS_DIR to a VioletOS checkout" >&2
    exit 1
fi
# chrome/Cargo.toml depends on path "violet-sdk": point it at this checkout.
ln -sfn "$VIOLET_CRATE" "$ROOT/chrome/violet-sdk"

# The VioletOS AArch64 apps' CPU flags (tools/build_initfs.py ARCHES["aarch64"]).
RUST_CPU="-C target-cpu=cortex-a53 -C target-feature=-outline-atomics"
C_CPU="-march=armv8-a -mcpu=cortex-a53 -mno-outline-atomics"
CARGO=(cargo)
[ -n "${RUST_TOOLCHAIN:-}" ] && CARGO=(cargo "+$RUST_TOOLCHAIN")

if [ "$CHECK" = 1 ]; then
    if [ "$(uname -s)" = Darwin ]; then
        # VioletOS's own Rust with the musl target, and the NDK's clang for ring's C.
        TC="${VIOLET_RUST_BIN:-$(ls -d "$VIOLETOS_DIR"/build/*/rustup/toolchains/*/lib/rustlib/$TARGET 2>/dev/null | head -1 | sed 's#/lib/rustlib/.*#/bin#')}"
        if [ -z "$TC" ] && [ -d /Users/rose/VioletOS/build/rust-aarch64 ]; then
            TC="$(ls -d /Users/rose/VioletOS/build/rust-aarch64/rustup/toolchains/*/lib/rustlib/$TARGET | head -1 | sed 's#/lib/rustlib/.*#/bin#')"
        fi
        [ -x "$TC/cargo" ] || { echo "error: no Rust toolchain with $TARGET (set VIOLET_RUST_BIN)" >&2; exit 1; }
        NDK_BIN="$(ls -d "${ANDROID_NDK_HOME:-$HOME/Library/Android/sdk/ndk/28.2.13676358}"/toolchains/llvm/prebuilt/*/bin | head -1)"
        export PATH="$TC:$PATH" RUSTC="$TC/rustc"
        export CC_aarch64_unknown_linux_musl="$NDK_BIN/clang" AR_aarch64_unknown_linux_musl="$NDK_BIN/llvm-ar"
        export CFLAGS_aarch64_unknown_linux_musl="--target=aarch64-linux-musl $C_CPU"
        CARGO=("$TC/cargo")
    fi
    cd "$ROOT/chrome"
    CARGO_TARGET_DIR="$ROOT/build/chrome-check" "${CARGO[@]}" check --release --target "$TARGET"
    exit 0
fi

if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != aarch64 ] || [ ! -e /lib/ld-musl-aarch64.so.1 ]; then
    echo "error: link in the AArch64 musl builder (scripts/run-docker.sh), or pass --check" >&2
    exit 1
fi

HARDEN="-Wl,-z,relro -Wl,-z,now -Wl,-z,noexecstack -Wl,-z,text"

# The phone's /lib/ld-musl-aarch64.so.1 is musl at the version VioletOS pins
# (tools/build_python.py MUSL), which can be older than the builder's
# (Alpine edge). Build that libc.so once into build/violet-loader so
# pack-bundle.py can check every symbol the bundle imports exists there.
LOADER_OUT="$ROOT/build/violet-loader/lib/libc.so"
if [ ! -f "$LOADER_OUT" ] && [ "${SKIP_LOADER:-0}" != 1 ]; then
    PIN="$(python3 - "$VIOLETOS_DIR/tools/build_python.py" <<'PY'
import re, sys
m = re.search(r'MUSL\s*=\s*\("([^"]+)",\s*"([^"]+)",\s*"([0-9a-f]{64})"\)', open(sys.argv[1]).read())
print(" ".join(m.groups()) if m else "")
PY
)"
    if [ -z "$PIN" ]; then
        echo "warning: no MUSL pin in $VIOLETOS_DIR/tools/build_python.py; skipping the loader symbol check" >&2
    else
        read -r MUSL_NAME MUSL_URL MUSL_SHA <<<"$PIN"
        echo "==> Building VioletOS's loader ($MUSL_NAME) for the symbol check..."
        WORK="$ROOT/build/violet-loader/work"
        rm -rf "$WORK" && mkdir -p "$WORK"
        curl -fsSL "$MUSL_URL" -o "$WORK/musl.tar.gz"
        echo "$MUSL_SHA  $WORK/musl.tar.gz" | sha256sum -c -
        tar -xzf "$WORK/musl.tar.gz" -C "$WORK"
        (cd "$WORK/$MUSL_NAME" && CC="clang $C_CPU" ./configure --prefix=/ --disable-static >/dev/null \
            && make -j"$(nproc)" lib/libc.so >/dev/null)
        mkdir -p "$(dirname "$LOADER_OUT")"
        cp "$WORK/$MUSL_NAME/lib/libc.so" "$LOADER_OUT"
        rm -rf "$WORK"
    fi
fi

if [ "${SKIP_SHIM:-0}" != 1 ]; then
    echo "==> Building C FFI shim (libviolet_webview.so)..."
    cmake -S "$ROOT/shim" -B "$SHIM_BUILD" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_COMPILER=clang++ \
        -DCMAKE_CXX_FLAGS="$C_CPU" \
        -DCMAKE_SHARED_LINKER_FLAGS="$HARDEN" \
        -DLADYBIRD_SRC="$ROOT/upstream" \
        -DLADYBIRD_BUILD="$LADYBIRD_BUILD"
    cmake --build "$SHIM_BUILD" -j"$(nproc)"
fi
[ -f "$SHIM_BUILD/libviolet_webview.so" ] || { echo "error: $SHIM_BUILD/libviolet_webview.so missing" >&2; exit 1; }

echo "==> Building Rust mobile chrome (violet-ladybird, /apps/$VIOLET_APP_NAME)..."
# -crt-static: a dynamic executable against the builder's musl libc.so, so
# PT_INTERP is /lib/ld-musl-aarch64.so.1; build.rs adds the RUNPATH, -pie and
# the hardening flags. ring's C is compiled with the same CPU flags.
export SHIM_BUILD_DIR="$SHIM_BUILD"
export CARGO_TARGET_DIR="$ROOT/build/chrome-target"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_RUSTFLAGS="-C target-feature=-crt-static $RUST_CPU"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_MUSL_LINKER="${CHROME_LINKER:-cc}"
export CFLAGS_aarch64_unknown_linux_musl="$C_CPU"
cd "$ROOT/chrome"
"${CARGO[@]}" build --release --target "$TARGET"

OUT="$CARGO_TARGET_DIR/$TARGET/release/violet-ladybird"
echo "==> $OUT"
readelf -lW "$OUT" | grep -o 'interpreter: [^]]*' || { echo "error: no PT_INTERP" >&2; exit 1; }
readelf -dW "$OUT" | grep -E 'NEEDED|RUNPATH|RPATH'
echo "Next: python3 scripts/pack-bundle.py --name $VIOLET_APP_NAME"
