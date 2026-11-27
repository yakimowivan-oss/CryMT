"""fill_light.py <capture dir> <out dir> <tag> ...: for each run the fill light alone (mean of window 1 = light on minus
mean of window 2 = off), its strength (mean and 99th percentile of the luma difference), and the edge: the largest jump
of the difference's radial profile between neighbouring rings around its brightest point. Writes <out>/<tag>_diff.png
(difference x4) and <out>/fill_compare.png (all runs side by side)."""
import glob
import os
import sys

import numpy as np
from PIL import Image


def load(path):
    with open(path, 'rb') as f:
        assert f.readline().strip() == b'P6'
        w, h = map(int, f.readline().split())
        f.readline()
        return np.frombuffer(f.read(w * h * 3), dtype=np.uint8).reshape(h, w, 3).astype(np.float32)


cap, out, tags = sys.argv[1], sys.argv[2], sys.argv[3:]
tiles = []
for tag in tags:
    on = sorted(glob.glob(os.path.join(cap, tag + '_w1_c*.ppm')))
    off = sorted(glob.glob(os.path.join(cap, tag + '_w2_c*.ppm')))
    if not on or not off:
        print(tag, 'no frames (on %d, off %d)' % (len(on), len(off)))
        continue
    a = np.mean([load(p) for p in on], axis=0)
    b = np.mean([load(p) for p in off], axis=0)
    d = (a - b).mean(axis=2)
    h, w = d.shape
    sm = d.copy()
    for _ in range(3):  # a small blur for the peak and profile
        sm = (sm + np.roll(sm, 1, 0) + np.roll(sm, -1, 0) + np.roll(sm, 1, 1) + np.roll(sm, -1, 1)) / 5
    cy, cx = np.unravel_index(np.argmax(sm[h // 8:-h // 8, w // 8:-w // 8]), (h - h // 4, w - w // 4))
    cy += h // 8
    cx += w // 8
    yy, xx = np.mgrid[0:h, 0:w]
    rr = np.hypot(yy - cy, xx - cx).astype(int) // 4
    prof = np.bincount(rr.ravel(), sm.ravel()) / np.maximum(np.bincount(rr.ravel()), 1)
    lit = d > 0.5
    print('%-12s lit pixels %6.2f %%, mean diff %.2f, p99 %.1f, peak at %d,%d %.1f; profile (every 4 px ring, first 40): %s' % (
        tag, 100 * lit.mean(), d.mean(), np.percentile(d, 99), cx, cy, sm[cy, cx], ' '.join('%.1f' % v for v in prof[:40:2])))
    img = np.clip(d * 4, 0, 255).astype(np.uint8)
    Image.fromarray(img).save(os.path.join(out, tag + '_diff.png'))
    tiles.append(np.clip(np.concatenate([a.mean(axis=2), d * 4], axis=0), 0, 255).astype(np.uint8))
if tiles:
    hmax = max(t.shape[0] for t in tiles)
    Image.fromarray(np.concatenate([np.pad(t, ((0, hmax - t.shape[0]), (0, 8))) for t in tiles], axis=1)).resize(
        (sum(t.shape[1] + 8 for t in tiles) // 3, hmax // 3)).save(os.path.join(out, 'fill_compare.png'))
