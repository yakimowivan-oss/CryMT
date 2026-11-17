r"""Where each sampled thread spends a benchmark's second pass (CrySampler2 samples + CRYMT_FRAMELOG frames of one run).
pass_threads.py <prefix: logs\prof3\<tag>> [top=12]
Per thread: share of samples by leaf module (ntdll / KERNELBASE leaves = waiting or the kernel), and the top CryMT
functions inclusive (named from build\CryMT.dll's symbols with llvm-nm), in ms per frame of the pass."""
import bisect
import subprocess
import sys
from collections import Counter, defaultdict

prefix = sys.argv[1]
top = int(next((a[4:] for a in sys.argv[2:] if a.startswith('top=')), 12))
toks = open(prefix + '.frames.txt').read().split()
freq = int(toks[1])
stamps = [int(x) for x in toks[2:]]
dur = [(stamps[i + 1] - stamps[i]) * 1000.0 / freq for i in range(len(stamps) - 1)]
start = max((i for i in range(min(len(dur), 50)) if dur[i] > 100), default=-1) + 1
n = len(dur) - start
cut = max(range(start + int(n * 0.35), start + int(n * 0.65)), key=lambda i: dur[i])
t0, t1 = stamps[cut + 30], stamps[len(stamps) - 5]
frames = len(stamps) - 5 - (cut + 30)
nm = subprocess.run([r'D:\Games\Crysis-RE\tools\llvm\bin\llvm-nm.exe', '--demangle', '--defined-only', r'D:\Games\Crysis-RE\build\CryMT.dll'],
                    capture_output=True, text=True).stdout
syms = []
for line in nm.splitlines():
    p = line.split(None, 2)
    if len(p) == 3 and p[1] in 'tT':
        try:
            syms.append((int(p[0], 16) - 0x180000000, p[2].strip()))
        except ValueError:
            pass
syms.sort()
keys = [s[0] for s in syms]


def name(frame):
    if frame.startswith('CryMT.dll!+0x'):
        rva = int(frame[len('CryMT.dll!+0x'):], 16)
        i = bisect.bisect_right(keys, rva) - 1
        if i >= 0:
            nm_ = syms[i][1]
            return 'CryMT ' + (nm_.split('(')[0].replace('dx12::(anonymous namespace)::', '').replace('(anonymous namespace)::', ''))
    return frame.split('!')[0]


leaf = defaultdict(Counter)
incl = defaultdict(Counter)
count = Counter()
for line in open(prefix + '.samples.txt'):
    p = line.rstrip('\n').split('\t')
    if len(p) < 3:
        continue
    th, t, st = p[0], int(p[1]), p[2]
    if not (t0 <= t < t1):
        continue
    count[th] += 1
    fr = st.split(';')
    leaf[th][name(fr[-1]) if not fr[-1].startswith('CryMT') else 'CryMT (own code)'] += 1
    for f in set(name(x) for x in fr if x.startswith('CryMT')):
        incl[th][f] += 1
period = (t1 - t0) / freq * 1000.0
print(f'pass 2: {frames} frames, {period / frames:.2f} ms/frame')
for th in sorted(count):
    c = count[th]
    msf = period / frames / c  # ms per frame per sample share
    print(f'\nthread {th}: {c} samples')
    print('  leaf module:', ', '.join(f'{k} {v * 100 / c:.0f}% ({v * period / c / frames:.2f} ms)' for k, v in leaf[th].most_common(6)))
    for k, v in incl[th].most_common(top):
        print(f'    {v * period / c / frames:6.2f} ms  {k[:110]}')
