import re, sys, os, collections
d = sys.argv[1]
files = {int(f.split('.')[-1]): os.path.join(d, f) for f in os.listdir(d) if f.startswith('trace.')}
line_re = re.compile(r'^\d\d:\d\d:\d\d\.\d+ (\w+)\((.*)')
ret_re = re.compile(r'= (-?\w+)(?: (E[A-Z0-9]+))?')
parent = {}      # tid -> tgid owner tid (for threads)
exe = {}
counts = {}
errs = {}
procfs = {}
for tid, path in files.items():
    c = collections.Counter(); e = collections.Counter(); pf = collections.Counter()
    for line in open(path, errors='replace'):
        m = line_re.match(line)
        if not m:
            continue
        name, rest = m.groups()
        c[name] += 1
        r = ret_re.search(rest.rsplit(')', 1)[-1] if ')' in rest else rest)
        tail = rest[rest.rfind('= '):] if '= ' in rest else ''
        em = re.search(r'= -1 (E[A-Z0-9]+)', tail)
        if em:
            e[(name, em.group(1))] += 1
        if name in ('clone', 'clone3') and 'CLONE_THREAD' in rest:
            rm = re.search(r'= (\d+)\s*$', rest.strip())
            if rm:
                parent[int(rm.group(1))] = tid
        if name == 'execve' and re.search(r'= 0\s*$', rest.strip()):
            exe[tid] = rest.split('"')[1]
        if name in ('openat', 'open', 'readlinkat', 'readlink', 'statx', 'newfstatat', 'access', 'faccessat', 'faccessat2'):
            pm = re.search(r'"(/proc/[^"]*|/sys/[^"]*|/dev/[^"]*|/etc/[^"]*)"', rest)
            if pm:
                p = re.sub(r'/proc/\d+', '/proc/PID', pm.group(1))
                pf[(name, p, 'ERR ' + em.group(1) if em else 'ok')] += 1
    counts[tid] = c; errs[tid] = e; procfs[tid] = pf
def root(t):
    while t in parent: t = parent[t]
    return t
groups = collections.defaultdict(list)
for t in files: groups[root(t)].append(t)
out = []
total = collections.Counter()
for r in sorted(groups):
    c = collections.Counter(); e = collections.Counter(); pf = collections.Counter()
    for t in groups[r]:
        c.update(counts[t]); e.update(errs[t]); pf.update(procfs[t])
    total.update(c)
    name = os.path.basename(exe.get(r, '?'))
    out.append(f"=== process {name} (pid {r}, {len(groups[r])} threads, {sum(c.values())} syscalls)")
    for k, v in sorted(c.items(), key=lambda x: (-x[1], x[0])):
        out.append(f"  {k:24s} {v}")
    if e:
        out.append("  -- failed calls (syscall errno count):")
        for (k, en), v in sorted(e.items(), key=lambda x: -x[1]):
            out.append(f"     {k:22s} {en:14s} {v}")
    if pf:
        out.append("  -- /proc /sys /dev /etc paths:")
        for (k, p, st), v in sorted(pf.items()):
            out.append(f"     {k:12s} {p:50s} {st} x{v}")
hdr = ["Syscalls of one violet-webview-smoke run loading https://example.com from the bundle tree (/apps/ladybird-web),",
       "aarch64 Linux (Colima), env -i HOME=/data/ladybird-web, strace -ff; threads folded into their process.",
       f"=== all processes: {len(total)} distinct syscalls"]
hdr += [f"  {k:24s} {v}" for k, v in sorted(total.items(), key=lambda x: (-x[1], x[0]))]
open(sys.argv[2], 'w').write("\n".join(hdr + out) + "\n")
print("\n".join(hdr[:3]))
