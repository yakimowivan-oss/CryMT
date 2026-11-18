r"""Maps Crysis 6156 addresses to another build of the same modules (Crysis Wars 6729, Warhead) by matching functions.
addrmap.py <other game dir> [addresses file | -src] [out=<tsv>]
Code: the 6156 .pdata function holding the address is matched to the other build's function with the same instruction
mnemonic sequence (unique in both builds); the address moves to the same instruction index (+ the offset inside it).
Data (globals, vtables, strings, tables): every matched function pair votes - an instruction of the 6156 function that
references X (RIP-relative) and the same instruction in the other build referencing X' say X -> X'; the address takes
the vote of its own value, or of the item it lies in (X' + (A - X)) within 0x100 bytes.
-src: the addresses are the 0x3xxxxxxx literals of src\crymt (comment lines left out).
Run with tools\venv\Scripts\python.exe (capstone)."""
import bisect
import collections
import glob
import hashlib
import os
import re
import struct
import sys

from capstone import CS_ARCH_X86, CS_MODE_64, Cs

ROOT = r'D:\Games\Crysis-RE'
MODULES = ['CrySystem.dll', 'CryRenderD3D10.dll', 'Cry3DEngine.dll', 'CryAnimation.dll', 'CryAction.dll', 'CryEntitySystem.dll',
           'CryGame.dll', 'CryInput.dll', 'CryPhysics.dll', 'CryAISystem.dll', 'CryScriptSystem.dll', 'CryNetwork.dll']
other = sys.argv[1]
opts = dict(a.split('=', 1) for a in sys.argv[2:] if '=' in a)
md = Cs(CS_ARCH_X86, CS_MODE_64)
md.skipdata = True
RIP = re.compile(r'\[rip ([+-]) 0x([0-9a-f]+)\]')


class Pe:
    def __init__(self, path):
        d = open(path, 'rb').read()
        self.d = d
        pe = struct.unpack_from('<I', d, 0x3C)[0]
        nsec = struct.unpack_from('<H', d, pe + 6)[0]
        optsize = struct.unpack_from('<H', d, pe + 20)[0]
        opt = pe + 24
        self.base = struct.unpack_from('<Q', d, opt + 24)[0]
        self.size = struct.unpack_from('<I', d, opt + 56)[0]
        self.secs = []
        for i in range(nsec):
            name = d[opt + optsize + 40 * i:opt + optsize + 40 * i + 8].rstrip(b'\0').decode(errors='replace')
            vs, va, rs, rp = struct.unpack_from('<IIII', d, opt + optsize + 40 * i + 8)
            self.secs.append((name, va, max(vs, rs), rp, rs))
        pr, ps = struct.unpack_from('<II', d, opt + 112 + 3 * 8)
        funcs = {}
        o = self.off(pr)
        for i in range(0, ps, 12):
            b, e, _ = struct.unpack_from('<III', d, o + i)
            if b not in funcs or funcs[b] < e:
                funcs[b] = e
        self.funcs = sorted(funcs.items())
        self.starts = [f[0] for f in self.funcs]
        self.cache = {}

    def off(self, rva):
        for name, va, vsz, rp, rs in self.secs:
            if va <= rva < va + vsz:
                return rva - va + rp if rva - va < rs else None
        return None

    def section(self, rva):
        for name, va, vsz, rp, rs in self.secs:
            if va <= rva < va + vsz:
                return name
        return None

    def func_at(self, rva):
        i = bisect.bisect_right(self.starts, rva) - 1
        if i >= 0 and self.funcs[i][0] <= rva < self.funcs[i][1]:
            return self.funcs[i]
        return None

    def insns(self, b, e):
        if b not in self.cache:
            o = self.off(b)
            code = self.d[o:o + (e - b)] if o is not None else b''
            self.cache[b] = list(md.disasm_lite(code, self.base + b))
        return self.cache[b]

    def fingerprint(self, b, e):
        return hashlib.md5(' '.join(x[2] for x in self.insns(b, e)).encode()).hexdigest()


def refs(insns):
    out = []
    for i, (a, n, mn, ops) in enumerate(insns):
        m = RIP.search(ops)
        if m:
            disp = int(m.group(2), 16) * (1 if m.group(1) == '+' else -1)
            out.append((i, a + n + disp))
    return out


def addresses():
    src = opts.get('src')
    if len(sys.argv) > 2 and not sys.argv[2].startswith('-') and '=' not in sys.argv[2]:
        return sorted({int(x, 16) for x in open(sys.argv[2]).read().split()})
    found = collections.defaultdict(set)
    for path in glob.glob(os.path.join(ROOT, 'src', 'crymt', '**', '*.*'), recursive=True):
        if not path.endswith(('.cpp', '.h', '.inc')):
            continue
        for ln, line in enumerate(open(path, encoding='utf-8', errors='replace'), 1):
            code = line.split('//')[0]
            for m in re.finditer(r'0x(3[0-9A-Fa-f]{7})\b', code):
                found[int(m.group(1), 16)].add('%s:%d' % (os.path.basename(path), ln))
    return found


