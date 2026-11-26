"""GTAO's own occlusion stream (boilrun.ps1 -Ao; records: world frame, w, h, bytes): per variant a still second, then the walk.
Full-size records are averaged 2x2 to half size. Per region: still = mean |a(t) - a(t-1)| (x 255; flicker in a still view),
walk = mean |a(t) - (a(t-1) + a(t+1)) / 2| (boiling beyond the smooth motion), mean = the occlusion's level."""
import sys, numpy as np
d = sys.argv[1]
regions = eval(sys.argv[2]) if len(sys.argv) > 2 else {'all': (0, 0, 1, 1)}
names = open(d + '/variants.txt').read().strip().split(',')
data = np.fromfile(d + '/aostream.raw', dtype=np.uint8)
ids, frames, pos = [], [], 0
while pos + 12 <= len(data):
    fid, w, h = (int(v) for v in data[pos:pos + 12].view(np.uint32))
    a = data[pos + 12:pos + 12 + w * h]
    if len(a) < w * h:
        break
    a = a.reshape(h, w).astype(np.float32)
    if w > 1200:
        a = a[:h // 2 * 2, :w // 2 * 2].reshape(h // 2, 2, w // 2, 2).mean((1, 3))
    ids.append(fid); frames.append(a); pos += 12 + w * h
n = len(ids)
cuts = [0] + [i for i in range(1, n) if ids[i] - ids[i - 1] > 5 or ids[i] < ids[i - 1] or frames[i].shape != frames[i - 1].shape] + [n]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 10]
print('%d frames, segments %s, sizes %s' % (n, [b - a for a, b in segs], sorted(set(f.shape for f in frames))))
pairs = [(segs[2 * i], segs[2 * i + 1]) for i in range(len(segs) // 2)]
for k, (x0, y0, x1, y1) in regions.items():
    row = []
    for (st, wk), name in zip(pairs, names):
        hh, ww = frames[st[0]].shape
        sl = (slice(int(y0 * hh), int(y1 * hh)), slice(int(x0 * ww), int(x1 * ww)))
        s = np.array([frames[i][sl] for i in range(st[0] + 2, st[1])])
        m = np.array([frames[i][sl] for i in range(wk[0] + 2, min(wk[1], wk[0] + 110))])
        still = np.abs(np.diff(s, axis=0)).mean()
        walk = np.abs(m[1:-1] - 0.5 * (m[:-2] + m[2:])).mean()
        row.append('%s %.2f/%.2f/%.0f' % (name, still, walk, m.mean()))
    print('%-11s still/walk/mean  ' % k + '   '.join(row))
