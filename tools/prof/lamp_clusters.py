"""The densest places of a level's lamps (level_lights.ps1's Game.log) as spots for user_bugs.ps1.
    python tools/prof/lamp_clusters.py <map folder of logs/lamps> [places 3] [yaws 2] [seconds 4] [radius 15]"""
import re
import sys
import numpy as np

name = sys.argv[1]
places = int(sys.argv[2]) if len(sys.argv) > 2 else 3
yaws = int(sys.argv[3]) if len(sys.argv) > 3 else 2
seconds = sys.argv[4] if len(sys.argv) > 4 else '4'
radius = float(sys.argv[5]) if len(sys.argv) > 5 else 15
pts = []
for line in open('D:/Games/Crysis-RE/logs/lamps/%s/Game.log' % name, encoding='utf-8', errors='replace'):
    m = re.search(r'CRYMTLAMP (\S+) (\S+) ([-\d.]+) ([-\d.]+) ([-\d.]+)', line)
    if m and 'Light' in m.group(1):
        pts.append([float(m.group(i)) for i in (3, 4, 5)])
p = np.array(pts)
spots, used = [], []
if len(p):
    near = (np.linalg.norm(p[:, None] - p[None], axis=-1) < radius)
    n = near.sum(1)
    for i in np.argsort(-n):
        if all(np.linalg.norm(p[i] - u) > 2.5 * radius for u in used):
            used.append(p[i])
            c = p[near[i]].mean(0)
            # towards the centre of its lamps, from a little below the lamp
            d = c - p[i]
            yaw = np.degrees(np.arctan2(-d[0], d[1])) if np.hypot(d[0], d[1]) > 1 else 0
            for k in range(yaws):
                spots.append('l%d%s %.0f %.0f %.1f -5 %.0f %s' % (len(used), 'abcdef'[k], p[i][0], p[i][1], p[i][2] - 0.7, (yaw + 360.0 * k / yaws + 180) % 360 - 180, seconds))
            print('#', name, 'place', len(used), 'lamps within %.0f m:' % radius, n[i], p[i], file=sys.stderr)
        if len(used) >= places:
            break
print('|'.join(spots))
