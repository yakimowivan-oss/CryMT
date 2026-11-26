"""Final picture: per pixel mean |f(t) - (f(t-1)+f(t+1))/2| (luma) over the walk, per variant, a crop; rows: frame | heat x gain."""
import sys, numpy as np
from PIL import Image
d = sys.argv[1]; x0, y0, x1, y1 = eval(sys.argv[2]); out = sys.argv[3]; sel = sys.argv[4].split(','); gain = float(sys.argv[5])
names = open(d + '/variants.txt').read().strip().split(',')
data = np.memmap(d + '/stream.raw', dtype=np.uint8, mode='r')
w, h = (int(v) for v in np.frombuffer(data[:8].tobytes(), dtype=np.uint32))
size = 4 + w * h * 3
n = (len(data) - 8) // size - 1
ids = np.array([int(np.frombuffer(data[8 + i * size:12 + i * size].tobytes(), dtype=np.uint32)[0]) for i in range(n)])
cuts = [0] + [i for i in range(1, n) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [n]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 20]
L = np.array([0.2126, 0.7152, 0.0722], np.float32)
def rgb(i):
    return np.frombuffer(data[8 + i * size + 4:8 + (i + 1) * size].tobytes(), dtype=np.uint8).reshape(h, w, 3)[y0:y1, x0:x1]
rows = []
for (a, b), name in zip(segs, names):
    if name not in sel: continue
    M = min(110, b - a - 3)
    f = [rgb(a + 2 + t).astype(np.float32) @ L for t in range(M)]
    E = np.mean([np.abs(f[t] - 0.5 * (f[t - 1] + f[t + 1])) for t in range(1, M - 1)], axis=0)
    print(name, 'mean %.2f  p90 %.2f  p99 %.2f  luma %.1f' % (E.mean(), np.percentile(E, 90), np.percentile(E, 99), np.mean([x.mean() for x in f])))
    heat = np.clip(E * gain, 0, 255).astype(np.uint8)
    rows.append(np.hstack([rgb(a + 2 + M // 2), np.stack([heat] * 3, -1)]))
Image.fromarray(np.vstack(rows)).save(out)
