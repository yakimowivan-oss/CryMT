r"""Where a thread's time goes in a benchmark's second pass, as a call tree (CrySampler2 samples + CRYMT_FRAMELOG frames).
main_tree.py <prefix: logs\prof3\<tag>> [thread=0] [root=<substring of a named frame>] [depth=3] [top=8] [min=0.05]
Engine frames are named from the Ghidra tables (logs\dump\funcs, FUN_<address> or a name), CryMT's from llvm-nm.
Each node: inclusive ms per frame of the pass; children = the next named frame below it in the stacks."""
import bisect
import glob
import os
import subprocess
import sys
from collections import Counter, defaultdict

opts = dict(a.split('=', 1) for a in sys.argv[2:] if '=' in a)
prefix = sys.argv[1]
thread = opts.get('thread', '0')
root = opts.get('root', '')
depth = int(opts.get('depth', 3))
top = int(opts.get('top', 8))
minms = float(opts.get('min', 0.05))

F = {}
for path in glob.glob(r'D:\Games\Crysis-RE\logs\dump\funcs\*.funcs.txt'):
    mod = os.path.basename(path)[:-len('.funcs.txt')]
    base = int(open(path).readline().split()[0], 16) & ~0xFFFF
    rows = []
    for line in open(path):
        p = line.split()
        if len(p) >= 3:
            rows.append((int(p[0], 16) - base, int(p[1], 16), p[2], base))
    rows.sort()
    F[mod] = ([r[0] for r in rows], rows)
nm = subprocess.run([r'D:\Games\Crysis-RE\tools\llvm\bin\llvm-nm.exe', '--demangle', '--defined-only', r'D:\Games\Crysis-RE\build\CryMT.dll'],
                    capture_output=True, text=True).stdout
syms = sorted((int(p[0], 16) - 0x180000000, p[2].strip()) for p in (l.split(None, 2) for l in nm.splitlines()) if len(p) == 3 and p[1] in 'tT')
skeys = [s[0] for s in syms]
cache = {}


def name(f):
    if f in cache:
        return cache[f]
    out = None
    if f.startswith('CryMT.dll!+0x'):
        rva = int(f[13:], 16)
        i = bisect.bisect_right(skeys, rva) - 1
        out = 'CryMT ' + (syms[i][1].split('(')[0].replace('dx12::(anonymous namespace)::', '').replace('(anonymous namespace)::', '') if i >= 0 else f)
    else:
        for mod, (a, rows) in F.items():
            if f.startswith(mod + '!+0x'):
                off = int(f.split('+0x')[1], 16)
                i = bisect.bisect_right(a, off) - 1
                if i >= 0 and off <= rows[i][0] + max(rows[i][1], 1):
                    nmx = rows[i][2]
                    out = '%s %s' % (mod.split('.')[0].replace('Cry', ''), nmx if not nmx.startswith('FUN_') else 'FUN_%08X' % (rows[i][0] + rows[i][3]))
                break
        if out is None and '!' in f and not f.startswith(('ntdll', 'KERNEL', 'KERNELBASE')):
            out = f.split('!')[0]
    cache[f] = out
    return out


toks = open(prefix + '.frames.txt').read().split()
freq = int(toks[1])
stamps = [int(x) for x in toks[2:]]
dur = [(stamps[i + 1] - stamps[i]) * 1000.0 / freq for i in range(len(stamps) - 1)]
start = max((i for i in range(min(len(dur), 50)) if dur[i] > 100), default=-1) + 1
n = len(dur) - start
cut = max(range(start + int(n * 0.35), start + int(n * 0.65)), key=lambda i: dur[i])
t0, t1 = stamps[cut + 30], stamps[len(stamps) - 5]
frames = len(stamps) - 5 - (cut + 30)
stacks = []
for line in open(prefix + '.samples.txt'):
    p = line.rstrip('\n').split('\t')
    if len(p) < 3 or p[0] != thread:
        continue
    t = int(p[1])
    if t0 <= t < t1:
        named = [x for x in (name(f) for f in p[2].split(';')) if x]
        # CryMT's frames between engine calls are its hooks (their names from the symbol table are unreliable): left out;
        # CryMT as the leaf is its own work or its waits (spins).
        named = [x for i, x in enumerate(named) if not x.startswith('CryMT') or i == len(named) - 1]
        if named and named[-1].startswith('CryMT'):
            named[-1] = 'CryMT (own code / waits)'
        dedup = [x for i, x in enumerate(named) if i == 0 or x != named[i - 1]]
        stacks.append(dedup)
period = (t1 - t0) / freq * 1000.0
per = period / frames / max(1, len(stacks))  # ms per frame per sample
print(f'pass 2: {frames} frames, {period / frames:.2f} ms/frame, thread {thread}: {len(stacks)} samples ({per * len(stacks):.2f} ms/frame)')


def tree(paths, level, label):
    kids = Counter()
    rest = defaultdict(list)
    for s in paths:
        if s:
            kids[s[0]] += 1
            rest[s[0]].append(s[1:])
    self_ms = (len(paths) - sum(kids.values())) * per
    if level > 0 and self_ms >= minms:
        print('  ' * level + f'{self_ms:6.2f}  (itself)')
    for k, v in kids.most_common(top):
        if v * per < minms:
            break
        print('  ' * level + f'{v * per:6.2f}  {k[:100]}')
        if level < depth:
            tree(rest[k], level + 1, k)


if root:
    sub = []
    for s in stacks:
        idx = next((i for i, x in enumerate(s) if root in x), None)
        if idx is not None:
            sub.append(s[idx + 1:])
    print(f'{len(sub) * per:6.2f}  {root} (inclusive)')
    tree(sub, 1, root)
else:
    tree(stacks, 0, '')
