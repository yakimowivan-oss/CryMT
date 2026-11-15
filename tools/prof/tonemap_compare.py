"""Tone mapping variants of session_spots captures side by side, with numbers:
  python tools/prof/tonemap_compare.py y1,y3,y5,sky1 eng,neu,agx,pun
Per capture: the luminance's median and 5th / 95th percentiles (0..255), the share of the frame near white (>= 250),
the sky's detail (the luminance's spread in the frame's upper quarter) and the shadows' level (the darkest 20 %'s
mean). Writes logs\\spot\\tm_<spot>.png: the variants in a row, half size, labelled."""
import sys
import numpy as np
from PIL import Image, ImageDraw

spots, variants = sys.argv[1].split(','), sys.argv[2].split(',')
D = r'D:\Games\Crysis-RE\logs\spot'


def load(spot, v):
    f = open(rf'{D}\out_{spot}_{v}_frame.ppm', 'rb')
    f.readline()
    line = f.readline()
    while line.startswith(b'#'):
        line = f.readline()
    w, h = map(int, line.split())
    f.readline()
    return np.frombuffer(f.read(), np.uint8).reshape(h, w, 3)


print(f'{"spot":6} {"var":4} {"median":>6} {"p5":>5} {"p95":>5} {"white%":>6} {"skyStd":>6} {"dark20":>6} {"sat":>5}')
for spot in spots:
    tiles = []
    for v in variants:
        try:
            im = load(spot, v)
        except OSError:
            print(f'{spot:6} {v:4} missing')
            continue
        y = im.astype(float) @ [0.2126, 0.7152, 0.0722]
        h = y.shape[0]
        top = y[: h // 4]
        flat = np.sort(y.ravel())
        mx, mn = im.max(-1).astype(float), im.min(-1).astype(float)
        sat = float(((mx - mn) / np.maximum(mx, 1)).mean())
        print(f'{spot:6} {v:4} {np.median(y):6.1f} {np.percentile(y, 5):5.1f} {np.percentile(y, 95):5.1f} '
              f'{(y >= 250).mean() * 100:6.2f} {top.std():6.1f} {flat[: len(flat) // 5].mean():6.1f} {sat:5.3f}')
        t = Image.fromarray(im).resize((im.shape[1] // 2, im.shape[0] // 2), Image.LANCZOS)
        ImageDraw.Draw(t).text((12, 10), v, fill=(255, 255, 0))
        tiles.append(t)
    if tiles:
        out = Image.new('RGB', (sum(t.width for t in tiles), tiles[0].height))
        x = 0
        for t in tiles:
            out.paste(t, (x, 0))
            x += t.width
        out.save(rf'{D}\tm_{spot}.png')
