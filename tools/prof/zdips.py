import re, statistics, sys, collections
# One-frame dips of the z-prepass draw count per segment (ab_run.ps1 marks) from logs\mt\crymt_zdraws.txt copied to <dir>.
d = sys.argv[1]
start = int(open(d + r'\focus_start.txt').read().split()[-1])
raw = open(d + r'\crymt_focus.txt', 'rb').read()
text = (raw[start:] if len(raw) >= start else raw).decode('utf-8', 'replace')
names = open(d + r'\segments.txt').read().strip().split(',')
marks = {int(float(m.group(2))): int(m.group(1)) for m in re.finditer(r'^frame (\d+): crymt_gictl segmark ([\d.]+)', text, re.M)}
z = {}
for ln in open(d + r'\crymt_zdraws.txt'):
    p = ln.split()
    if len(p) == 2:
        z[int(p[0])] = int(p[1])
per = collections.defaultdict(lambda: [0, 0, 0, []])
for k, name in enumerate(names):
    if k not in marks or k + 1 not in marks:
        continue
    fr = [f for f in range(marks[k] + 30, marks[k + 1] - 10) if f in z]
    vals = [z[f] for f in fr]
    if len(vals) < 20:
        continue
    med = statistics.median(vals)
    thr = max(3, med * 0.003)
    dips = spikes = 0
    for i in range(1, len(fr) - 1):
        a, b, c = z[fr[i - 1]], z[fr[i]], z[fr[i + 1]]
        if fr[i - 1] + 1 == fr[i] == fr[i + 1] - 1:
            if b < min(a, c) - thr:
                dips += 1
            elif b > max(a, c) + thr:
                spikes += 1
    s = per[name]
    s[0] += len(fr); s[1] += dips; s[2] += spikes; s[3].append(med)
    print('%-10s frames %4d median draws %6.0f  one-frame dips %3d spikes %3d (min %d max %d)' % (name, len(fr), med, dips, spikes, min(vals), max(vals)))
print('by variant: one-frame dips / spikes per 1000 frames (a race culls wrongly: dips beyond the spikes)')
for name, s in per.items():
    print('  %-10s dips %6.1f spikes %6.1f  (%d / %d in %d frames), median draws %s' % (name, 1000.0 * s[1] / max(1, s[0]), 1000.0 * s[2] / max(1, s[0]),
          s[1], s[2], s[0], ' '.join('%.0f' % m for m in s[3])))
