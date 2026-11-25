"""Single frames in which a region of a still view goes dark (a lamp, a room behind a door lost for a frame), per segment of a stream.
    python tools/prof/room_dark.py <run dir> [region of 4 x 4, 'auto'] [names] [seconds] [threshold 0.95]"""
import os
import sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from golden_report import read_stream

d = sys.argv[1]
region = sys.argv[2] if len(sys.argv) > 2 else 'auto'
names = sys.argv[3].split(',') if len(sys.argv) > 3 else []
sec = float(sys.argv[4]) if len(sys.argv) > 4 else 10
thr = float(sys.argv[5]) if len(sys.argv) > 5 else 0.95
ids, y = read_stream(os.path.join(d, 'stream.raw'))
cuts = [0] + [i for i in range(1, len(ids)) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [len(ids)]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 40]
for n, (a, b) in enumerate(segs):
    z = y[a:b]
    h, w = z.shape[1:]
    rows, cols = np.array_split(np.arange(h), 4), np.array_split(np.arange(w), 4)
    reg = np.stack([z[:, r[0]:r[-1] + 1, c[0]:c[-1] + 1].mean((1, 2)) for r in rows for c in cols], 1)
    k = int((np.abs(np.diff(reg, axis=0)) / np.maximum(reg.mean(0), 4)).max(0).argmax()) if region == 'auto' else int(region)
    s = reg[:, k]
    med = np.median(s)
    runs = []
    for i in np.where(s < thr * med)[0]:
        if runs and i == runs[-1][0] + runs[-1][1]:
            runs[-1][1] += 1
        else:
            runs.append([int(i), 1])
    singles = sum(1 for r in runs if r[1] <= 2)
    print('%-8s %5d frames (%.0f fps) region %2d median %.1f: %d dark runs, %d of 1-2 frames (%.2f a second); depth %.2f; %s' % (
        names[n] if n < len(names) else n, b - a, (b - a) / sec, k, med, len(runs), singles, singles / sec, s.min() / med, [(r[0], r[1]) for r in runs[:10]]))
