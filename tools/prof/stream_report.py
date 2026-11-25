"""Still-view stability per spot and live variant of a user_bugs.ps1 run (its stream.raw), by golden_report.py's measures.
    python tools/prof/stream_report.py logs/userbugs/<tag>/<variant> spot1,spot2,... var1,var2,... [seconds per segment 4]
Per spot: the variants side by side; '!' where the first variant is clearly worse than the second (flicker, jumps, steps, flashes)."""
import os
import sys
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from golden_report import read_stream, still

d, spots, variants = sys.argv[1], sys.argv[2].split(','), sys.argv[3].split(',')
sec = float(sys.argv[4]) if len(sys.argv) > 4 else 4
ids, y = read_stream(os.path.join(d, 'stream.raw'))
cuts = [0] + [i for i in range(1, len(ids)) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [len(ids)]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 40]
want = [(s, v) for s in spots for v in variants]
if len(segs) != len(want):
    print('records %d, expected %d: %s' % (len(segs), len(want), ' '.join(str(b - a) for a, b in segs)))
res = {}
for k, (a, b) in zip(want, segs):
    z = y[a:b]
    m = still(z, (b - a) / sec)
    # where: the most unsteady 8x8 block and its range
    r = z.max(0) - z.min(0)
    py, px = np.unravel_index(np.argmax(r), r.shape)
    m['worst'] = '%d,%d %.0f' % (px * 8 + 4, py * 8 + 4, r[py, px])
    res[k] = m
keys = ('luma', 'step', 'swing', 'flicker50', 'flicker99', 'jumps', 'flashes', 'flashblocks')
for s in spots:
    rows = [res.get((s, v)) for v in variants]
    if not all(rows):
        continue
    a, b = rows[0], rows[1] if len(rows) > 1 else rows[0]
    bad = [k for k, t in (('step', 1.5), ('swing', 3), ('flicker99', 3), ('jumps', .3), ('flashes', 20), ('flashblocks', 2)) if a.get(k, 0) > b.get(k, 0) + t and a.get(k, 0) > 1.5 * b.get(k, 0)]
    for v, m in zip(variants, rows):
        print('%-6s %-6s %4d fr  ' % (s, v, m['frames']) + ' '.join('%s %.2f' % (k, m.get(k, 0)) for k in keys) + '  worst ' + m['worst'] + ('   ! ' + ','.join(bad) if bad and v == variants[0] else ''))
