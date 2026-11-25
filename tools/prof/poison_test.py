"""The captured frames of poison_test.ps1: mean luma of the whole frame and its distance from the first variant's, after 1/8
averages (grain and jitter out): mean and 99th percentile of the blocks' |difference| in 8-bit steps.
poison_test.py <dir> <variant,variant,...>"""
import os
import sys

import numpy as np
from PIL import Image

d, names = sys.argv[1], sys.argv[2].split(",")


def blocks(path):
    a = np.asarray(Image.open(path).convert("RGB")).astype(np.float32)
    h, w = a.shape[0] // 8 * 8, a.shape[1] // 8 * 8
    return a[:h, :w].reshape(h // 8, 8, w // 8, 8, 3).mean((1, 3)) @ np.array([0.2126, 0.7152, 0.0722], np.float32)


for k in range(1, 9):
    base = os.path.join(d, names[0], "shot%d.ppm" % k)
    if not os.path.exists(base):
        break
    b = blocks(base)
    for n in names:
        p = os.path.join(d, n, "shot%d.ppm" % k)
        if not os.path.exists(p):
            print("spot %d %-14s no picture" % (k, n))
            continue
        a = blocks(p)
        e = np.abs(a - b)
        print("spot %d %-14s luma %.2f  from %s: mean %.2f, p99 %.2f, blocks over 8 steps %.2f %%" % (k, n, a.mean(), names[0], e.mean(), np.percentile(e, 99), 100 * (e > 8).mean()))
