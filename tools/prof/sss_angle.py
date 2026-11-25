r"""Is the screen-space shadows' sun the engine's? Against the engine's own shadow maps (a capture with the contact shadows off):
for every turn / lift of the SSS's sun (crymt_gictl sssturn / ssslift, degrees) the share of its shadow pixels that the maps
shadow too (precision: a wrong direction falls on lit ground) and of the pixels it alone shadows near its occluders. Best at 0 / 0: the
direction is right. From a user_bugs.ps1 run whose live variants are: off (crymt_contact 0), then the turns in the order given.
  python tools\prof\sss_angle.py <run folder> <spots> <variant,variant,...>     (variants: 'off' first, names like t-10, l5, 0)
A capture's dumps are of the frame after the capture before: dump k is variant k.
"""
import glob
import os
import sys

import numpy as np
from PIL import Image

d, spots, names = sys.argv[1], int(sys.argv[2]), sys.argv[3].split(',')
n = len(names)


def load(f):
    return np.asarray(Image.open(f), dtype=np.float32) / 255


tags = sorted(set(os.path.basename(f)[:os.path.basename(f).index('_shadowmask')] for f in glob.glob(os.path.join(d, '*_shadowmask.pgm'))))
print(len(tags), 'captures with a mask')
for s in range(spots):
    have = tags[s * n:s * n + n]
    if len(have) < 2:
        break
    mask = load(os.path.join(d, have[0] + '_shadowmask.pgm'))  # 1 shadowed
    if mask.mean() > 0.98 or mask.mean() < 0.002:
        print('spot', s, 'no use: mask mean', mask.mean())
        continue
    out = []
    for k in range(1, len(have)):
        f = os.path.join(d, have[k] + '_sss.pgm')
        if not os.path.exists(f):
            continue
        x = load(f)
        sh = x > 0.6
        # away from the first-person view: the lower right left out
        h, w = x.shape
        sh[int(h * 0.5):, int(w * 0.4):] = False
        lit = mask < 0.1
        out.append((names[k], sh.mean() * 100, (sh & (mask > 0.6)).sum() / max(sh.sum(), 1) * 100, (sh & lit).sum() / max(sh.sum(), 1) * 100))
    print('spot', s, ' '.join('%s: %.1f%% of the screen, in the maps too %.1f%%, on ground the maps light %.1f%% |' % o for o in out))
