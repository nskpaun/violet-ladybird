#!/usr/bin/env bash
# Build upstream Ladybird for aarch64 Alpine (musl): headless, shared libraries, JS JIT off unless JS_JIT=ON,
# CPU painting (no Vulkan). Then stage the engine into build/stage/{bin,libexec,lib,share/Lagom}.
#
# Run inside the builder image, from the host:
#   VIOLETOS_DIR=<VioletOS checkout> ./scripts/run-docker.sh /workspace/scripts/build-ladybird.sh
#
# Environment:
#   STEPS   space-separated subset of "patch vcpkg configure build stage" (default: all of them)
#   JOBS    parallel build jobs (default: nproc)
#   CLEAN_AFTER_BUILD=1 removes vcpkg intermediates after each successful port build
#   STRIP   1 (default) strips the staged ELFs of symbols they do not need; 0 keeps them
#   JS_JIT  ON builds LibJS's optimizing JIT (VioletOS gives it code memory to an app
#           whose manifest has `caps: jit`); OFF (default) runs JavaScript interpreted
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
UPSTREAM="$ROOT/upstream"
BUILD_DIR="$ROOT/build/ladybird-release"
VCPKG_DIR="$ROOT/build/vcpkg"
STAGE="$ROOT/build/stage"
PATCHES="$ROOT/patches"
LADYBIRD_REPO="${LADYBIRD_REPO:-https://github.com/LadybirdBrowser/ladybird.git}"
# The commit every patch under patches/ was made against.
LADYBIRD_COMMIT="${LADYBIRD_COMMIT:-21702e463c62b3d82f1994be8726c43689713f33}"
STEPS="${STEPS:-patch vcpkg configure build stage}"
JOBS="${JOBS:-$(nproc)}"
JS_JIT="${JS_JIT:-OFF}"
INTERP=/lib/ld-musl-aarch64.so.1

want() { [[ " $STEPS " == *" $1 "* ]]; }

# Helper executables a headless LibWebView browser launches (LibWebView/Application.cpp,
# HelperProcess.cpp, SystemProbeClient.cpp), as CMake target -> installed name:
#   WebContent         -> ladybird-render  one per page, always
#   RequestServer      -> ladybird-net     launch_services(), always
#   Compositor         -> ladybird-gpu     launch_services(), always (CPU painting without Vulkan)
#   SystemProbe        -> ladybird-probe   prepare_platform_features(), at startup
#   ImageDecoder       -> ladybird-image   ImageDecoderManager, on the first image
#   MediaServer        -> ladybird-media   on the first media element
#   AudioServer        -> ladybird-audio   on the first audio output
#   VideoDecoderServer -> ladybird-video   on the first video
#   WebRTCClient       -> ladybird-webrtc  on the first RTCPeerConnection
# Not built: Hub (only the Qt/AppKit UI runs it), ProcessReaper (macOS only), CameraServer
# (PipeWire camera daemon), WebDriver (testing only).
HELPER_TARGETS=(WebContent RequestServer Compositor SystemProbe ImageDecoder MediaServer AudioServer VideoDecoderServer WebRTCClient)
# The libraries the shim (shim/CMakeLists.txt) links; the helpers pull in the rest.
LIBRARY_TARGETS=(LibWebView LibWebCommon LibCore LibGfx LibURL LibFileSystem AK)
TARGETS=("${HELPER_TARGETS[@]}" "${LIBRARY_TARGETS[@]}")

git config --global --add safe.directory "$UPSTREAM" 2>/dev/null || true
if [ ! -d "$UPSTREAM/.git" ]; then
    echo "==> Fetching Ladybird $LADYBIRD_COMMIT into $UPSTREAM..."
    git init -q "$UPSTREAM"
    git -C "$UPSTREAM" remote add origin "$LADYBIRD_REPO"
    git -C "$UPSTREAM" fetch -q --depth 1 origin "$LADYBIRD_COMMIT"
    git -C "$UPSTREAM" checkout -q FETCH_HEAD
fi

