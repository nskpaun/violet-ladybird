import struct, sys, os, glob, collections
root = sys.argv[1]; maps_dir = sys.argv[2]
def loads(path):
    with open(path, 'rb') as f:
        h = f.read(64)
        if h[:4] != b'\x7fELF':
            n = os.path.getsize(path)
            return n, n, 0, n, 0
        phoff, = struct.unpack_from('<Q', h, 32); phentsize, phnum = struct.unpack_from('<HH', h, 54)
        f.seek(phoff); ph = f.read(phentsize * phnum)
    fs = ms = rx = ro = rw = 0
    for i in range(phnum):
        p_type, p_flags, off, va, pa, filesz, memsz, al = struct.unpack_from('<IIQQQQQQ', ph, i * phentsize)
        if p_type == 1:
            fs += filesz; ms += memsz
            if p_flags & 1: rx += filesz
            elif p_flags & 2: rw += memsz
            else: ro += filesz
    return fs, ms, rx, ro, rw
union = set(); rows = []
for m in sorted(glob.glob(os.path.join(maps_dir, '*.maps'))):
    files = set()
    for line in open(m):
        parts = line.split()
        if len(parts) >= 6 and parts[5].startswith('/apps/ladybird-web/'):
            files.add(parts[5])
    tot = [0]*5
    for f in files:
        l = loads(os.path.join(root, f[len('/apps/ladybird-web/'):]) if 'violet-webview-smoke' not in f else 'build/shim/violet-webview-smoke')
        tot = [a+b for a, b in zip(tot, l)]
    union |= files
    rows.append((os.path.basename(m)[:-5], len(files), tot))
M = 1 << 20
print(f"{'process':28s} {'files':>5s} {'filesz MiB':>10s} {'code':>7s} {'rodata':>7s} {'rw mem':>7s}")
for name, n, t in rows:
    print(f"{name:28s} {n:5d} {t[0]/M:10.1f} {t[2]/M:7.1f} {t[3]/M:7.1f} {t[4]/M:7.1f}")
tot = [0]*5
per = []
for f in union:
    l = loads(os.path.join(root, f[len('/apps/ladybird-web/'):]) if 'violet-webview-smoke' not in f else 'build/shim/violet-webview-smoke'); per.append((l[0], f))
    tot = [a+b for a, b in zip(tot, l)]
print(f"{'UNION (distinct files)':28s} {len(union):5d} {tot[0]/M:10.1f} {tot[2]/M:7.1f} {tot[3]/M:7.1f} {tot[4]/M:7.1f}")
print("largest mapped files (filesz MiB):")
for s, f in sorted(per, reverse=True)[:12]:
    print(f"  {s/M:7.1f} {f}")
