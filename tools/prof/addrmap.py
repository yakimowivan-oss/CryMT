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


def vtables(pe):
    """{vtable VA: (RTTI name, COL offset)} from the MSVC x64 RTTI: type descriptor (name at +16) <- complete object
    locator (signature 0 or 1, offset, cdOffset, type descriptor RVA) <- the qword before the vtable."""
    d, base = pe.d, pe.base
    tds = {}
    for m in re.finditer(rb'\.\?AV[\x21-\x7e]+?@@\x00', d):
        o = m.start() - 16
        for name, va, vsz, rp, rs in pe.secs:
            if rp <= o < rp + rs:
                tds[o - rp + va] = m.group(0)[:-1].decode()
    cols = {}
    for name, va, vsz, rp, rs in pe.secs:
        if name not in ('.rdata', '.data'):
            continue
        for o in range(rp, rp + rs - 24, 4):
            sig, off, cd, ptd = struct.unpack_from('<IIII', d, o)
            if sig in (0, 1) and ptd in tds:
                cols[base + o - rp + va] = (tds[ptd], off)
    out = {}
    for name, va, vsz, rp, rs in pe.secs:
        if name != '.rdata':
            continue
        for o in range(rp, rp + rs - 16, 8):
            q = struct.unpack_from('<Q', d, o)[0]
            if q in cols:
                out[base + o - rp + va + 8] = cols[q]
    return out


def signature(pe_a, pe_b, x, count=12):
    """The other build's address of the code at x, by its next `count` instructions with branch targets and
    RIP-relative displacements masked; None unless exactly one match in the other build's executable sections."""
    o = pe_a.off(x - pe_a.base)
    if o is None:
        return None
    pat = b''
    for ad, n, mn, ops in list(md.disasm_lite(pe_a.d[o:o + 16 * count], x))[:count]:
        raw = pe_a.d[o + (ad - x):o + (ad - x) + n]
        if 'rip' in ops or (mn.startswith(('j', 'call')) and n >= 5):
            pat += re.escape(raw[:-4]) + b'.{4}'
        else:
            pat += re.escape(raw)
    hits = []
    for name, va, vsz, rp, rs in pe_b.secs:
        if name != '.text':
            continue
        for m in re.finditer(pat, pe_b.d[rp:rp + rs], re.S):
            hits.append(pe_b.base + va + m.start())
            if len(hits) > 1:
                return None
    return hits[0] if hits else None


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
    vt_a, vt_b = vtables(a), vtables(b)
    entries_a = collections.defaultdict(list)  # function -> [(vtable, slot)]
    text_a = [(va, va + vsz) for name, va, vsz, rp, rs in a.secs if name == '.text']
    for v in vt_a:
        for slot in range(400):
            o = a.off(v - a.base + 8 * slot)
            if o is None:
                break
            q = struct.unpack_from('<Q', a.d, o)[0]
            if not any(lo <= q - a.base < hi for lo, hi in text_a):
                break
            entries_a[q].append((v, slot))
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
        if new is None and sec == '.rdata' and x not in vt_a:
            # inside a vtable: the same slot of the same class's vtable
            starts = [v for v in vt_a if v < x <= v + 8 * 400]
            if starts:
                v = max(starts)
                cands = [w for w, k in vt_b.items() if k == vt_a[v]]
                if len(cands) == 1 and (x - v) % 8 == 0:
                    new, how = cands[0] + (x - v), 'data rtti slot %d of %s' % ((x - v) // 8, vt_a[v][0])
        if new is None and sec == '.text' and x in entries_a:
            # a function some vtable holds: the same slot of the same class's vtable in the other build
            got = collections.Counter()
            for v, slot in entries_a[x]:
                cands = [w for w, k in vt_b.items() if k == vt_a[v]]
                if len(cands) == 1:
                    got[struct.unpack_from('<Q', b.d, b.off(cands[0] - b.base + 8 * slot))[0]] += 1
            if len(got) == 1:
                new, how = next(iter(got)), 'code vtable entry (%d vtables)' % len(entries_a[x])
        if new is None and sec == '.rdata' and x in vt_a:
            key = vt_a[x]
            cands = [v for v, k in vt_b.items() if k == key]
            if len(cands) == 1:
                new, how = cands[0], 'data rtti %s' % key[0]
            else:
                how = 'data: vtable %s, %d in the other build' % (key[0], len(cands))
        if new is None and sec == '.text':
            s = signature(a, b, x)
            if s is not None:
                new, how = s, 'code signature'
        if new is None and not f and not how.startswith('data: vtable'):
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
# manual=<tsv>: module, 6156 address, other address, why - for what the matching cannot find (checked by hand).
if opts.get('manual'):
    manual = {int(p[1], 16): (int(p[2], 16), p[3]) for p in (l.rstrip('\n').split('\t') for l in open(opts['manual'])) if len(p) >= 4}
    results = [(m, x, manual[x][0], manual[x][1], s, w) if new is None and x in manual else (m, x, new, how, s, w)
               for m, x, new, how, s, w in results]
out = opts.get('out')
if out:
    with open(out, 'w') as f:
        for mod, x, new, how, sec, where in results:
            f.write('%s\t%X\t%s\t%s\t%s\t%s\n' % (mod, x, '%X' % new if new else '-', how, sec, ' '.join(where)))
missing = [r for r in results if r[2] is None]
print('total %d, mapped %d, not mapped %d' % (len(results), len(results) - len(missing), len(missing)))
