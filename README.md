# Violet Ladybird

Full [Ladybird](https://ladybird.org/) web browser packaged as a standalone, read-only `VBDL1` app bundle (`ladybird.vbdl`) for **VioletOS** (AArch64, Moto G Pure & Moto G Play 2024).

## Architecture

- **Bundle format:** Immutable, 4 KiB-aligned `VBDL1` bundle stored in VioletOS `userdata` and demand-paged from Storage.
- **Engine (`upstream/`):** Upstream Ladybird (`LibWebView`, `LibWeb`, `LibJS`, `LibGfx` / Skia CPU, `LibHTTP`, `LibTLS`, `LibIPC`, `LibCore`) and its helper processes (`WebContent`, `RequestServer`, `ImageDecoder`), compiled for `aarch64-alpine-linux-musl` as dynamically linked `.so` libraries loaded via `/lib/ld-musl-aarch64.so.1` with W^X-safe RO+exec mappings.
- **FFI shim (`shim/`):** Thin C ABI (`violet_webview.h`) over `WebView::ViewImplementation` exposing software RGBA framebuffer output, navigation, touch/scroll/key input, and URL/title/load callbacks.
- **Mobile chrome (`chrome/`):** Rust UI built on VioletOS's `violet` crate (720×1600 canvas, address bar, back/forward/reload, on-screen keyboard, touch scrolling).

## Quick Start (macOS Apple Silicon)

1. Start Colima (native `linux/arm64`):
   ```sh
   colima start --arch aarch64 --cpu 8 --memory 12 --disk 60
   ```
2. Build the Alpine musl builder image and compile Ladybird + chrome:
   ```sh
   ./scripts/run-docker.sh ./scripts/build-ladybird.sh
   ./scripts/run-docker.sh ./scripts/build-chrome.sh
   ```
3. Pack `out/ladybird.vbdl`:
   ```sh
   ./scripts/run-docker.sh python3 scripts/pack-bundle.py
   ```
4. Push to a connected Moto G Pure running VioletOS (built with `VIOLET_OPEN_LDSO=1`):
   ```sh
   /Users/rose/VioletOS/build/moto-package "bundle-push=ladybird-full:Ladybird Full" < out/ladybird.vbdl
   ```
