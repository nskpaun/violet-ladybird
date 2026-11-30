#!/usr/bin/env python3
"""Collect dynamic ELF closure and pack a deterministic 4 KiB-aligned VioletOS VBDL1 bundle."""

from __future__ import annotations

import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

MAGIC = b"VBDL1\0\0\0"
VERSION = 1
HEADER_SIZE = 64
PAGE_ALIGN = 4096
FLAG_REG = 0
FLAG_EXEC = 1

SKIP_SONAMES = {
    "libc.musl-aarch64.so.1",
    "ld-musl-aarch64.so.1",
    "linux-vdso.so.1",
}


def align(n: int, boundary: int) -> int:
    return (n + boundary - 1) & ~(boundary - 1)


def valid_rel_path(path: str) -> bool:
    if not path or len(path) > 512 or path.startswith("/") or path.endswith("/") or "\0" in path:
        return False
    return all(seg and seg not in (".", "..") for seg in path.split("/"))


def ldd_deps(binary: Path, extra_lib_dirs: list[Path]) -> dict[str, Path]:
    env = os.environ.copy()
    if extra_lib_dirs:
        ld = ":".join(str(d) for d in extra_lib_dirs)
        env["LD_LIBRARY_PATH"] = f"{ld}:{env.get('LD_LIBRARY_PATH', '')}".rstrip(":")
    proc = subprocess.run(["ldd", str(binary)], capture_output=True, text=True, env=env)
    deps: dict[str, Path] = {}
    for line in proc.stdout.splitlines():
        m = re.search(r"^\s*([^\s]+)\s+=>\s+(/[^\s]+)", line)
        if not m:
            continue
        soname, target = m.group(1), Path(m.group(2))
        if soname in SKIP_SONAMES or target.name in SKIP_SONAMES:
            continue
        if target.exists():
            deps[soname] = target.resolve()
    return deps


def stage_tree(stage: Path, build_dir: Path, chrome_bin: Path, res_dir: Path | None) -> None:
    if stage.exists():
        shutil.rmtree(stage)
    (stage / "bin").mkdir(parents=True)
    (stage / "libexec").mkdir(parents=True)
    (stage / "lib").mkdir(parents=True)

    # Copy main entrypoint
    dst_chrome = stage / "bin" / "ladybird"
    shutil.copy2(chrome_bin, dst_chrome)
    os.chmod(dst_chrome, 0o755)

    # Copy Ladybird helper executables
    libexec_src = build_dir / "libexec"
    bins: list[Path] = [dst_chrome]
    for helper in ("WebContent", "RequestServer", "ImageDecoder"):
        src = libexec_src / helper
        if src.exists():
            dst = stage / "libexec" / helper
            shutil.copy2(src, dst)
            os.chmod(dst, 0o755)
            bins.append(dst)

    # Compute transitive shared library closure
    extra_lib_dirs = [build_dir / "lib", build_dir / "lib64"]
    seen: dict[str, Path] = {}
    queue = list(bins)
    while queue:
        cur = queue.pop()
        for soname, real in ldd_deps(cur, extra_lib_dirs).items():
            if soname not in seen:
                seen[soname] = real
                queue.append(real)

    for soname, real in sorted(seen.items()):
        dst = stage / "lib" / soname
        shutil.copy2(real, dst)
        os.chmod(dst, 0o755)

    # Patch RPATH and strip binaries + shared libraries
    for elf in list(bins) + sorted((stage / "lib").iterdir()):
        rpath = "$ORIGIN/../lib" if elf.parent.name in ("bin", "libexec") else "$ORIGIN"
        subprocess.run(["patchelf", "--set-rpath", rpath, str(elf)], check=True)
        subprocess.run(["strip", "--strip-unneeded", str(elf)], check=False)

    # Copy Ladybird resources + CA bundle
    if res_dir and res_dir.exists():
        shutil.copytree(res_dir, stage / "res", symlinks=False)
    ca = Path("/etc/ssl/certs/ca-certificates.crt")
    if ca.exists():
        (stage / "res" / "ssl").mkdir(parents=True, exist_ok=True)
        shutil.copy2(ca, stage / "res" / "ssl" / "cacert.pem")


