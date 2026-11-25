r"""The engine cube's radiance against the screen's, direction by direction (both HDR, before tone mapping).
A run's folder (user_bugs.ps1 -Live with one variant at several views of ONE place): every capture's scene
(<tag>_mv00_in.f16) with its camera (<tag>_mvinfo.txt: view, proj) is looked up in a capture's cube faces
(<tag>_envcube0..5.ppm: 1 - exp(-x); a capture's cube dump shows the cube as it was at the capture BEFORE).
Per capture: mean luminance and RGB of the screen and of the cube over the same directions, ground (z < -0.05) and the
rest apart, their ratio; pixels whose screen or cube value is over the RGBK / ppm limit left out.
  python tools\prof\cube_vs_hdr.py <run folder> [<capture index whose cube dump to use, default: each its own>]
"""
import glob
import os
import sys

import numpy as np
from PIL import Image


def half(path):
    raw = open(path, 'rb').read()
    w, h = np.frombuffer(raw, np.uint32, 2)
    return np.frombuffer(raw, np.float16, int(w) * int(h) * 4, 8).reshape(int(h), int(w), 4).astype(np.float32)


def info(path):
    r = {}
    for line in open(path):
        p = line.split()
        if len(p) > 16 and p[1] in ('view', 'proj'):
            r[p[1]] = np.array([float(x) for x in p[2:18]]).reshape(4, 4)
    return r


def faces(prefix):
    out = []
    for k in range(6):
        c = np.asarray(Image.open('%s_envcube%d.ppm' % (prefix, k)).convert('RGB'), dtype=np.float32) / 255
        out.append(-np.log(np.maximum(1 - c, 1 / 512)))
    return np.stack(out)


def lookup(cube, d):
    # CryMT's lookup of the engine's cube (Water.cfx): the face's t flipped against D3D's layout
    x, y, z = d[..., 0], d[..., 1], d[..., 2]
    ax, ay, az = np.abs(x), np.abs(y), np.abs(z)
    n = cube.shape[1]
    f = np.where((ax >= ay) & (ax >= az), np.where(x > 0, 0, 1), np.where(ay >= az, np.where(y > 0, 2, 3), np.where(z > 0, 4, 5)))
    m = np.maximum(np.maximum(ax, ay), az)
    s = np.select([f == 0, f == 1, f == 2, f == 3, f == 4, f == 5], [-z, z, x, x, x, -x]) / m
    t = np.select([f == 0, f == 1, f == 2, f == 3, f == 4, f == 5], [-y, -y, z, -z, -y, -y]) / m
    t = -t
    # the faces are drawn 96 degrees wide (CRYMT_ENVCUBE_FOV)
    k = 1 / np.tan(np.radians(48.0))
    i = np.clip(((s * k + 1) / 2 * n).astype(int), 0, n - 1)
    j = np.clip(((t * k + 1) / 2 * n).astype(int), 0, n - 1)
    return cube[f, j, i]


def main():
    d = sys.argv[1]
    tags = sorted(f[:-len('_mv00_in.f16')] for f in glob.glob(os.path.join(d, '*_mv00_in.f16')))
    use = int(sys.argv[2]) if len(sys.argv) > 2 else None
    lum = np.array([0.2126, 0.7152, 0.0722])
    for n, t in enumerate(tags):
        scene = half(t + '_mv00_in.f16')[::4, ::4, :3]
        m = info(t + '_mvinfo.txt')
        if 'view' not in m:
            print(n, 'no view')
            continue
        view, proj = m['view'][:3, :3], m['proj']
        h, w = scene.shape[:2]
        px = (2 * (np.arange(w) + 0.5) / w - 1) / proj[0, 0]
        py = (1 - 2 * (np.arange(h) + 0.5) / h) / proj[1, 1]
        X, Y = np.meshgrid(px, py)
        # row vectors: p_view = p_world * view; the camera looks along -z in view space
        dv = np.stack([X, Y, -np.ones_like(X)], -1)
        dirs = dv @ view.T
        dirs /= np.linalg.norm(dirs, axis=-1, keepdims=True)
        cube = faces(tags[use] if use is not None else t)
        seen = lookup(cube, dirs)
        ok = np.isfinite(scene).all(-1) & (scene.max(-1) < 5) & (seen.max(-1) < 5)
        # the weapon (lower right) and the edges left out
        ok[int(h * 0.55):, int(w * 0.45):] = False
        out = []
        for name, sel in (('ground', dirs[..., 2] < -0.05), ('up', dirs[..., 2] > 0.02)):
            q = ok & sel
            if q.sum() < 500:
                continue
            a, b = scene[q].mean(0), seen[q].mean(0)
            la, lb = a @ lum, b @ lum
            out.append('%s: screen %.3f (%.3f %.3f %.3f) cube %.3f (%.3f %.3f %.3f) ratio %.2f, g/r %.2f %.2f' %
                       (name, la, *a, lb, *b, lb / max(la, 1e-6), a[1] / max(a[0], 1e-6), b[1] / max(b[0], 1e-6)))
        print('%d %s' % (n, os.path.basename(t)[4:15]), ' | '.join(out))


main()
