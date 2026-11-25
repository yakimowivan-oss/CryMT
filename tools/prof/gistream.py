"""The GI's flicker over time in a still view, per record of gi_flicker.ps1 (CRYMT_GISTREAM: 4 x 4 GI texel blocks: light rgb,
occlusion a, distance). Records are told apart by gaps in the world frames. Per record and distance band: the frame rate,
the light's and the occlusion's std over time of a block (light relative to its own mean; both after a 1-s running mean is
taken off, so slow drift does not count), the part under 8 Hz (what the eye sees as pulsing), and the 99th percentile over
blocks.
gistream.py <dir with gistream.raw> [names=base,novox,...] [spots=2]"""
import sys

import numpy as np

d = sys.argv[1]
opts = dict(a.split("=", 1) for a in sys.argv[2:] if "=" in a)
names = opts.get("names", "").split(",") if opts.get("names") else []
raw = np.fromfile(d + "/gistream.raw", dtype=np.uint8)
w, h = (int(v) for v in raw[:8].view(np.uint32))
size = 12 + w * h * 20
n = (len(raw) - 8) // size
rec = raw[8:8 + n * size].reshape(n, size)
ids = rec[:, :4].copy().view(np.uint32).ravel().astype(np.int64)
times = rec[:, 4:12].copy().view(np.float64).ravel()
data = rec[:, 12:]
print("%d frames, %dx%d blocks" % (n, w, h))
cuts = [0] + [i for i in range(1, n) if times[i] - times[i - 1] > 0.7] + [n]
bands = [(0, 8), (8, 16), (16, 32), (32, 64), (64, 130)]
lum = np.array([0.2126, 0.7152, 0.0722], np.float32)


def runmean(x, k):
    c = np.cumsum(np.concatenate([np.zeros((1,) + x.shape[1:], x.dtype), x]), axis=0)
    t = np.arange(x.shape[0])
    a, b = np.maximum(t - k // 2, 0), np.minimum(t + k // 2 + 1, x.shape[0])
    return (c[b] - c[a]) / (b - a)[:, None, None]


segments = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a > 100]
print("records: %d" % len(segments))
per = len(names) if names else len(segments)
print("%-14s %5s | per band: light rel. std %% (under 8 Hz) / p99, occlusion std x1000 (under 8 Hz) / p99" % ("record", "fps"))
print(" " * 22 + "   ".join("%9d-%d m          " % b for b in bands))
for s, (a, b) in enumerate(segments):
    x = data[a + 5:b].copy().view(np.float32).reshape(b - a - 5, h, w, 5)
    fps = (b - a - 6) / (times[b - 1] - times[a + 5])
    L = x[..., :3] @ lum
    A = x[..., 3]
    dist = np.median(x[..., 4], axis=0)
    k = max(3, int(fps))
    lowK = max(1, int(round(fps / 16)))  # a box of 1/16 s: down at ~8 Hz and over
    out = []
    for v, rel in ((L, True), (A, False)):
        m = v.mean(axis=0)
        hp = v - runmean(v, k)
        lp = runmean(hp, lowK) if lowK > 1 else hp
        scale = np.maximum(m, 0.02) if rel else 1
        out.append((hp.std(axis=0) / scale, lp.std(axis=0) / scale))
    name = "%d:%s" % (s // per + 1, names[s % per]) if names else str(s)
    cells = []
    for lo, hi in bands:
        sel = (dist >= lo) & (dist < hi)
        if sel.sum() < 30:
            cells.append("        -            ")
            continue
        cells.append("%4.1f(%3.1f)/%4.1f %4.1f(%3.1f)/%4.0f" % (100 * np.median(out[0][0][sel]), 100 * np.median(out[0][1][sel]), 100 * np.percentile(out[0][1][sel], 99),
                                                        1000 * np.median(out[1][0][sel]), 1000 * np.median(out[1][1][sel]), 1000 * np.percentile(out[1][1][sel], 99)))
    print("%-14s %5.1f | %s" % (name, fps, " | ".join(cells)))
