import bisect, collections, subprocess, sys
# Direct callees (and self time) of one function on one CrySampler2 thread, ms per frame. Stacks are root-first.
# callees.py <prefix> <thread> <function substring> [dll]
prefix, thread, want = sys.argv[1], int(sys.argv[2]), sys.argv[3]
dll = sys.argv[4] if len(sys.argv) > 4 else r'D:\Games\Crysis\CryMT\CryMT.dll'
nm = subprocess.run([r'D:\Games\Crysis-RE\tools\llvm\bin\llvm-nm.exe', '--demangle', dll], capture_output=True, text=True).stdout
syms = sorted((int(p[0], 16) - 0x180000000, p[2]) for p in (l.split(' ', 2) for l in nm.splitlines()) if len(p) == 3 and p[1] in 'tT')
addrs = [a for a, _ in syms]

def name(f):
    if f.startswith('CryMT.dll!+0x'):
        i = bisect.bisect_right(addrs, int(f[13:], 16)) - 1
        if i >= 0:
            n = syms[i][1]
            n = n.replace('dx12::(anonymous namespace)::', '').replace('(anonymous namespace)::', '')
            return n[:90]
    return f

fr = open(prefix + '.frames.txt').read().split()
freq = int(fr[1]); stamps = [int(x) for x in fr[2:]]
mine = [p for p in (l.rstrip('\n').split('\t') for l in open(prefix + '.samples.txt')) if len(p) >= 3 and int(p[0]) == thread]
t0, t1 = int(mine[0][1]), int(mine[-1][1])
nfr = max(1, bisect.bisect_right(stamps, t1) - bisect.bisect_left(stamps, t0) - 1)
ms = (t1 - t0) / freq * 1000.0 / len(mine) / nfr
c = collections.Counter(); total = 0
for p in mine:
    st = [name(f) for f in p[2].split(';') if f and f != '?']
    idx = [i for i, f in enumerate(st) if want in f]
    if not idx:
        continue
    i = idx[-1]  # the innermost occurrence
    total += 1
    c[st[i + 1] if i + 1 < len(st) else '(self)'] += 1
print('%s on thread %d: %.2f ms a frame (%d frames)' % (want, thread, total * ms, nfr))
for k, v in c.most_common(25):
    print('  %6.2f ms  %s' % (v * ms, k))
