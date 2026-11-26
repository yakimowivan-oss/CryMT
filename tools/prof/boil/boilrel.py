"""Relative boiling per region: mean |f(t) - (f(t-1)+f(t+1))/2| / mean f, the same walk per variant (full-frame stream)."""
import sys, numpy as np
d = sys.argv[1]; regions = eval(sys.argv[2])
names = open(d + '/variants.txt').read().strip().split(',')
data = np.memmap(d + '/stream.raw', dtype=np.uint8, mode='r')
w, h = (int(v) for v in np.frombuffer(data[:8].tobytes(), dtype=np.uint32))
size = 4 + w * h * 3
n = (len(data) - 8) // size - 1
ids = np.array([int(np.frombuffer(data[8 + i * size:12 + i * size].tobytes(), dtype=np.uint32)[0]) for i in range(n)])
cuts = [0] + [i for i in range(1, n) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [n]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 20]
L = np.array([0.2126, 0.7152, 0.0722], np.float32)
def lum(i, box):
    x0, y0, x1, y1 = box
    return np.frombuffer(data[8 + i * size + 4:8 + (i + 1) * size].tobytes(), dtype=np.uint8).reshape(h, w, 3)[int(y0 * h):int(y1 * h), int(x0 * w):int(x1 * w)].astype(np.float32) @ L
M = min(118, min(b - a - 3 for a, b in segs))
for k, box in regions.items():
    row = []
    for (a, b), name in zip(segs, names):
        fr = [lum(a + 2 + t, box) for t in range(M)]
        boil = np.mean([np.abs(fr[t] - 0.5 * (fr[t - 1] + fr[t + 1])).mean() for t in range(1, M - 1)])
        mean = np.mean([f.mean() for f in fr])
        row.append('%s %.3f' % (name, boil / mean))
    print('%-10s relative boil  ' % k + '   '.join(row))
