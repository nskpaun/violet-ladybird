#!/usr/bin/env python3
"""Assemble, check and pack the Violet Ladybird VBDL1 bundle.

Input: the Ladybird install tree (build/stage: libexec/ helpers, lib/ shared
libraries, share/Lagom or res/ resources), the chrome executable and the
shim (libviolet_webview.so). Output: out/ladybird.vbdl, packed by VioletOS's
own tools/vbundle.py (the format's reference packer; runtime/open/bundle.rs
reads it), after this script has

  1. laid the bundle out as the runtime mounts it at /apps/NAME:
       bin/ladybird              the chrome (the bundle's entrypoint)
       libexec/<helper>          WebContent, RequestServer, ImageDecoder, ...
       lib/<soname>              every DT_NEEDED library, closed transitively,
                                 named by its SONAME (no symlinks in a bundle)
       share/Lagom/              Ladybird's resources (+ share/Lagom/ssl/cacert.pem); every
                                 helper derives it from its own path (<libexec>/../share/Lagom)
  2. set each ELF's RUNPATH to what musl needs to find lib/ (patchelf, only
     where it differs): bin $ORIGIN/../lib:/apps/NAME/lib, libexec
     $ORIGIN/../lib, lib $ORIGIN;
  3. stripped them (--no-strip keeps symbols);
  4. checked every ELF against the Open Runtime's loader rules
     (runtime/open/elf.rs plan64 and mixed_pages, the W^X mmap policy):
     64-bit little-endian AArch64, position independent, PT_INTERP exactly
     /lib/ld-musl-aarch64.so.1 (executables) or none (libraries and static
     programs), at most 16 PT_LOADs, none writable and executable, no code
     sharing a 4 KiB page with data, no text relocations, no executable
     stack, no glibc dependency, every DT_NEEDED present in lib/ (musl's
     libc names excepted: the system loader is libc), no RUNPATH outside the
     bundle;
  5. checked the bundle against runtime/open/bundle.rs and appstore.rs
     limits (read from the VioletOS source): total size, metadata prefix,
     entry count, path rules, app name.

Anything that fails is an error: nothing is written to -o.

Usage (inside the builder container, where /violetos is VioletOS):
    python3 scripts/pack-bundle.py
    python3 scripts/pack-bundle.py --name ladybird-web --stage build/stage \
        --chrome build/chrome-target/aarch64-unknown-linux-musl/release/violet-ladybird \
        --shim build/shim/libviolet_webview.so -o out/ladybird.vbdl
    python3 scripts/pack-bundle.py --check-root build/bundle-root   # checks only
    python3 scripts/pack-bundle.py --inspect out/ladybird.vbdl
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import os
from pathlib import Path
import platform
import re
import shutil
import stat
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
RES = "share/Lagom"  # the resource root inside the bundle
DLOPENED_LIBS = ["libavcodec-ladybird.so.63", "libswresample-ladybird.so.7", "libavutil-ladybird.so.61"]

LOADER = "/lib/ld-musl-aarch64.so.1"
# musl's dynamic loader is its libc and answers for these itself
# (ldso/dynlink.c load_library: "lib" + c/pthread/rt/m/dl/util/xnet + ".").
MUSL_RESERVED = re.compile(r"^lib(c|pthread|rt|m|dl|util|xnet)\.")
GLIBC = {"ld-linux-aarch64.so.1", "libc.so.6", "libm.so.6", "libpthread.so.0", "libdl.so.2", "librt.so.1"}

EM_AARCH64 = 183
ET_EXEC, ET_DYN = 2, 3
PT_LOAD, PT_DYNAMIC, PT_INTERP, PT_GNU_STACK = 1, 2, 3, 0x6474E551
PF_X, PF_W = 1, 2
DT_NULL, DT_NEEDED, DT_STRTAB, DT_STRSZ, DT_SONAME, DT_RPATH, DT_TEXTREL, DT_FLAGS, DT_RUNPATH = 0, 1, 5, 10, 14, 15, 22, 30, 29
DF_TEXTREL = 0x4
MAX_SEGMENTS = 16  # runtime/open/elf.rs plan64


class PackError(Exception):
    pass


# ---------------------------------------------------------------- ELF reading

class Elf:
    """The parts of an ELF64 file the Open Runtime and musl's loader look at."""

    def __init__(self, path: Path):
        self.path = path
        data = path.read_bytes()
        self.data = data
        if data[:4] != b"\x7fELF":
            raise PackError(f"{path}: not an ELF file")
        self.ei_class, self.ei_data = data[4], data[5]
        if self.ei_class != 2 or self.ei_data != 1:
            raise PackError(f"{path}: not a 64-bit little-endian ELF (class {self.ei_class}, data {self.ei_data})")
        (self.e_type, self.e_machine, _v, self.e_entry, self.e_phoff, self.e_shoff, _f, _eh,
         self.e_phentsize, self.e_phnum, self.e_shentsize, self.e_shnum, _shs) = struct.unpack_from("<HHIQQQIHHHHHH", data, 16)
        if self.e_machine != EM_AARCH64:
            raise PackError(f"{path}: e_machine {self.e_machine}, not AArch64 ({EM_AARCH64})")
        if self.e_phentsize < 56 or self.e_phoff + self.e_phentsize * self.e_phnum > len(data):
            raise PackError(f"{path}: bad program headers")
        self.phdrs = []
        for i in range(self.e_phnum):
            p_type, p_flags, p_offset, p_vaddr, _pa, p_filesz, p_memsz, p_align = struct.unpack_from(
                "<IIQQQQQQ", data, self.e_phoff + i * self.e_phentsize)
            self.phdrs.append((p_type, p_flags, p_offset, p_vaddr, p_filesz, p_memsz, p_align))
        self.interp = None
        for p_type, _fl, off, _va, filesz, _ms, _al in self.phdrs:
            if p_type == PT_INTERP:
                raw = data[off:off + filesz]
                self.interp = raw.rstrip(b"\0").decode("utf-8", "replace")
                self.interp_raw = raw
        self.dynamic = self._dynamic()

    def loads(self):
        return [p for p in self.phdrs if p[0] == PT_LOAD and p[5] != 0]

    def _vaddr_to_offset(self, vaddr: int) -> int | None:
        for p_type, _fl, off, va, filesz, _ms, _al in self.phdrs:
            if p_type == PT_LOAD and va <= vaddr < va + filesz:
                return off + (vaddr - va)
        return None

    def _dynamic(self) -> list[tuple[int, int]]:
        dyn = [p for p in self.phdrs if p[0] == PT_DYNAMIC]
        if not dyn:
            return []
        _t, _f, off, _va, filesz, _ms, _al = dyn[0]
        out = []
        for at in range(off, off + filesz, 16):
            tag, val = struct.unpack_from("<qQ", self.data, at)
            if tag == DT_NULL:
                break
            out.append((tag, val))
        return out

    def _str(self, index: int) -> str:
        strtab = next((v for t, v in self.dynamic if t == DT_STRTAB), None)
        if strtab is None:
            raise PackError(f"{self.path}: PT_DYNAMIC without DT_STRTAB")
        base = self._vaddr_to_offset(strtab)
        if base is None:
            raise PackError(f"{self.path}: DT_STRTAB outside the file")
        end = self.data.index(b"\0", base + index)
        return self.data[base + index:end].decode("utf-8", "replace")

    def needed(self) -> list[str]:
        return [self._str(v) for t, v in self.dynamic if t == DT_NEEDED]

    def soname(self) -> str | None:
        return next((self._str(v) for t, v in self.dynamic if t == DT_SONAME), None)

    def runpath(self) -> str | None:
        # musl reads DT_RPATH and DT_RUNPATH alike (DT_RUNPATH wins when both are set).
        rp = next((self._str(v) for t, v in self.dynamic if t == DT_RUNPATH), None)
        return rp if rp is not None else next((self._str(v) for t, v in self.dynamic if t == DT_RPATH), None)

    def textrel(self) -> bool:
        return any(t == DT_TEXTREL for t, _ in self.dynamic) or any(
            t == DT_FLAGS and v & DF_TEXTREL for t, v in self.dynamic)

    def exec_stack(self) -> bool:
        return any(p[0] == PT_GNU_STACK and p[1] & PF_X for p in self.phdrs)

    def dynsyms(self) -> tuple[set[str], set[str]]:
        """(defined, undefined strong) dynamic symbol names, from .dynsym."""
        defined, undefined = set(), set()
        if not self.e_shoff or self.e_shentsize < 64:
            return defined, undefined
        secs = [struct.unpack_from("<IIQQQQIIQQ", self.data, self.e_shoff + i * self.e_shentsize) for i in range(self.e_shnum)]
        for _n, sh_type, _fl, _ad, off, size, link, _inf, _al, entsize in secs:
            if sh_type != 11 or not entsize:  # SHT_DYNSYM
                continue
            stroff = secs[link][4]
            for at in range(off + entsize, off + size, entsize):  # entry 0 is the null symbol
                st_name, st_info, _other, st_shndx = struct.unpack_from("<IBBH", self.data, at)
                end = self.data.index(b"\0", stroff + st_name)
                name = self.data[stroff + st_name:end].decode("utf-8", "replace")
                if not name:
                    continue
                if st_shndx != 0:
                    defined.add(name)
                elif st_info >> 4 == 1:  # STB_GLOBAL; weak ones may stay missing
                    undefined.add(name)
        return defined, undefined

    def mixed_pages(self) -> bool:
        """runtime/open/elf.rs Plan::mixed_pages: code sharing a 4 KiB page with non-code."""
        segs = self.loads()
        def pages(s):
            return s[3] >> 12, (s[3] + s[5] + 0xFFF) >> 12
        for i, a in enumerate(segs):
            for b in segs[i + 1:]:
                (a0, a1), (b0, b1) = pages(a), pages(b)
                if a0 < b1 and b0 < a1 and (a[1] ^ b[1]) & PF_X:
                    return True
        return False


