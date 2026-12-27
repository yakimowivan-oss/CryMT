import re, statistics, sys, collections
d = sys.argv[1]
start = int(open(d + r'\focus_start.txt').read().split()[-1])
raw = open(d + r'\crymt_focus.txt', 'rb').read()
text = (raw[start:] if len(raw) >= start else raw).decode('utf-8', 'replace')
names = open(d + r'\segments.txt').read().strip().split(',')
marks = {}
for m in re.finditer(r'^frame (\d+): crymt_gictl segmark ([\d.]+)', text, re.M):
    marks[int(float(m.group(2)))] = int(m.group(1))
w = open(d + r'\crymt_frames.txt').read().split()
freq = float(w[1]); q = [int(x) for x in w[2:]]
det = {}
hdr = None
for ln in open(d + r'\crymt_detail.txt'):
    p = ln.split()
    if not p:
        continue
    if hdr is None:
        hdr = p; continue
    try:
        det[int(p[0])] = [float(x) for x in p[1:]]
    except ValueError:
        pass
col = {n: i - 1 for i, n in enumerate(hdr)}
per = collections.defaultdict(list)
print('segment          frames   ms     FPS   p95   rtFlush waitEnd waitBar waitOth')
for k, name in enumerate(names):
    if k not in marks or k + 1 not in marks:
        print('%-15s missing mark' % name); continue
    a, b = marks[k], marks[k + 1] - 4 * 60 // 15  # stop a few frames before the next variant's commands
    b = min(b, len(q) - 2)
    ms = [(q[i + 1] - q[i]) * 1000 / freq for i in range(a, b)]
    if len(ms) < 30:
        print('%-15s too few frames (%d)' % (name, len(ms))); continue
    s = sorted(ms)
    det_rows = [det[i] for i in range(a, b) if i in det]
    rt = [r[col['rtFlush']] for r in det_rows]
    we = [r[col['waitEnd']] for r in det_rows]
    wb = [r[col['waitBarrier']] for r in det_rows]
    wo = [r[col['waitOther']] for r in det_rows]
    m = statistics.mean(ms)
    we_m = statistics.mean(we) if we else -1
    wb_m = statistics.mean(wb) if wb else -1
    wo_m = statistics.mean(wo) if wo else -1
    per[name].append((m, we_m, wb_m, wo_m))
    print('%-15s %6d %6.2f %5.1f %6.2f %6.2f  %6.2f  %6.2f  %6.2f' % (
        name, len(ms), m, 1000 / m, s[int(len(s) * 0.95)],
        statistics.mean(rt) if rt else -1, we_m, wb_m, wo_m))
print('by variant (mean of segment means, spread):')
base = None
for name in dict.fromkeys(names):
    v = per[name]
    if not v:
        continue
    ms_v = [x[0] for x in v]
    m = statistics.mean(ms_v)
    we_m = statistics.mean([x[1] for x in v])
    wb_m = statistics.mean([x[2] for x in v])
    wo_m = statistics.mean([x[3] for x in v])
    base = base if base is not None else m
    print('  %-12s %6.2f ms %5.1f FPS  (%s)  vs first %+.2f ms | waitEnd %.2f waitBar %.2f waitOth %.2f' % (
        name, m, 1000 / m, ' '.join('%.2f' % x for x in ms_v), m - base, we_m, wb_m, wo_m))
