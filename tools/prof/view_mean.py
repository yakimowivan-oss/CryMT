r"""Mean HDR luminance of the ground and of the sky per capture of a user_bugs.ps1 run (its <tag>_mv00_in.f16 scenes), with the
names of the live variants in their order (the first capture of a run has no dump).
  python tools\prof\view_mean.py <run folder> <variant,variant,...> [y0 y1: the rows, 0..1, default 0.45 0.95]
"""
import glob
import os
import sys

import numpy as np

d, names = sys.argv[1], sys.argv[2].split(',')
y0, y1 = (float(sys.argv[3]), float(sys.argv[4])) if len(sys.argv) > 4 else (0.45, 0.95)
tags = sorted(glob.glob(os.path.join(d, '*_mv00_in.f16')))
names = (names * 20)[1:]
first = None
for n, f in enumerate(tags):
    raw = open(f, 'rb').read()
    w, h = (int(x) for x in np.frombuffer(raw, np.uint32, 2))
    a = np.frombuffer(raw, np.float16, w * h * 4, 8).reshape(h, w, 4)[::4, ::4, :3].astype(np.float32)
    a = np.where(np.isfinite(a), a, 0)
    g = a[int(len(a) * y0):int(len(a) * y1), :int(a.shape[1] * 0.45)].reshape(-1, 3).mean(0)
    s = a[:int(len(a) * 0.15)].reshape(-1, 3).mean(0)
    lum = g @ np.array([0.2126, 0.7152, 0.0722])
    print('%2d %-10s ground %.3f (%.3f %.3f %.3f)  sky %.3f' % (n, names[n], lum, *g, s @ np.array([0.2126, 0.7152, 0.0722])))