def is_elf(path: Path) -> bool:
    try:
        with path.open("rb") as f:
            return f.read(4) == b"\x7fELF"
    except OSError:
        return False


# ------------------------------------------------------- VioletOS source facts

def violetos_dir(arg: str | None) -> Path:
    for cand in [arg, os.environ.get("VIOLETOS_DIR"), "/violetos", "/Users/rose/VioletOS"]:
        if cand and (Path(cand) / "tools/vbundle.py").is_file() and (Path(cand) / "runtime/open/bundle.rs").is_file():
            return Path(cand)
    raise PackError("VioletOS checkout not found (needs tools/vbundle.py and runtime/open/bundle.rs): "
                    "pass --violetos or set VIOLETOS_DIR")


def rust_const(src: str, name: str) -> int:
    m = re.search(rf"pub\s+const\s+{name}\s*:\s*\w+\s*=\s*([0-9_ <x]+);", src)
    if not m:
        raise PackError(f"cannot read const {name} from the VioletOS source")
    expr = m.group(1).replace("_", "").strip()
    if "<<" in expr:
        a, b = (int(x.strip(), 0) for x in expr.split("<<"))
        return a << b
    return int(expr, 0)


class Limits:
    def __init__(self, vos: Path):
        bundle = (vos / "runtime/open/bundle.rs").read_text()
        store = (vos / "runtime/open/appstore.rs").read_text()
        self.max_bundle = rust_const(bundle, "MAX_BUNDLE")
        self.max_metadata = rust_const(bundle, "MAX_METADATA")
        self.max_entries = rust_const(bundle, "MAX_ENTRIES")
        self.page = rust_const(bundle, "PAGE_ALIGN")
        self.new_name = rust_const(store, "NEW_NAME")
        extent = (vos / "services/storage/extent.rs")
        # The app extent (APPS_SECTORS of 512 bytes): a bundle that replaces
        # one already installed is written beside it before the commit.
        self.extent = rust_const(extent.read_text(), "APPS_SECTORS") * 512 if extent.is_file() else 1 << 30