if want patch; then
    echo "==> Applying patches/ to upstream (idempotent)..."
    for p in "$PATCHES"/*.patch; do
        [ -e "$p" ] || continue
        if git -C "$UPSTREAM" apply --reverse --check "$p" 2>/dev/null; then
            echo "    already applied: $(basename "$p")"
        else
            git -C "$UPSTREAM" apply "$p"
            echo "    applied: $(basename "$p")"
        fi
    done
    # Per-port vcpkg flags for musl; the triplets include this gitignored file when it exists.
    cp "$PATCHES/vcpkg-user-variables.cmake" "$UPSTREAM/Meta/CMake/vcpkg/user-variables.cmake"
fi

if [ -f "$UPSTREAM/rust-toolchain.toml" ]; then
    TC=$(grep -E '^channel' "$UPSTREAM/rust-toolchain.toml" | head -n1 | cut -d'"' -f2 || true)
    if [ -n "$TC" ] && ! rustup toolchain list | grep -q "^$TC"; then
        rustup toolchain install "$TC" --profile minimal
    fi
fi

export CC=clang
export CXX=clang++
# Cargo runs from the build tree, outside upstream/, where rustup would not see rust-toolchain.toml and would pick
# the newer default toolchain (whose deprecations -Dwarnings turns into errors).
if [ -n "${TC:-}" ]; then
    export RUSTUP_TOOLCHAIN="$TC"
fi
export VCPKG_FORCE_SYSTEM_BINARIES=1
export VCPKG_ROOT="$VCPKG_DIR"

if want vcpkg && [ ! -x "$VCPKG_DIR/vcpkg" ]; then
    echo "==> Bootstrapping vcpkg (musl) into $VCPKG_DIR..."
    python3 -c "
import pathlib, sys
sys.path.insert(0, '$UPSTREAM/Meta')
from Utils.build_vcpkg import build_vcpkg
build_vcpkg(pathlib.Path('$VCPKG_DIR'))
"
fi

# vcpkg installs the manifest's ports during the configure step.
if want configure; then
    # Limit nested dependency builds too, while respecting explicit overrides.
    export VCPKG_MAX_CONCURRENCY="${VCPKG_MAX_CONCURRENCY:-$JOBS}"
    export CMAKE_BUILD_PARALLEL_LEVEL="${CMAKE_BUILD_PARALLEL_LEVEL:-$JOBS}"
    # Clear our cached setting when switching back to a normal build.
    clean=
    if [ "${CLEAN_AFTER_BUILD:-0}" = 1 ]; then
        clean=--clean-after-build
    fi
    echo "==> Configuring Ladybird (aarch64-alpine-linux-musl, headless, shared libs, JIT $JS_JIT)..."
    cmake -S "$UPSTREAM" -B "$BUILD_DIR" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_TOOLCHAIN_FILE="$VCPKG_DIR/scripts/buildsystems/vcpkg.cmake" \
        -DLADYBIRD_VCPKG_TYPE=release \
        -DVCPKG_INSTALL_OPTIONS="$clean" \
        -DCMAKE_C_COMPILER=clang \
        -DCMAKE_CXX_COMPILER=clang++ \
        -DCMAKE_C_COMPILER_LAUNCHER=ccache \
        -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
        -DLAGOM_USE_LINKER=lld \
        -DBUILD_SHARED_LIBS=ON \
        -DENABLE_JS_JIT="$JS_JIT" \
        -DENABLE_GUI_TARGETS=ON \
        -DLADYBIRD_HEADLESS_SERVICES_ONLY=ON \
        -DLADYBIRD_BUILD_QT=OFF \
        -DLADYBIRD_ENABLE_CPPTRACE=OFF \
        -DLADYBIRD_ENABLE_UPDATE_CHECK=OFF \
        -DLADYBIRD_BASELINE_CPU_TARGET=ON \
        -DLADYBIRD_AARCH64_BASELINE=armv8-a \
        -DLADYBIRD_AUDIO_BACKEND=VIOLET \
        -DBUILD_TESTING=OFF \
        -DLADYBIRD_CACHE_DIR="$ROOT/build/ladybird-cache"
fi

if want build; then
    echo "==> Building: ${TARGETS[*]}"
    cmake --build "$BUILD_DIR" --target "${TARGETS[@]}" -j"$JOBS"
fi

if want stage; then
    echo "==> Staging into $STAGE..."
    VCPKG_LIB="$BUILD_DIR/vcpkg_installed/arm64-linux-dynamic/lib"
    rm -rf "$STAGE"
    mkdir -p "$STAGE/bin" "$STAGE/libexec" "$STAGE/lib" "$STAGE/share/Lagom"

    for t in "${HELPER_TARGETS[@]}"; do
        name=$(sed -n "s/.*set_target_properties($t PROPERTIES OUTPUT_NAME \([^)]*\)).*/\1/p" \
            "$UPSTREAM/Services/$t/CMakeLists.txt")
        src="$BUILD_DIR/bin/$name"
        [ -f "$src" ] || src="$BUILD_DIR/libexec/$name"
        [ -f "$src" ] || { echo "missing helper $t ($name)" >&2; exit 1; }
        install -m 0755 "$src" "$STAGE/libexec/$name"
    done

    # Every Ladybird shared library (the shim links some directly), each as one plain file named by its
    # SONAME (the read-only bundle has no symlinks and the loader only asks for SONAMEs).
    stage_lib() {
        local real soname
        real=$(readlink -f "$1")
        soname=$(patchelf --print-soname "$real" 2>/dev/null || true)
        [ -n "$soname" ] || soname=$(basename "$1")
        [ -e "$STAGE/lib/$soname" ] || install -m 0644 "$real" "$STAGE/lib/$soname"
    }
    for f in "$BUILD_DIR"/lib/lib*.so; do stage_lib "$f"; done
    # LibMediaCodecs dlopen()s FFmpeg by SONAME rather than linking it.
    for f in "$VCPKG_LIB"/libavcodec-ladybird.so "$VCPKG_LIB"/libavutil-ladybird.so "$VCPKG_LIB"/libswresample-ladybird.so; do
        stage_lib "$f"
    done

    # The transitive closure of every staged ELF: vcpkg ports, Alpine libraries (ncurses for libedit)
    # and the toolchain runtime (libstdc++, libgcc_s). musl itself comes from the device.
    # Only ldd gets the search path: exporting it would make the tools below (patchelf links
    # libstdc++, coreutils links libcrypto) load the staged copies while they are being rewritten.
    search_path="$STAGE/lib:$BUILD_DIR/lib:$VCPKG_LIB"
    for pass in 1 2 3 4 5; do
        added=0
        for f in "$STAGE"/libexec/* "$STAGE"/lib/*; do
            while read -r soname path; do
                case "$soname" in ld-musl-*|libc.musl-*|linux-vdso*) continue ;; esac
                [ -e "$STAGE/lib/$soname" ] && continue
                install -m 0644 "$(readlink -f "$path")" "$STAGE/lib/$soname"
                added=1
            done < <(LD_LIBRARY_PATH="$search_path" ldd "$f" 2>/dev/null | awk '$2 == "=>" && $3 ~ /^\// { print $1, $3 }')
            if LD_LIBRARY_PATH="$search_path" ldd "$f" 2>&1 | grep -q "not found\|Error loading"; then
                echo "unresolved dependency of $f:" >&2
                LD_LIBRARY_PATH="$search_path" ldd "$f" 2>&1 | grep "not found\|Error loading" >&2 || true
            fi
        done
        [ "$added" = 1 ] || break
    done

    scratch=$(mktemp -d)
    for f in "$STAGE"/libexec/* "$STAGE"/lib/*; do
        cp "$f" "$scratch/elf"
        if [ "${STRIP:-1}" = 1 ]; then
            llvm-strip --strip-unneeded "$scratch/elf"
        fi
        interp=$(patchelf --print-interpreter "$scratch/elf" 2>/dev/null || true)
        if [ -n "$interp" ] && [ "$interp" != "$INTERP" ]; then
            patchelf --set-interpreter "$INTERP" "$scratch/elf"
        fi
        # Only an ELF that loads libraries needs a search path. patchelf grows a file it adds .dynstr space to
        # by moving sections into a new segment: on libicudata (no DT_NEEDED, 27 MB of .rodata) that doubled the
        # file and broke ICU's common data (U_INVALID_FORMAT_ERROR), so every lang= attribute crashed WebContent.
        if readelf -dW "$scratch/elf" 2>/dev/null | grep -q '(NEEDED)' &&
            [ "$(patchelf --print-rpath "$scratch/elf")" != '$ORIGIN/../lib' ]; then
            patchelf --set-rpath '$ORIGIN/../lib' "$scratch/elf"
        fi
        cmp -s "$scratch/elf" "$f" || cat "$scratch/elf" > "$f"
    done
    rm -rf "$scratch"

    # Resources: LibWebView looks in <prefix>/share/Lagom (Utilities.cpp find_prefix()).
    cp -R "$UPSTREAM/Base/res/." "$STAGE/share/Lagom/"
    if [ -d "$BUILD_DIR/vcpkg_installed/arm64-linux-dynamic/share/pdfjs" ]; then
        mkdir -p "$STAGE/share/Lagom/ladybird/pdfjs"
        cp -R "$BUILD_DIR/vcpkg_installed/arm64-linux-dynamic/share/pdfjs/." "$STAGE/share/Lagom/ladybird/pdfjs/"
    fi
    # The phone has no system fonts: ship Liberation (Sans/Serif/Mono, in FontPlugin's fallback lists) and DejaVu
    # Sans for wider Unicode coverage (docker/Dockerfile installs both). Without a monospace face WebContent aborts.
    for f in /usr/share/fonts/liberation/Liberation*.ttf /usr/share/fonts/dejavu/DejaVuSans.ttf \
             /usr/share/fonts/dejavu/DejaVuSans-Bold.ttf; do
        [ -f "$f" ] || { echo "missing font $f (rebuild the image: REBUILD_IMAGE=1)" >&2; exit 1; }
        install -m 0644 "$f" "$STAGE/share/Lagom/fonts/"
    done
    ln -sfn share/Lagom "$STAGE/res"

    echo "==> Staged:"
    du -sh "$STAGE" "$STAGE"/libexec "$STAGE"/lib "$STAGE"/share
    ls -la "$STAGE/libexec"
    for f in "$STAGE"/libexec/* "$STAGE"/lib/*; do
        printf '%s interp=%s rpath=%s\n' "${f#$STAGE/}" "$(patchelf --print-interpreter "$f" 2>/dev/null || echo -)" \
            "$(patchelf --print-rpath "$f" 2>/dev/null)"
    done > "$STAGE/../stage-elf-report.txt"
    echo "ELF report: build/stage-elf-report.txt"
fi
