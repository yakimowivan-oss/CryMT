r"""Struct offsets CryMT reads (large displacements: the renderer object, entities) checked in another build: in every
pair of functions addrmap.py matches (same mnemonic sequence), the same instruction's memory displacement in both
builds votes 6156 offset -> other offset. Prints, for each offset literal of src\crymt ("+ 0x...", 0x400..0x80000), the
other build's offsets with their votes (same offset: unchanged; one other: moved; none: no matched use).
offcheck.py <other game dir> [modules=CryRenderD3D10.dll,Cry3DEngine.dll,...]
Run with tools\venv\Scripts\python.exe (capstone)."""
import collections
import glob
import hashlib
import os
import re
import struct
import sys

from capstone import CS_ARCH_X86, CS_MODE_64, Cs

other = sys.argv[1]
opts = dict(a.split('=', 1) for a in sys.argv[2:] if '=' in a)
mods = opts.get('modules', 'CryRenderD3D10.dll,Cry3DEngine.dll,CryAnimation.dll,CryEntitySystem.dll,CrySystem.dll').split(',')
md = Cs(CS_ARCH_X86, CS_MODE_64)
md.skipdata = True
DISP = re.compile(r'\[([a-z0-9]+)(?: \+ [a-z0-9]+\*\d)? ([+-]) 0x([0-9a-f]+)\]')

wanted = collections.defaultdict(set)
for path in glob.glob(r'D:\Games\Crysis-RE\src\crymt\**\*.*', recursive=True):
    if not path.endswith(('.cpp', '.h', '.inc')):
        continue
    for ln, line in enumerate(open(path, encoding='utf-8', errors='replace'), 1):
        code = line.split('//')[0]
        for m in re.finditer(r'\+ *0x([0-9A-Fa-f]{3,5})\b', code):
            v = int(m.group(1), 16)
            if 0x400 <= v < 0x80000:
                wanted[v].add('%s:%d' % (os.path.basename(path), ln))


def funcs(path):
    d = open(path, 'rb').read()
    pe = struct.unpack_from('<I', d, 0x3C)[0]
    nsec = struct.unpack_from('<H', d, pe + 6)[0]
    osz = struct.unpack_from('<H', d, pe + 20)[0]
    base = struct.unpack_from('<Q', d, pe + 24 + 24)[0]
    pr, ps = struct.unpack_from('<II', d, pe + 24 + 112 + 3 * 8)
    secs = [struct.unpack_from('<IIII', d, pe + 24 + osz + 40 * i + 8) for i in range(nsec)]

    def off(r):
        return next((r - va + rp for vs, va, rs, rp in secs if va <= r < va + max(vs, rs)), None)
    out = {}
    o = off(pr)
    for i in range(0, ps, 12):
        b, e, _ = struct.unpack_from('<III', d, o + i)
        if b in out:
            continue
        ins = list(md.disasm_lite(d[off(b):off(b) + (e - b)], base + b))
        out[b] = ins
    by = collections.defaultdict(list)
    for b, ins in out.items():
        by[hashlib.md5(' '.join(x[2] for x in ins).encode()).hexdigest()].append(ins)
    return by


votes = collections.defaultdict(collections.Counter)
for mod in mods:
    pa, pb = os.path.join(r'D:\Games\Crysis\Bin64', mod), os.path.join(other, 'Bin64', mod)
    if not (os.path.exists(pa) and os.path.exists(pb)):
        continue
    A, B = funcs(pa), funcs(pb)
    for h, la in A.items():
        if len(la) != 1 or len(B.get(h, [])) != 1:
            continue
        for x, y in zip(la[0], B[h][0]):
            for mx, my in zip(DISP.finditer(x[3]), DISP.finditer(y[3])):
                if 'rip' in (mx.group(1), my.group(1)):
                    continue
                dx = int(mx.group(3), 16) * (1 if mx.group(2) == '+' else -1)
                dy = int(my.group(3), 16) * (1 if my.group(2) == '+' else -1)
                if dx in wanted:
                    votes[dx][dy] += 1
moved = same = none = 0
for v in sorted(wanted):
    c = votes.get(v)
    if not c:
        none += 1
        print('%#7x  no matched use               %s' % (v, ' '.join(sorted(wanted[v])[:3])))
        continue
    top, n = c.most_common(1)[0]
    if top == v and n == sum(c.values()):
        same += 1
        continue
    moved += 1
    print('%#7x  -> %s   %s' % (v, ', '.join('%#x x%d' % kv for kv in c.most_common(3)), ' '.join(sorted(wanted[v])[:3])))
print('offsets: %d unchanged, %d moved or mixed, %d without a matched use' % (same, moved, none))
