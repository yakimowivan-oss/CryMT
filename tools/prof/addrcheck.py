r"""Compares the instructions at mapped code addresses between Crysis 6156 and another build (addrmap.py's tsv): the same
mnemonic with different operands means a struct offset, an immediate or a stack layout changed at a site CryMT uses.
addrcheck.py <other game dir> <addrmap tsv> [count=3]   (instructions compared from each address)
Run with tools\venv\Scripts\python.exe (capstone)."""
import re
import struct
import sys

from capstone import CS_ARCH_X86, CS_MODE_64, Cs

other, tsv = sys.argv[1], sys.argv[2]
count = int(next((a[6:] for a in sys.argv[3:] if a.startswith('count=')), 3))
md = Cs(CS_ARCH_X86, CS_MODE_64)


def loader(path):
    d = open(path, 'rb').read()
    pe = struct.unpack_from('<I', d, 0x3C)[0]
    n = struct.unpack_from('<H', d, pe + 6)[0]
    osz = struct.unpack_from('<H', d, pe + 20)[0]
    base = struct.unpack_from('<Q', d, pe + 24 + 24)[0]
    secs = [struct.unpack_from('<IIII', d, pe + 24 + osz + 40 * i + 8) for i in range(n)]

    def at(va, k=96):
        r = va - base
        for vs, sva, rs, rp in secs:
            if sva <= r < sva + rs:
                return d[r - sva + rp:r - sva + rp + k]
        return b''
    return at


def norm(ins):
    ops = ins.op_str
    ops = re.sub(r'\[rip [+-] 0x[0-9a-f]+\]', '[rip+X]', ops)  # RIP-relative: compared by addrmap's votes
    if ins.mnemonic.startswith(('j', 'call')):
        ops = 'T'
    return ins.mnemonic + ' ' + ops


mods = {}
diffs = same = 0
for line in open(tsv):
    p = line.rstrip('\n').split('\t')
    if len(p) < 6 or p[2] == '-' or not p[3].startswith('code'):
        continue
    mod, a6, aw, how, sec, where = p[:6]
    if mod not in mods:
        mods[mod] = (loader(r'D:\Games\Crysis\Bin64\%s' % mod), loader(r'%s\Bin64\%s' % (other, mod)))
    la, lb = mods[mod]
    x, y = int(a6, 16), int(aw, 16)
    ia = list(md.disasm(la(x), x))[:count]
    ib = list(md.disasm(lb(y), y))[:count]
    na, nb = [norm(i) for i in ia], [norm(i) for i in ib]
    if na == nb:
        same += 1
        continue
    diffs += 1
    print('%s %s -> %s (%s) %s' % (mod, a6, aw, how, where))
    for k in range(max(len(na), len(nb))):
        u, v = na[k] if k < len(na) else '-', nb[k] if k < len(nb) else '-'
        print('    %s %-40s | %s' % (' ' if u == v else '*', u, v))
print('code sites: %d same, %d differ' % (same, diffs))
