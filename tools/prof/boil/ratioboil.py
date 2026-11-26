"""The GI's factor as the final picture shows it: r(t) = f_var(t) / f_ref(t) on the same walk (same frame index); its boiling =
mean |r(t) - (r(t-1)+r(t+1))/2| x 100 over pixels both lit enough. The floor: the same variant twice."""
import sys, numpy as np
d = sys.argv[1]; box = eval(sys.argv[2]); pairs = [p.split('/') for p in sys.argv[3].split(',')]
names = open(d + '/variants.txt').read().strip().split(',')
data = np.memmap(d + '/stream.raw', dtype=np.uint8, mode='r')
w, h = (int(v) for v in np.frombuffer(data[:8].tobytes(), dtype=np.uint32))
size = 4 + w * h * 3
n = (len(data) - 8) // size - 1
ids = np.array([int(np.frombuffer(data[8 + i * size:12 + i * size].tobytes(), dtype=np.uint32)[0]) for i in range(n)])
cuts = [0] + [i for i in range(1, n) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [n]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 20]
Lw = np.array([0.2126, 0.7152, 0.0722], np.float32)
x0, y0, x1, y1 = box
def lum(i):
    return np.frombuffer(data[8 + i * size + 4:8 + (i + 1) * size].tobytes(), dtype=np.uint8).reshape(h, w, 3)[y0:y1, x0:x1].astype(np.float32) @ Lw
M = min(110, min(b - a - 3 for a, b in segs))
for va, vb in pairs:
    A = segs[names.index(va)][0] + 2; Bs = segs[names.index(vb)][0] + 2
    r = []
    for t in range(M):
        fa, fb = lum(A + t), lum(Bs + t)
        r.append(np.where((fa > 8) & (fb > 8), fa / np.maximum(fb, 1), np.nan))
    r = np.array(r)
    sd = np.abs(r[1:-1] - 0.5 * (r[:-2] + r[2:]))
    print('%-14s factor mean %.3f, its boiling x100 %.2f, its frame-to-frame change x100 %.2f' % (va + '/' + vb, np.nanmean(r), 100 * np.nanmean(sd), 100 * np.nanmean(np.abs(np.diff(r, axis=0)))))
