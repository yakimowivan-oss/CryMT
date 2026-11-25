"""The logged views of cam_drift.ps1: how far each record's camera moved and turned, in pixels at 2560 (60 degrees of vertical
field of view: ~0.0417 degrees a pixel), per second of the record.  cam_drift.py <dir with Game.log>"""
import os
import re
import sys

import numpy as np

d = sys.argv[1]
rec = {}
for line in open(os.path.join(d, "Game.log"), encoding="latin-1"):
    m = re.search(r"CAM (\w) (.*)", line)
    if m:
        rec.setdefault(m.group(1), []).append([float(v) for v in m.group(2).split()])
for k, v in sorted(rec.items()):
    a = np.array(v)
    pos, dr = a[:, :3], a[:, 3:] / np.linalg.norm(a[:, 3:], axis=1, keepdims=True)
    step = np.linalg.norm(np.diff(pos, axis=0), axis=1)
    # the angle from the difference of unit vectors: the arc cosine of rounded ones is off by a pixel at 0
    turn = np.degrees(2 * np.arcsin(np.linalg.norm(np.diff(dr, axis=0), axis=1) / 2))
    whole = np.degrees(2 * np.arcsin(np.linalg.norm(dr - dr[-1], axis=1) / 2)) / 0.0417
    print("%s: %d views, position moved %.1f mm in all (largest step %.2f mm), turned %.2f px in all, largest step %.3f px; from the last view, px, every 2 s: %s"
          % (k, len(a), 1000 * np.linalg.norm(pos[-1] - pos[0]), 1000 * step.max() if len(step) else 0, whole[0], turn.max() / 0.0417 if len(turn) else 0,
             " ".join("%.2f" % w for w in whole[::8])))
f = os.path.join(d, "crymt_focus.txt")
if os.path.exists(f):
    lines = open(f, encoding="utf-8", errors="replace").read().split("\n")
    starts = [i for i, l in enumerate(lines) if l.startswith("framework ")]
    ev = [(int(m.group(1)), m.group(2)) for l in lines[starts[-1]:] for m in [re.match(r"frame (\d+): console command '(.*?)'", l)] if m]
    marks = [(n, c) for n, c in ev if "crymt_t=" in c or c.startswith("g_detachCamera") or c.startswith("goto")]
    for (n, c), (n2, _) in zip(marks, marks[1:]):
        print("frame %6d .. %6d (%5d)  %s" % (n, n2, n2 - n, c[:60]))