def pack_bundle(root: Path, entry: str, manifest_text: str) -> bytes:
    if not valid_rel_path(entry):
        raise ValueError(f"invalid entrypoint path: {entry!r}")
    files: list[tuple[str, int, bytes]] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        filenames.sort()
        for name in filenames:
            full = Path(dirpath) / name
            if full.is_symlink():
                full = full.resolve()
            rel = (Path(dirpath) / name).relative_to(root).as_posix()
            if not valid_rel_path(rel):
                raise ValueError(f"invalid relative path: {rel!r}")
            st = full.stat()
            mode = 0o100000 | (st.st_mode & 0o777)
            files.append((rel, mode, full.read_bytes()))
    files.sort(key=lambda item: item[0])
    if not files:
        raise ValueError("bundle directory has no files")
    if not any(rel == entry for rel, _, _ in files):
        raise ValueError(f"entrypoint {entry!r} not found under {root}")

    ep_bytes = entry.encode("utf-8")
    manifest_bytes = manifest_text.encode("utf-8")

    entry_path_offset = HEADER_SIZE
    entry_path_len = len(ep_bytes)
    manifest_offset = align(entry_path_offset + entry_path_len, 4)
    manifest_len = len(manifest_bytes)
    index_offset = align(manifest_offset + manifest_len, 4)

    index_len = sum(16 + align(len(rel.encode("utf-8")), 4) for rel, _, _ in files)
    meta_end = index_offset + index_len
    cursor = align(meta_end, PAGE_ALIGN)

    offsets: list[int] = []
    for _, _, data in files:
        if not data:
            offsets.append(0)
        else:
            offsets.append(cursor)
            cursor = align(cursor + len(data), PAGE_ALIGN)
    total_size = cursor

    out = bytearray(total_size)
    struct.pack_into(
        "<8s10I",
        out,
        0,
        MAGIC,
        VERSION,
        0,
        len(files),
        index_offset,
        index_len,
        manifest_offset,
        manifest_len,
        entry_path_offset,
        entry_path_len,
        total_size,
    )
    out[entry_path_offset : entry_path_offset + entry_path_len] = ep_bytes
    if manifest_bytes:
        out[manifest_offset : manifest_offset + manifest_len] = manifest_bytes

    pos = index_offset
    for (rel, mode, data), off in zip(files, offsets):
        rel_b = rel.encode("utf-8")
        flags = FLAG_EXEC if (mode & 0o111) else FLAG_REG
        struct.pack_into("<HHIII", out, pos, len(rel_b), flags, mode, off, len(data))
        pos += 16
        out[pos : pos + len(rel_b)] = rel_b
        pos += align(len(rel_b), 4)
        if data:
            out[off : off + len(data)] = data

    return bytes(out)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", type=Path, default=Path("build/ladybird-release"))
    ap.add_argument("--chrome", type=Path, default=Path("chrome/target/aarch64-alpine-linux-musl/release/violet-ladybird"))
    ap.add_argument("--res", type=Path, default=Path("build/ladybird-release/share/Lagom"))
    ap.add_argument("--stage", type=Path, default=Path("build/stage"))
    ap.add_argument("--manifest", type=Path, default=Path("manifest.txt"))
    ap.add_argument("-o", "--output", type=Path, default=Path("out/ladybird.vbdl"))
    args = ap.parse_args()

    stage_tree(args.stage, args.build_dir, args.chrome, args.res)
    manifest_text = args.manifest.read_text() if args.manifest.exists() else ""
    blob = pack_bundle(args.stage, "bin/ladybird", manifest_text)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(blob)
    digest = hashlib.sha256(blob).hexdigest()
    print(f"packed {args.output}: {len(blob) / (1024 * 1024):.2f} MiB ({len(blob)} bytes), sha256={digest[:16]}...")


if __name__ == "__main__":
    main()
