"""How session_spots variants differ from a base one, per spot: the mean luminance (0..255), the mean absolute difference,
the share of pixels changed by more than 4 and 12 levels, and whether the variant is brighter or darker there.
  python tools/prof/spot_diff.py y1,y3 all noenv,nospec,off [--png]
--png: logs\\spot\\diff_<spot>_<variant>.png - the base frame dimmed, red where the variant is brighter, blue where
darker (x4)."""
import sys
import numpy as np
from PIL import Image

spots, base, variants = sys.argv[1].split(','), sys.argv[2], sys.argv[3].split(',')
png = '--png' in sys.argv
D = r'D:\Games\Crysis-RE\logs\spot'


def load(spot, v):
    f = open(rf'{D}\out_{spot}_{v}_frame.ppm', 'rb')
    f.readline()
    line = f.readline()
    while line.startswith(b'#'):
        line = f.readline()
    w, h = map(int, line.split())
    f.readline()
    return np.frombuffer(f.read(), np.uint8).reshape(h, w, 3).astype(float)


LW = np.array([0.2126, 0.7152, 0.0722])
print(f'{"spot":6} {"variant":8} {"mean":>6} {"|d|":>6} {">4 %":>6} {">12 %":>6} {"up %":>6} {"down %":>6}')
for s in spots:
    b = load(s, base)
    yb = b @ LW
    # the panel (top left) and the overlay text (top right) left out
    h, w = yb.shape
    mask = np.ones_like(yb, bool)
    mask[: int(h * 0.42), : int(w * 0.3)] = False
    mask[: int(h * 0.12), int(w * 0.6):] = False
    print(f'{s:6} {base:8} {yb[mask].mean():6.1f}')
    for v in variants:
        try:
            yv = load(s, v) @ LW
        except OSError:
            print(f'{s:6} {v:8} missing')
            continue
        d = (yv - yb)[mask]
        print(f'{s:6} {v:8} {yv[mask].mean():6.1f} {np.abs(d).mean():6.2f} {(np.abs(d) > 4).mean() * 100:6.2f} '
              f'{(np.abs(d) > 12).mean() * 100:6.2f} {(d > 4).mean() * 100:6.2f} {(d < -4).mean() * 100:6.2f}')
        if png:
            dd = np.clip((yv - yb) * 4, -255, 255)
            img = np.stack([yb * 0.35 + np.maximum(dd, 0), yb * 0.35, yb * 0.35 + np.maximum(-dd, 0)], -1)
            Image.fromarray(np.clip(img, 0, 255).astype(np.uint8)).resize((w // 2, h // 2)).save(rf'{D}\diff_{s}_{v}.png')
