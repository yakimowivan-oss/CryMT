"""Engine curve (1 - exp(-x), gamma space) vs PBR Neutral / AgX / AgX punchy on lin = s * x^2.2, display = op^(1/2.2)."""
import numpy as np

S2R = np.array([[0.6274, 0.3293, 0.0433], [0.0691, 0.9195, 0.0113], [0.0164, 0.0880, 0.8956]])
R2S = np.array([[1.6605, -0.5876, -0.0728], [-0.1246, 1.1329, -0.0083], [-0.0182, -0.1006, 1.1187]])
INS = np.array([[0.856627153315983, 0.0951212405381588, 0.0482516061458583],
                [0.137318972929847, 0.761241990602591, 0.101439036467562],
                [0.11189821299995, 0.0767994186031903, 0.811302368396859]])
OUTS = np.array([[1.1271005818144368, -0.11060664309660323, -0.016493938717834573],
                 [-0.1413297634984383, 1.157823702216272, -0.016493938717834257],
                 [-0.14132976349843826, -0.11060664309660294, 1.2519364065950405]])
LW = np.array([0.2126, 0.7152, 0.0722])


def neutral(c):
    c = np.array(c, float)
    x = c.min(-1, keepdims=True)
    off = np.where(x < 0.08, x - 6.25 * x * x, 0.04)
    c = c - off
    p = c.max(-1, keepdims=True)
    ks, d = 0.76, 0.24
    pn = 1 - d * d / (p + d - ks)
    g = 1 - 1 / (0.15 * (p - pn) + 1)
    comp = c * (pn / np.maximum(p, 1e-6))
    comp = comp * (1 - g) + pn * g
    return np.where(p < ks, c, comp)


def agx(c, punchy=False):
    c = np.array(c, float) @ S2R.T @ INS.T
    v = (np.log2(np.maximum(c, 1e-10)) + 12.47393) / (4.026069 + 12.47393)
    v = np.clip(v, 0, 1)
    v2 = v * v; v4 = v2 * v2
    v = 15.5 * v4 * v2 - 40.14 * v4 * v + 31.96 * v4 - 6.868 * v2 * v + 0.4298 * v2 + 0.1191 * v - 0.00232
    if punchy:
        v = np.power(np.maximum(v, 0), 1.35)
        l = (v * LW).sum(-1, keepdims=True)
        v = l + 1.4 * (v - l)
    v = v @ OUTS.T
    v = np.power(np.maximum(v, 0), 2.2)
    return np.clip(v @ R2S.T, 0, 1)


def disp(op, x, s):
    lin = s * np.power(np.maximum(x, 0), 2.2)
    g = np.stack([lin, lin, lin], -1)
    return np.power(op(g)[..., 1], 1 / 2.2)


ops = {'neutral': neutral, 'agx': agx, 'punchy': lambda c: agx(c, True)}
xs = np.array([0.05, 0.1, 0.2, 0.3, 0.45, 0.6, 0.8, 1.0, 1.5, 2.0, 3.0, 4.0, 6.0])
eng = 1 - np.exp(-xs)
# scale: match the engine's display at x = 0.45 .. 0.8 (mid tones) in least squares over a scale grid
mid = (xs >= 0.3) & (xs <= 1.0)
print('x       ' + ' '.join(f'{x:6.2f}' for x in xs))
print('engine  ' + ' '.join(f'{v:6.3f}' for v in eng))
for name, op in ops.items():
    best = min(np.exp(np.linspace(np.log(0.05), np.log(20), 600)), key=lambda s: ((disp(op, xs[mid], s) - eng[mid]) ** 2).sum())
    for s in (best,):
        print(f'{name[:7]:7} ' + ' '.join(f'{v:6.3f}' for v in disp(op, xs, s)) + f'   s={s:.3f}')
