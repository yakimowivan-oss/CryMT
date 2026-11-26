"""Motion-compensated residual: per frame the crop's shift against the frame before (phase correlation, integer + parabolic
subpixel), f(t-1) moved by it (bilinear), |f(t) - moved|; mean over frames / mean luma, and maps for two variants."""
import sys, numpy as np
from PIL import Image, ImageDraw
d = sys.argv[1]; x0, y0, x1, y1 = eval(sys.argv[2]); sel = sys.argv[3].split(','); out = sys.argv[4]
names = open(d + '/variants.txt').read().strip().split(',')
data = np.memmap(d + '/stream.raw', dtype=np.uint8, mode='r')
w, h = (int(v) for v in np.frombuffer(data[:8].tobytes(), dtype=np.uint32))
size = 4 + w * h * 3
n = (len(data) - 8) // size - 1
ids = np.array([int(np.frombuffer(data[8 + i * size:12 + i * size].tobytes(), dtype=np.uint32)[0]) for i in range(n)])
cuts = [0] + [i for i in range(1, n) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [n]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 20]
L = np.array([0.2126, 0.7152, 0.0722], np.float32)
def lum(i, pad=24):
    return np.frombuffer(data[8 + i * size + 4:8 + (i + 1) * size].tobytes(), dtype=np.uint8).reshape(h, w, 3)[y0 - pad:y1 + pad, x0 - pad:x1 + pad].astype(np.float32) @ L
def shift_of(a, b):
    A = np.fft.fft2(a - a.mean()); B = np.fft.fft2(b - b.mean())
    R = A * np.conj(B); R /= np.abs(R) + 1e-6
    c = np.real(np.fft.ifft2(R))
    iy, ix = np.unravel_index(np.argmax(c), c.shape)
    def sub(cm, c0, cp):
        den = cm - 2 * c0 + cp
        return 0.0 if abs(den) < 1e-9 else 0.5 * (cm - cp) / den
    H, W = c.shape
    dy = iy + sub(c[(iy - 1) % H, ix], c[iy, ix], c[(iy + 1) % H, ix])
    dx = ix + sub(c[iy, (ix - 1) % W], c[iy, ix], c[iy, (ix + 1) % W])
    if dy > H / 2: dy -= H
    if dx > W / 2: dx -= W
    return dy, dx
def moved(img, dy, dx):
    H, W = img.shape
    yy, xx = np.mgrid[0:H, 0:W].astype(np.float32)
    sy, sx = yy - dy, xx - dx
    sy = np.clip(sy, 0, H - 1.001); sx = np.clip(sx, 0, W - 1.001)
    y0i, x0i = sy.astype(int), sx.astype(int); fy, fx = sy - y0i, sx - x0i
    return (img[y0i, x0i] * (1 - fy) * (1 - fx) + img[y0i + 1, x0i] * fy * (1 - fx) + img[y0i, x0i + 1] * (1 - fy) * fx + img[y0i + 1, x0i + 1] * fy * fx)
tiles = []
for (a, b), name in zip(segs, names):
    if name not in sel: continue
    M = min(100, b - a - 3)
    res, lm, shifts = [], [], []
    E = None
    for t in range(1, M):
        p, c = lum(a + 2 + t - 1), lum(a + 2 + t)
        dy, dx = shift_of(c, p)
        shifts.append(dx)
        r = np.abs(c - moved(p, dy, dx))[24:-24, 24:-24]
        res.append(r.mean()); lm.append(c[24:-24, 24:-24].mean())
        E = r if E is None else E + r
    E /= (M - 1)
    print('%-8s shift/frame %.2f px, residual %.2f, luma %.1f, relative %.4f' % (name, np.mean(shifts), np.mean(res), np.mean(lm), np.mean(res) / np.mean(lm)))
    t = Image.fromarray(np.clip(E * 12, 0, 255).astype(np.uint8)).convert('RGB'); ImageDraw.Draw(t).text((5, 5), name, fill=(255, 255, 0))
    img = Image.fromarray(np.clip(lum(a + 2 + M // 2)[24:-24, 24:-24], 0, 255).astype(np.uint8)).convert('RGB')
    tiles.append(np.hstack([np.asarray(img), np.asarray(t)]))
Image.fromarray(np.vstack(tiles)).save(out)
