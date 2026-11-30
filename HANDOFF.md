# Handoff: Violet Ladybird Bring-Up

## Completed

1. **VioletOS prerequisites merged into `Immortal-Protocols/VioletOS` (`main`, CI green):**
   - [PR #77](https://github.com/Immortal-Protocols/VioletOS/pull/77) & [PR #79](https://github.com/Immortal-Protocols/VioletOS/pull/79): `VBDL1` read-only app bundles, W^X RO+exec code mapping (`ADD_CODE`/`POKE_CODE`), `SCM_RIGHTS` FD passing, `memfd_create` + seals, `/proc/self/{fd,task}`, `landlock`/`seccomp`, USB Bulk OUT `bundle-push`, and `FILES` wait priority fix.
   - Validated end-to-end on Moto G Pure (`3-1.2` / `ZY22HWZ4M5`).
   - **Important:** Never run `moto-flash` on `3-1.1` (`ZY22HM97MT`) — it is slot-A-only. Use `VIOLET_USB_PORT=3-1.2` (`ZY22HWZ4M5`).
   - **Important:** Build the Moto G Pure image with `VIOLET_OPEN_LDSO=1 make moto` so `/lib/ld-musl-aarch64.so.1` is present in initfs.

2. **`violet-ladybird` scaffold & Alpine `linux/arm64` musl builder (`/Users/rose/violet-ladybird`):**
   - Colima ARM64 VM is running (`colima start --arch aarch64 --cpu 8 --memory 12 --disk 60`).
   - `docker/Dockerfile`: Alpine `edge` (`linux/arm64`), Clang 23, LLD 23, CMake 4.3, real `ninja-build` symlinked to `/usr/local/bin/ninja`, Rust `1.98.0` (pinned by upstream Ladybird), and `libdrm-dev`.
   - Upstream Ladybird shallow-cloned into `/Users/rose/violet-ladybird/upstream` (`21702e463c62b3d82f1994be8726c43689713f33`).
   - vcpkg bootstrapped natively for musl in `/Users/rose/violet-ladybird/build/vcpkg` and cached **30+ of 74** `arm64-linux-dynamic` ports in `build/vcpkg-cache/`.
   - `scripts/build-ladybird.sh` configures headless shared-lib build with **`-DENABLE_JS_JIT=OFF`** (required for VioletOS W^X), `-DENABLE_GUI_TARGETS=OFF`, `-DLADYBIRD_BUILD_QT=OFF`, `-DLADYBIRD_BASELINE_CPU_TARGET=ON`.
   - Initial C FFI shim (`shim/violet_webview.{h,cpp}`, `shim/CMakeLists.txt`), Rust mobile chrome (`chrome/`), and `VBDL1` bundler (`scripts/pack-bundle.py`) are written and ready to compile once `LibWebView` finishes building.

## Exact Next Steps

1. **Finish the Ladybird C++ build (cached vcpkg ports will restore automatically):**
   ```sh
   REBUILD_IMAGE=1 ./scripts/run-docker.sh /workspace/scripts/build-ladybird.sh
   ```
   - The previous run stopped at `ffmpeg` with `ERROR: libdrm requested but not found`. `libdrm-dev` is already added to `docker/Dockerfile` in this PR.
   - If any remaining vcpkg port asks for a system dev header (e.g., `vulkan-headers`, `mesa-dev`, `wayland-dev`, `libx11-dev`), add it to `docker/Dockerfile` and re-run with `REBUILD_IMAGE=1`.

2. **Build the C FFI shim & Rust mobile chrome:**
   ```sh
   ./scripts/run-docker.sh /workspace/scripts/build-chrome.sh
   ```
   - Fix any minor C++ API mismatches in `shim/violet_webview.cpp` against `upstream/Libraries/LibWebView/`.
   - Verify `chrome/Cargo.toml` compiles cleanly against `/violetos/apps/lib/violet` (`violet` crate).

3. **Pack `out/ladybird.vbdl`:**
   ```sh
   ./scripts/run-docker.sh python3 /workspace/scripts/pack-bundle.py
   ```
   - Inspect ELF `PT_INTERP` (`/lib/ld-musl-aarch64.so.1`) and `RPATH` (`$ORIGIN/../lib`) on `build/stage/bin/ladybird`, `libexec/*`, and `lib/*.so`.

4. **Flash `VIOLET_OPEN_LDSO=1` image and push bundle to Moto G Pure (`3-1.2`):**
   ```sh
   cd /Users/rose/VioletOS
   VIOLET_OPEN_LDSO=1 make moto
   VIOLET_USB_PORT=3-1.2 services/usb-diagnostics/host/moto-flash build/sel4/moto-aarch64/boot.img
   VIOLET_USB_PORT=3-1.2 build/moto-package "bundle-push=ladybird-full:Ladybird Full" < /Users/rose/violet-ladybird/out/ladybird.vbdl
   ```
   - Launch **Ladybird Full** from Home (or `build/moto-debug` log) and iterate on any missing syscalls/resources.
