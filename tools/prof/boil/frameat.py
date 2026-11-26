"""Saves frame k of each segment of a boilrun stream (k may be negative: from the segment's end) as PNG."""
import sys, numpy as np
from PIL import Image
d = sys.argv[1]; k = int(sys.argv[2]); out = sys.argv[3]
names = open(d + '/variants.txt').read().strip().split(',')
data = np.memmap(d + '/stream.raw', dtype=np.uint8, mode='r')
w, h = (int(v) for v in np.frombuffer(data[:8].tobytes(), dtype=np.uint32))
size = 4 + w * h * 3
n = (len(data) - 8) // size - 1
ids = np.array([int(np.frombuffer(data[8 + i * size:12 + i * size].tobytes(), dtype=np.uint32)[0]) for i in range(n)])
cuts = [0] + [i for i in range(1, n) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [n]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 20]
print('segments', [b - a for a, b in segs], names)
sel = sys.argv[4].split(',') if len(sys.argv) > 4 else names
for (a, b), name in zip(segs, names):
    if name not in sel: continue
    i = a + k if k >= 0 else b + k
    img = np.frombuffer(data[8 + i * size + 4:8 + (i + 1) * size].tobytes(), dtype=np.uint8).reshape(h, w, 3)
    Image.fromarray(img).save(out + '_' + name + '.png')