wanted = addresses()
results = []
for mod in MODULES:
    pa, pb = os.path.join(r'D:\Games\Crysis\Bin64', mod), os.path.join(other, 'Bin64', mod)
    if not (os.path.exists(pa) and os.path.exists(pb)):
        continue
    a, b = Pe(pa), Pe(pb)
    mine = [x for x in wanted if a.base <= x < a.base + a.size]
    if not mine:
        continue
    fa = collections.defaultdict(list)
    for s, e in a.funcs:
        fa[a.fingerprint(s, e)].append((s, e))
    fb = collections.defaultdict(list)
    for s, e in b.funcs:
        fb[b.fingerprint(s, e)].append((s, e))
    pairs = {}
    for h, lst in fa.items():
        if len(lst) == 1 and len(fb.get(h, [])) == 1:
            pairs[lst[0][0]] = (lst[0], fb[h][0])
    # Changed functions: the linker keeps the functions' order, so one between two matched neighbours whose gap holds
    # the same number of functions in both builds is its counterpart; its instructions are aligned by equal mnemonic runs.
    import difflib
    order_a = {s: i for i, (s, e) in enumerate(a.funcs)}
    order_b = {s: i for i, (s, e) in enumerate(b.funcs)}
    matched = sorted((order_a[fa_[0]], order_b[fb_[0]]) for fa_, fb_ in pairs.values())
    near = {}  # 6156 function start -> (other build's function, {6156 insn index: other insn index})
    for k in range(len(matched) - 1):
        (a0, b0), (a1, b1) = matched[k], matched[k + 1]
        if a1 - a0 == b1 - b0 and 1 < a1 - a0 < 50:
            for j in range(1, a1 - a0):
                fa_, fb_ = a.funcs[a0 + j], b.funcs[b0 + j]
                ia, ib = a.insns(*fa_), b.insns(*fb_)
                sm = difflib.SequenceMatcher(None, [x[2] for x in ia], [x[2] for x in ib], autojunk=False)
                if sm.ratio() < 0.6:
                    continue
                idx = {}
                for tag, i1, i2, j1, j2 in sm.get_opcodes():
                    if tag == 'equal':
                        for t in range(i2 - i1):
                            idx[i1 + t] = j1 + t
                near[fa_[0]] = (fb_, idx)
    votes = collections.defaultdict(collections.Counter)
    for (sa, ea), (sb, eb) in pairs.values():
        ia, ib = a.insns(sa, ea), b.insns(sb, eb)
        ra, rb = dict(refs(ia)), dict(refs(ib))
        for i, x in ra.items():
            if i in rb:
                votes[x][rb[i]] += 1
    for sa, ((sb, eb), idx) in near.items():
        ia, ib = a.insns(sa, a.funcs[order_a[sa]][1]), b.insns(sb, eb)
        rb = dict(refs(ib))
        for i, x in refs(ia):
            if i in idx and idx[i] in rb:
                votes[x][rb[idx[i]]] += 1
    vkeys = sorted(votes)
    n_code = n_data = 0
    for x in sorted(mine):
        rva = x - a.base
        sec = a.section(rva)
        new, how = None, ''
        f = a.func_at(rva)
        if f and f[0] in pairs:
            (sa, ea), (sb, eb) = pairs[f[0]]
            ia, ib = a.insns(sa, ea), b.insns(sb, eb)
            for i, (ad, n, mn, ops) in enumerate(ia):
                if ad <= x < ad + n:
                    new, how = ib[i][0] + (x - ad), 'code'
                    break
        elif f and f[0] in near:
            (sb, eb), idx = near[f[0]]
            ia, ib = a.insns(*f), b.insns(sb, eb)
            how = 'code: changed, the instruction not in an equal run'
            for i, (ad, n, mn, ops) in enumerate(ia):
                if ad <= x < ad + n:
                    if i in idx:
                        new, how = ib[idx[i]][0] + (x - ad), 'code aligned'
                    break
        elif f:
            how = 'code: function changed, no counterpart'
        if new is None and not f:
            if x in votes:
                top_, cnt_ = votes[x].most_common(1)[0]
                new, how = top_, 'data %d of %d votes' % (cnt_, sum(votes[x].values()))
            else:
                i = bisect.bisect_right(vkeys, x) - 1
                if i >= 0 and x - vkeys[i] < 0x100:
                    k = vkeys[i]
                    new, how = votes[k].most_common(1)[0][0] + (x - k), 'data near %X' % k
                else:
                    how = 'data: no reference in matched functions'
        if new is not None:
            n_code += how.startswith("code")
            n_data += how.startswith('data')
        results.append((mod, x, new, how, sec, sorted(wanted[x])[:3] if isinstance(wanted, dict) else []))
    print('%-20s %4d addresses: %3d code mapped, %3d data mapped, %3d not; matched functions %d of %d' % (
        mod, len(mine), n_code, n_data, len(mine) - n_code - n_data, len(pairs), len(a.funcs)))
out = opts.get('out')
if out:
    with open(out, 'w') as f:
        for mod, x, new, how, sec, where in results:
            f.write('%s\t%X\t%s\t%s\t%s\t%s\n' % (mod, x, '%X' % new if new else '-', how, sec, ' '.join(where)))
missing = [r for r in results if r[2] is None]
print('total %d, mapped %d, not mapped %d' % (len(results), len(results) - len(missing), len(missing)))
