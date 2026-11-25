"""Where a still view's single-frame flashes are: blocks of the frame by their count, per spot and variant of a user_bugs.ps1 run.
    python tools/prof/stream_where.py <run dir> spot1,... var1,... [spots to show]"""
import os
import sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from golden_report import read_stream

d, spots, variants = sys.argv[1], sys.argv[2].split(','), sys.argv[3].split(',')
show = sys.argv[4].split(',') if len(sys.argv) > 4 else spots
ids, y = read_stream(os.path.join(d, 'stream.raw'))
cuts = [0] + [i for i in range(1, len(ids)) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [len(ids)]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 40]
for (s, v), (p, q) in zip([(s, v) for s in spots for v in variants], segs):
    if s not in show:
        continue
    z = y[p:q]
    a, b, c = z[:-2], z[1:-1], z[2:]
    hit = (((b - a > 20) & (b - c > 20)) | ((a - b > 20) & (c - b > 20))) & (np.abs(a - c) < 10)
    n = hit.sum(0)
    per = hit.sum((1, 2))
    h, w = n.shape
    cells = [(int(n[i * h // 4:(i + 1) * h // 4, j * w // 6:(j + 1) * w // 6].sum()), i, j) for i in range(4) for j in range(6)]
    cells.sort(reverse=True)
    frames = np.argsort(-per)[:4]
    print('%-5s %-6s frames %4d flash blocks %6d; by place (row/4, col/6): %s; by frame: %s' % (
        s, v, q - p, int(n.sum()), ' '.join('%d,%d:%d' % (i, j, k) for k, i, j in cells[:5]), ' '.join('%d:%d' % (f, per[f]) for f in frames)))
