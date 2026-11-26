import bisect, collections, subprocess, sys
# Source lines of one CryMT function on one CrySampler2 thread: self samples by their address, and time spent below it
# by the call site (the return address inside the function), ms per frame. Needs a -g build with the same layout.
# lines.py <prefix> <thread> <function substring> <sym dll>
prefix, thread, want, symdll = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
tools = r'D:\Games\Crysis-RE\tools\llvm\bin'
nm = subprocess.run([tools + r'\llvm-nm.exe', '--demangle', symdll], capture_output=True, text=True).stdout
syms = sorted((int(p[0], 16) - 0x180000000, p[2]) for p in (l.split(' ', 2) for l in nm.splitlines()) if len(p) == 3 and p[1] in 'tT')
addrs = [a for a, _ in syms]
lo = next(a for a, n in syms if want in n)
hi = addrs[bisect.bisect_right(addrs, lo)]
fr = open(prefix + '.frames.txt').read().split()
freq = int(fr[1]); stamps = [int(x) for x in fr[2:]]
mine = [p for p in (l.rstrip('\n').split('\t') for l in open(prefix + '.samples.txt')) if len(p) >= 3 and int(p[0]) == thread]
t0, t1 = int(mine[0][1]), int(mine[-1][1])
nfr = max(1, bisect.bisect_right(stamps, t1) - bisect.bisect_left(stamps, t0) - 1)
ms = (t1 - t0) / freq * 1000.0 / len(mine) / nfr
selfc, callc = collections.Counter(), collections.Counter()
for p in mine:
    st = [f for f in p[2].split(';') if f and f != '?']
    for i in range(len(st) - 1, -1, -1):
        f = st[i]
        if f.startswith('CryMT.dll!+0x'):
            off = int(f[13:], 16)
            if lo <= off < hi:
                (selfc if i == len(st) - 1 else callc)[off] += 1
                break
allofs = sorted(set(selfc) | set(callc))
inp = '\n'.join('0x%x' % (0x180000000 + o - (0 if o in selfc else 1)) for o in allofs) + '\n'
out = subprocess.run([tools + r'\llvm-symbolizer.exe', '--obj=' + symdll, '--inlining', '--demangle'],
                     input=inp, capture_output=True, text=True).stdout
blocks = out.strip().split('\n\n')
where = {}
for o, b in zip(allofs, blocks):
    ls = [l for l in b.split('\n') if l.strip()]
    # pairs: function, file:line:col (innermost first)
    pairs = [(ls[k], ls[k + 1]) for k in range(0, len(ls) - 1, 2)]
    fn, loc = pairs[0] if pairs else ('?', '?')
    loc = loc.split('\\')[-1].rsplit(':', 1)[0]
    fn = fn.replace('dx12::(anonymous namespace)::', '').replace('(anonymous namespace)::', '')
    where[o] = '%s  [%s]' % (loc, fn[:70])
for title, c in (('self', selfc), ('below (call site)', callc)):
    agg = collections.Counter()
    for o, n in c.items():
        agg[where.get(o, '?')] += n
    print('%s: %.2f ms a frame' % (title, sum(c.values()) * ms))
    for k, v in agg.most_common(22):
        print('  %6.2f ms  %s' % (v * ms, k))

