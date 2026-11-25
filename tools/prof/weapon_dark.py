"""Single frames in which a part of a still view loses its light (a lamp dropped for a frame): per segment of a user_bugs.ps1 stream.
    python tools/prof/weapon_dark.py <run dir> x0,y0,x1,y1 (pixels of 2560x1440) [name1,name2,...]"""
import os
import sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from golden_report import read_stream

ids, y = read_stream(os.path.join(sys.argv[1], 'stream.raw'))
x0, y0, x1, y1 = [int(v) // 8 for v in sys.argv[2].split(',')]
names = sys.argv[3].split(',') if len(sys.argv) > 3 else []
cuts = [0] + [i for i in range(1, len(ids)) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [len(ids)]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 40]
for k, (a, b) in enumerate(segs):
    z = y[a:b, y0:y1, x0:x1].mean((1, 2))
    med = np.median(z)
    dark = np.where(z < 0.7 * med)[0]
    bright = np.where(z > 1.4 * med)[0]
    runs = int((np.diff(dark) > 1).sum() + (len(dark) > 0))
    print('%-10s %5d frames, median %.1f, dark %d (%.2f per 1000) in %d runs, bright %d; first %s' % (
        names[k] if k < len(names) else k, b - a, med, len(dark), 1000.0 * len(dark) / (b - a), runs, len(bright), dark[:8].tolist()))
