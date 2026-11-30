# Handoff: Violet Ladybird bring-up

Status on November 30, 2026: upstream Ladybird runs on the Moto G Pure
(ZY22HWZ4M5, USB port 3-1.2) as the installed bundle `/apps/ladybird-web`. It
renders pages, runs JavaScript and takes touch, and a restarted browser
starts again cleanly. Pages over the network wait on the user granting the
app's network prompt once (see "Next").

## Repositories

- This repo, branch `feat/alpine-musl-builder`: the builder, patches, shim,
  chrome and packer.
- VioletOS branch `claude/ladybird-bringup-takeover-7f52b5` (worktree
  `/Users/rose/VioletOS/.claude/worktrees/relay-chariot-permanent-26bafa`):
  every runtime change the browser needed (below). Build the phone image from
  that branch.

## Build, pack, install

```sh
# Ladybird for aarch64 musl (Colima running; first build ~20 min, then minutes)
VIOLETOS_DIR=<violetos worktree> STEPS='patch vcpkg configure build stage' ./scripts/run-docker.sh /workspace/scripts/build-ladybird.sh
# Shim + chrome, then the bundle (out/ladybird.vbdl, ~238 MiB)
VIOLETOS_DIR=<violetos worktree> ./scripts/run-docker.sh /workspace/scripts/build-chrome.sh
VIOLETOS_DIR=<violetos worktree> ./scripts/run-docker.sh python3 /workspace/scripts/pack-bundle.py --name ladybird-web
# Phone image and install (from the VioletOS worktree)
VIOLET_OPEN_LDSO=1 make moto
ANDROID_SERIAL=ZY22HWZ4M5 VIOLET_USB_PORT=3-1.2 services/usb-diagnostics/host/moto-flash build/sel4/moto-aarch64/boot.img
VIOLET_USB_PORT=3-1.2 build/moto-package "bundle-push=ladybird-web:Ladybird" < /Users/rose/violet-ladybird/out/ladybird.vbdl
VIOLET_USB_PORT=3-1.2 build/moto-package open-run=/apps/ladybird-web
```

- Never use `moto-flash` on ZY22HM97MT (3-1.1): it boots only from slot A.
- The app name must be at most 12 characters (`ladybird-full` is refused).
- After each boot the runtime checks the 238 MiB bundle's hash in the
  background (about 2.5 minutes) before it mounts; launching earlier says
  "/apps/ladybird-web not found".
- First page for tests: `moto-package data-push=ladybird-web/start-url < FILE`
  (one line: a URL). A local first page (data:, about:, file:) skips the
  network prompt.

## Debugging on the phone

- `moto-package "open-run=@sys trace ladybird-web"` logs every failed system
  call of the bundle's processes; `... trace ladybird-web io` also logs socket,
  descriptor and polling calls. `open-run=@sys tracedump` pages the kept lines
  into the log. `build/phone-run.py` (untracked helper) launches, traces and
  collects it all.
- An Open Runtime panic logs `PANIC stack:` code addresses; symbolize with
  `llvm-addr2line -f -e build/sel4/moto-aarch64/packages/open.elf`. A process
  manager panic packs return addresses into moto-debug's `last_fault`
  (system/procmgr/README.md, "Faults").
- `moto-package "open-run=@sys bench press X Y 1"` taps the app in front
  (720x1600 coordinates); `moto-package screenshot=2 > s.ppm` grabs the screen.

## What the VioletOS branch changed for the browser

Shared memfd memory across processes; demand-paged sealed bundle files shared
between processes; a process-manager heap sized for those mappings; mremap,
SEEK_HOLE, FIONREAD; bundle helpers under the bundle's manifest and the real
entrypoint path; the loader mapping library segments in 64 KiB units (W^X
windows); background bundle verification (hashing at boot held the loop past
the watchdog); mkdir EEXIST first; /proc/self/status and cgroup; S_IFSOCK in
fstat; AF_UNIX sockets passed over SCM_RIGHTS, with descriptors delivered
with their bytes; 64 loopback pipes per app; helpers reaped with their browser.

## Next

1. Working on the phone (November 30, 2026): example.com, google.com and
   cnn.com (with images) load; the address field selects all on a tap.
   Restarting the phone or the app must not be done mid-write: SQLite then
   fails to reopen Ladybird.db (code 522, a short read in
   `PRAGMA journal_mode=WAL`), and patch 0006 sets the database aside
   (`*.broken`), losing history. Find the short read.
   - Some third-party hosts fail with "Unable to connect" (probably the network
     bridge's socket limit under many parallel connections).
   - Pages lay out a little wider than the 360 px viewport.
   - The phone hangs on `moto-package reboot` / reboot-bootloader at times;
     hold Power (or Volume Down + Power for fastboot).
   Speed (December 2026 runtime work, VioletOS PR 81): pages of bundle files
   come in off the runtime's loop and stay cached after Ladybird exits;
   apps read the clock through a vDSO; helpers start through musl's loader
   (`ld-musl --argv0`), so no exec copies a whole executable; the runtime is
   built at opt-level s. The bundle is chunked (a SHA-256 per 64 KiB, checked
   as read), so Ladybird opens right after a restart. Measured: cold start
   to the network process ~19.5 s (I/O bound: one 64 KiB read in flight at
   a time; read-ahead is the next step), relaunch ~2 s, the runtime's
   slowest pass while loading CNN ~0.2 s (was 3.4 s).
2. Bundle a CJK font (Noto Sans CJK); fix the chrome's two icon glyphs.
3. Drop ANGLE/libGLES (~10 MiB) and unused helpers from the bundle.
4. Speed up the background bundle check (~1-2 MB/s now) or verify per file on
   first read.
5. Site isolation is off (`LADYBIRD_NO_SITE_ISOLATION`, patch 0007): with it,
   site-bound network clients refused a page's own images.
6. linkat (fontconfig's lock), inotify (time zone watch) and membarrier are
   unimplemented and tolerated.
