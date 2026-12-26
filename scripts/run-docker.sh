#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="${VIOLET_LADYBIRD_IMAGE:-violet-ladybird-builder:alpine-arm64}"
VIOLETOS_DIR="${VIOLETOS_DIR:-/Users/rose/VioletOS}"

if ! docker image inspect "$IMAGE" >/dev/null 2>&1 || [ "${REBUILD_IMAGE:-0}" = "1" ]; then
    docker build --platform linux/arm64 -t "$IMAGE" -f "$ROOT/docker/Dockerfile" "$ROOT/docker"
fi

mkdir -p "$ROOT/build/vcpkg-cache" "$ROOT/build/ccache" "$ROOT/build/cargo-cache"

DOCKER_ARGS=(
    --rm
    --platform linux/arm64
    -v "$ROOT:/workspace"
    -v "$ROOT/build/vcpkg-cache:/root/.cache/vcpkg"
    -v "$ROOT/build/ccache:/root/.cache/ccache"
    -v "$ROOT/build/cargo-cache:/opt/cargo/registry"
    -e CCACHE_DIR=/root/.cache/ccache
    -e VCPKG_DEFAULT_BINARY_CACHE=/root/.cache/vcpkg
    -w /workspace
)

# Pass build-script knobs through to the container.
for var in STEPS JOBS STRIP JS_JIT CLEAN_AFTER_BUILD; do
    if [ -n "${!var:-}" ]; then
        DOCKER_ARGS+=(-e "$var=${!var}")
    fi
done

if [ -d "$VIOLETOS_DIR" ]; then
    DOCKER_ARGS+=(-v "$VIOLETOS_DIR:/violetos:ro")
fi

if [ $# -eq 0 ]; then
    exec docker run -it "${DOCKER_ARGS[@]}" "$IMAGE" /bin/bash
else
    exec docker run "${DOCKER_ARGS[@]}" "$IMAGE" "$@"
fi