def load_vbundle(vos: Path):
    spec = importlib.util.spec_from_file_location("violet_vbundle", vos / "tools/vbundle.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def valid_name(name: str, limits: Limits) -> bool:
    # runtime/open/appstore.rs valid_name, and NEW_NAME for an install.
    return 1 <= len(name) <= limits.new_name and all(c in "abcdefghijklmnopqrstuvwxyz0123456789-_" for c in name)


# ------------------------------------------------------------- assembling

def copy_file(src: Path, dst: Path, mode: int) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(src, dst, follow_symlinks=True)
    os.chmod(dst, mode)


def find_lib(name: str, dirs: list[Path]) -> Path | None:
    for d in dirs:
        p = d / name
        if p.exists():
            return p.resolve()
    return None


def default_lib_dirs(stage: Path) -> list[Path]:
    dirs = [stage / "lib", stage / "lib64"]
    for extra in ["build/ladybird-release/lib", "build/ladybird-release/lib64",
                  "build/ladybird-release/vcpkg_installed/arm64-linux-dynamic/lib"]:
        dirs.append(ROOT / extra)
    # The builder's own system libraries (libstdc++, libgcc_s, ...): only
    # where this runs on an AArch64 Linux, i.e. inside the container.
    if platform.system() == "Linux" and platform.machine() in ("aarch64", "arm64"):
        dirs += [Path("/usr/lib"), Path("/lib"), Path("/usr/local/lib")]
    return [d for d in dirs if d.is_dir()]


def assemble(args, out_root: Path) -> list[str]:
    """Lay the bundle out in out_root; returns notes for the summary."""
    notes = []
    stage = args.stage
    if out_root.exists():
        shutil.rmtree(out_root)
    out_root.mkdir(parents=True)

    entry = out_root / args.entry
    if not args.chrome.is_file():
        raise PackError(f"chrome executable {args.chrome} not found (scripts/build-chrome.sh builds it)")
    copy_file(args.chrome, entry, 0o755)
    if not args.shim.is_file():
        raise PackError(f"shim {args.shim} not found (scripts/build-chrome.sh builds it)")
    shim = Elf(args.shim)
    copy_file(args.shim, out_root / "lib" / (shim.soname() or args.shim.name), 0o644)

    # Helper processes: every ELF executable in stage/libexec (LibWebView
    # starts WebContent, RequestServer, ImageDecoder and more by name).
    libexec = stage / "libexec"
    if not libexec.is_dir():
        raise PackError(f"{libexec} missing: install Ladybird into {stage} first "
                        "(cmake --install build/ladybird-release --prefix build/stage)")
    helpers = sorted(p for p in libexec.rglob("*") if p.is_file() and is_elf(p))
    if args.helpers:
        wanted = set(args.helpers.split(","))
        helpers = [p for p in helpers if p.name in wanted]
        missing = wanted - {p.name for p in helpers}
        if missing:
            raise PackError(f"helpers not in {libexec}: {', '.join(sorted(missing))}")
    skip = set(filter(None, args.skip_helpers.split(",")))
    helpers = [p for p in helpers if p.name not in skip]
    if not helpers:
        raise PackError(f"no helper executables in {libexec}")
    for h in helpers:
        copy_file(h, out_root / "libexec" / h.relative_to(libexec), 0o755)
    if args.include_bin and (stage / "bin").is_dir():
        for b in sorted((stage / "bin").iterdir()):
            if b.is_file() and is_elf(b) and (out_root / "bin" / b.name) != entry:
                copy_file(b, out_root / "bin" / b.name, 0o755)

    # The DT_NEEDED closure, from the executables and the shim.
    dirs = [out_root / "lib"] + [Path(d) for d in args.lib_dir] + default_lib_dirs(stage)
    queue = [p for p in out_root.rglob("*") if p.is_file() and is_elf(p)]
    # Loaded with dlopen(), so no DT_NEEDED names them: LibMediaCodecs loads the bundled FFmpeg by SONAME
    # (FFmpegFunctions.cpp, LADYBIRD_BUNDLED_LIBAVCODEC), and WebContent aborts at startup without it.
    for extra in DLOPENED_LIBS + args.extra_lib:
        src = find_lib(extra, dirs[1:]) if "/" not in extra else Path(extra).resolve()
        if not src or not src.is_file():
            raise PackError(f"--extra-lib {extra}: not found in {', '.join(map(str, dirs[1:]))}")
        dst = out_root / "lib" / (Elf(src).soname() or Path(extra).name)
        copy_file(src, dst, 0o644)
        queue.append(dst)
    seen = set()
    unresolved = {}
    while queue:
        cur = queue.pop()
        if cur in seen:
            continue
        seen.add(cur)
        for name in Elf(cur).needed():
            if MUSL_RESERVED.match(name):
                continue
            if name in GLIBC:
                raise PackError(f"{cur.name} needs {name}: built against glibc, not musl")
            dst = out_root / "lib" / name
            if dst.exists():
                queue.append(dst)
                continue
            src = find_lib(name, dirs[1:])
            if src is None:
                unresolved.setdefault(name, []).append(cur.name)
                continue
            copy_file(src, dst, 0o644)
            queue.append(dst)
    if unresolved:
        lines = [f"  {n} (needed by {', '.join(sorted(set(by)))})" for n, by in sorted(unresolved.items())]
        raise PackError("unresolved DT_NEEDED libraries; add their folder with --lib-dir:\n" + "\n".join(lines)
                        + "\n  searched: " + ", ".join(map(str, dirs[1:])))

    # Resources: Ladybird's resource root. WebContent and the other helpers find it from their own path
    # (WebView::platform_init(): <prefix>/share/Lagom), so it has to be exactly there.
    res_src = args.res or next((p for p in [stage / "res", stage / "share/Lagom"] if p.is_dir()), None)
    if res_src is None or not Path(res_src).is_dir():
        raise PackError(f"no resources: neither {stage}/res nor {stage}/share/Lagom (or pass --res)")
    shutil.copytree(res_src, out_root / RES, symlinks=False, dirs_exist_ok=True)
    for p in (out_root / RES).rglob("*"):
        if p.is_file():
            os.chmod(p, 0o644)
    ca = args.ca_bundle or next((p for p in [Path("/etc/ssl/certs/ca-certificates.crt"), Path("/etc/ssl/cert.pem")] if p.is_file()), None)
    if ca:
        copy_file(Path(ca), out_root / RES / "ssl/cacert.pem", 0o644)
    else:
        notes.append("no CA bundle found: HTTPS certificate checks will have no roots (pass --ca-bundle)")
    return notes


def wanted_runpath(rel: str, name: str) -> str:
    top = rel.split("/")[0]
    if top == "bin":
        return f"$ORIGIN/../lib:/apps/{name}/lib"
    if top == "lib":
        return "$ORIGIN"
    depth = rel.count("/")  # libexec/X -> $ORIGIN/../lib, libexec/a/X -> $ORIGIN/../../lib
    return "$ORIGIN/" + "../" * depth + "lib"


def fix_runpaths(out_root: Path, name: str) -> list[str]:
    patchelf = shutil.which("patchelf")
    changed = []
    for p in sorted(out_root.rglob("*")):
        if not (p.is_file() and is_elf(p)) or p.relative_to(out_root).parts[0] == "share":
            continue
        rel = p.relative_to(out_root).as_posix()
        e = Elf(p)
        if not e.dynamic:
            continue  # static: nothing to find
        want = wanted_runpath(rel, name)
        if e.runpath() == want:
            continue
        # Each rewrite can make patchelf move sections into a new segment and grow the file (it once doubled
        # libicudata and broke ICU). A library that loads nothing needs no search path, and in lib/
        # $ORIGIN/../lib (what build-ladybird.sh stages) is the same directory as $ORIGIN.
        if not e.needed():
            continue
        if rel.split("/")[0] == "lib" and e.runpath() == "$ORIGIN/../lib":
            continue
        if not patchelf:
            raise PackError(f"{rel}: RUNPATH {e.runpath()!r} should be {want!r} and patchelf is not installed "
                            "(run this inside the builder container: scripts/run-docker.sh)")
        subprocess.run([patchelf, "--set-rpath", want, str(p)], check=True)
        changed.append(rel)
    return changed


def strip_all(out_root: Path) -> None:
    tool = shutil.which("llvm-strip") or shutil.which("strip")
    if not tool:
        raise PackError("no strip tool (llvm-strip or strip); pass --no-strip")
    if "strip" == Path(tool).name and platform.system() == "Darwin":
        raise PackError("the Mac's strip cannot strip ELF files; install llvm-strip or pass --no-strip")
    for p in sorted(out_root.rglob("*")):
        if p.is_file() and is_elf(p) and p.relative_to(out_root).parts[0] != "share":
            subprocess.run([tool, "--strip-unneeded", str(p)], check=True)


# ------------------------------------------------------------------ checking

def find_loader(arg: Path | None, vos: Path) -> Path | None:
    """The phone's musl libc.so (its /lib/ld-musl-aarch64.so.1), or a build of the same version."""
    for cand in [arg, ROOT / "build/violet-loader/lib/libc.so",
                 vos / "build/open-toolchain/aarch64/musl-shared/lib/libc.so",
                 Path("/Users/rose/VioletOS/build/open-toolchain/aarch64/musl-shared/lib/libc.so")]:
        if cand and Path(cand).is_file():
            return Path(cand)
    if arg:
        raise PackError(f"--loader {arg} not found")
    return None


def check_root(out_root: Path, entry: str, name: str, limits: Limits, loader: Path | None = None) -> dict:
    """Every rule the runtime applies when it maps these files; raises with all failures."""
    errors = []
    elves: dict[str, Elf] = {}
    libs = {p.name for p in (out_root / "lib").iterdir()} if (out_root / "lib").is_dir() else set()
    stats = {"elf": 0, "files": 0, "bytes": 0}
    for p in sorted(out_root.rglob("*")):
        if p.is_symlink():
            errors.append(f"{p.relative_to(out_root)}: a symlink (bundles hold regular files only)")
            continue
        if not p.is_file():
            continue
        rel = p.relative_to(out_root).as_posix()
        stats["files"] += 1
        stats["bytes"] += p.stat().st_size
        top = rel.split("/")[0]
        if len(rel.encode()) > 512 or any(seg in ("", ".", "..") for seg in rel.split("/")):
            errors.append(f"{rel}: path not valid in a bundle (runtime/open/bundle.rs valid_rel_path)")
        if not is_elf(p):
            if top in ("bin", "libexec", "lib"):
                errors.append(f"{rel}: not an ELF file in {top}/")
            continue
        stats["elf"] += 1
        try:
            e = Elf(p)
        except PackError as why:
            errors.append(f"{rel}: {why}".replace(str(p) + ": ", ""))
            continue
        program = top in ("bin", "libexec")
        mode = p.stat().st_mode
        if program and not mode & 0o111:
            errors.append(f"{rel}: executable without an execute bit")
        if e.e_type != ET_DYN:
            errors.append(f"{rel}: ELF type {e.e_type}, not position independent (ET_DYN)")
        if e.interp is not None:
            if not program:
                errors.append(f"{rel}: a library with PT_INTERP {e.interp!r}")
            elif e.interp_raw != LOADER.encode() + b"\0":
                errors.append(f"{rel}: PT_INTERP {e.interp!r}, the runtime accepts only {LOADER}")
        elif program and e.dynamic and e.needed():
            errors.append(f"{rel}: needs libraries but has no PT_INTERP")
        loads = e.loads()
        if not loads:
            errors.append(f"{rel}: no loadable segments")
        if len(loads) > MAX_SEGMENTS:
            errors.append(f"{rel}: {len(loads)} PT_LOAD segments, the runtime takes at most {MAX_SEGMENTS}")
        if any(s[1] & PF_W and s[1] & PF_X for s in loads):
            errors.append(f"{rel}: a segment is writable and executable (W^X)")
        if any(s[2] + s[4] > len(e.data) or s[4] > s[5] for s in loads):
            errors.append(f"{rel}: a segment lies outside the file")
        if e.mixed_pages():
            errors.append(f"{rel}: code shares a 4 KiB page with data (relink with -z separate-code or max-page-size=4096)")
        if e.textrel():
            errors.append(f"{rel}: text relocations (musl would need writable code; build with -fPIC)")
        if e.exec_stack():
            errors.append(f"{rel}: executable stack (link with -z noexecstack)")
        elves[rel] = e
        if e.dynamic:
            for n in e.needed():
                if n in GLIBC:
                    errors.append(f"{rel}: needs glibc's {n}")
                elif not MUSL_RESERVED.match(n) and n not in libs:
                    errors.append(f"{rel}: needs {n}, which is not in lib/")
            rp = e.runpath()
            want = wanted_runpath(rel, name)
            ok = rp == want or (top == "lib" and rp == "$ORIGIN/../lib") or (not e.needed() and rp is None)
            if not ok:
                errors.append(f"{rel}: RUNPATH {rp!r}, want {want!r}")
            if top == "lib":
                so = e.soname()
                if so and so != p.name:
                    errors.append(f"{rel}: SONAME {so!r} differs from its file name")
    if loader is not None:
        # musl binds every import against the whole global scope: the loader
        # (libc) and every library in the bundle. A symbol the phone's musl
        # lacks (the builder's musl may be newer) fails only at load time.
        provided = Elf(loader).dynsyms()[0]
        for e in elves.values():
            provided |= e.dynsyms()[0]
        for rel, e in sorted(elves.items()):
            missing = sorted(e.dynsyms()[1] - provided)
            if missing:
                shown = ", ".join(missing[:12]) + (f" and {len(missing) - 12} more" if len(missing) > 12 else "")
                errors.append(f"{rel}: imports what neither the phone's musl ({loader.name}) nor the bundle defines: {shown}")
        stats["loader"] = str(loader)
    if not (out_root / entry).is_file():
        errors.append(f"entrypoint {entry} missing")
    if stats["files"] > limits.max_entries:
        errors.append(f"{stats['files']} files, a bundle holds at most {limits.max_entries}")
    if not valid_name(name, limits):
        errors.append(f"app name {name!r}: 1-{limits.new_name} of a-z 0-9 - _ (appstore.rs valid_name, NEW_NAME)")
    if errors:
        raise PackError("bundle check failed:\n  " + "\n  ".join(errors))
    return stats


def check_blob(blob: bytes, entry: str, limits: Limits) -> int:
    """runtime/open/bundle.rs parse_header + parse_metadata, independently of vbundle.py."""
    def u32(at):
        return struct.unpack_from("<I", blob, at)[0]
    if blob[:8] != b"VBDL1\0\0\0" or u32(8) != 1:
        raise PackError("packed bundle: bad magic or version")
    count, idx_off, idx_len, man_off, man_len, ep_off, ep_len, total = (u32(16 + 4 * i) for i in range(8))
    if total != len(blob) or total > limits.max_bundle:
        raise PackError(f"packed bundle: {total} bytes; the runtime takes at most {limits.max_bundle} "
                        f"({limits.max_bundle >> 20} MiB, bundle.rs MAX_BUNDLE)")
    if not 0 < count <= limits.max_entries:
        raise PackError(f"packed bundle: {count} entries (max {limits.max_entries})")
    meta_end = max([64] + [o + n for o, n in [(idx_off, idx_len), (man_off, man_len), (ep_off, ep_len)] if n])
    if meta_end > limits.max_metadata:
        raise PackError(f"packed bundle: metadata prefix {meta_end} bytes > {limits.max_metadata} (bundle.rs MAX_METADATA)")
    if blob[ep_off:ep_off + ep_len].decode() != entry:
        raise PackError("packed bundle: wrong entrypoint")
    pos, found = idx_off, False
    for _ in range(count):
        plen, flags, _mode, off, flen = struct.unpack_from("<HHIII", blob, pos)
        path = blob[pos + 16:pos + 16 + plen].decode()
        pos += 16 + ((plen + 3) & ~3)
        if flen and (off < meta_end or off % limits.page or off + flen > total):
            raise PackError(f"packed bundle: {path} at {off:#x}+{flen} breaks bundle.rs layout rules")
        found |= path == entry
    if pos != idx_off + idx_len or not found:
        raise PackError("packed bundle: index does not parse as bundle.rs does")
    return meta_end


# ---------------------------------------------------------------------- main

def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--stage", type=Path, default=ROOT / "build/stage", help="Ladybird install prefix (libexec/, lib/, share/Lagom/)")
    ap.add_argument("--chrome", type=Path, default=ROOT / "build/chrome-target/aarch64-unknown-linux-musl/release/violet-ladybird")
    ap.add_argument("--shim", type=Path, default=ROOT / "build/shim/libviolet_webview.so")
    ap.add_argument("--res", type=Path, help="resource folder for share/Lagom/ (default stage/res or stage/share/Lagom)")
    ap.add_argument("--name", default=os.environ.get("VIOLET_APP_NAME", "ladybird-web"),
                    help="the bundle-push NAME it will be installed as (/apps/NAME); bin/'s RUNPATH names it")
    ap.add_argument("--title", default="Ladybird", help="the Home title printed in the push command")
    ap.add_argument("--entry", default="bin/ladybird")
    ap.add_argument("--manifest", type=Path, default=ROOT / "chrome/manifest.txt")
    ap.add_argument("--helpers", help="comma-separated helper names to take from stage/libexec (default: all)")
    ap.add_argument("--skip-helpers", default="ladybird-hub,ladybird-reaper",
                    help="helpers left out (default: the Qt-only hub and the macOS-only reaper; shim/violet_webview.h)")
    ap.add_argument("--include-bin", action="store_true", help="also take stage/bin's executables")
    ap.add_argument("--lib-dir", action="append", default=[], help="another folder to find DT_NEEDED libraries in")
    ap.add_argument("--extra-lib", action="append", default=[], help="a library to ship though nothing links it (dlopen)")
    ap.add_argument("--ca-bundle", type=Path)
    ap.add_argument("--bundle-root", type=Path, default=ROOT / "build/bundle-root", help="where the tree is assembled")
    ap.add_argument("--violetos", help="VioletOS checkout (default $VIOLETOS_DIR, /violetos)")
    ap.add_argument("--no-strip", action="store_true")
    ap.add_argument("--loader", type=Path, help="the phone's musl libc.so for the import check "
                    "(default build/violet-loader/lib/libc.so, which scripts/build-chrome.sh builds)")
    ap.add_argument("--check-root", type=Path, help="only check an assembled tree")
    ap.add_argument("--inspect", type=Path, help="list a packed bundle (VioletOS tools/vbundle.py --inspect)")
    ap.add_argument("-o", "--output", type=Path, default=ROOT / "out/ladybird.vbdl")
    args = ap.parse_args()

    try:
        vos = violetos_dir(args.violetos)
        vbundle = load_vbundle(vos)
        if args.inspect:
            vbundle.inspect_bundle(args.inspect)
            return 0
        limits = Limits(vos)
        if not valid_name(args.name, limits):
            raise PackError(f"--name {args.name!r}: 1-{limits.new_name} characters of a-z 0-9 - _ "
                            "(runtime/open/appstore.rs valid_name and NEW_NAME; bundle-push refuses others)")
        if args.check_root:
            stats = check_root(args.check_root, args.entry, args.name, limits, find_loader(args.loader, vos))
            print(f"ok: {args.check_root}: {stats['files']} files, {stats['elf']} ELF, {stats['bytes'] / 2**20:.1f} MiB")
            return 0

        out_root = args.bundle_root
        notes = assemble(args, out_root)
        patched = fix_runpaths(out_root, args.name)
        if not args.no_strip:
            strip_all(out_root)
        loader = find_loader(args.loader, vos)
        if loader is None:
            notes.append("import check skipped: no VioletOS musl libc.so (scripts/build-chrome.sh builds build/violet-loader)")
        stats = check_root(out_root, args.entry, args.name, limits, loader)

        manifest = args.manifest.read_text("utf-8") if args.manifest and args.manifest.is_file() else ""
        if not manifest:
            notes.append("no manifest: the app gets no capabilities (no net)")
        blob = vbundle.pack_bundle(out_root, args.entry, manifest)
        meta_end = check_blob(blob, args.entry, limits)
        if len(blob) * 2 > limits.extent:
            notes.append(f"{len(blob) >> 20} MiB: replacing an installed copy needs room for both in the "
                         f"{limits.extent >> 20} MiB app extent (uninstall first)")
        args.output.parent.mkdir(parents=True, exist_ok=True)
        tmp = args.output.with_suffix(args.output.suffix + ".tmp")
        tmp.write_bytes(blob)
        tmp.replace(args.output)
    except (PackError, subprocess.CalledProcessError, ValueError) as why:
        print(f"pack-bundle: {why}", file=sys.stderr)
        return 1

    digest = hashlib.sha256(blob).hexdigest()
    print(f"packed {args.output}: {len(blob) / 2**20:.1f} MiB ({len(blob)} bytes), {stats['files']} files "
          f"({stats['elf']} ELF), metadata {meta_end} bytes, sha256 {digest}")
    if patched:
        print(f"RUNPATH set on {len(patched)} files")
    if "loader" in stats:
        print(f"imports checked against {stats['loader']}")
    for n in notes:
        print(f"note: {n}")
    print(f"install: VIOLET_USB_PORT=3-1.2 build/moto-package \"bundle-push={args.name}:{args.title}\" < {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
