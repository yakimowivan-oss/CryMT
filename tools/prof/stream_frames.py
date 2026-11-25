"""Frames of a user_bugs.ps1 stream as a strip: python tools/prof/stream_frames.py <run dir> <segment index> f1,f2,... out.png [scale 2]"""
import os
import sys
import numpy as np
from PIL import Image, ImageDraw
d, seg, frames, out = sys.argv[1], int(sys.argv[2]), [int(v) for v in sys.argv[3].split(',')], sys.argv[4]
scale = int(sys.argv[5]) if len(sys.argv) > 5 else 2
data = np.fromfile(os.path.join(d, 'stream.raw'), dtype=np.uint8)
w, h = (int(v) for v in data[:8].view(np.uint32))
size = 4 + w * h * 3
n = (len(data) - 8) // size
rec = data[8:8 + n * size].reshape(n, size)
ids = rec[:, :4].copy().view(np.uint32).ravel().astype(np.int64)
cuts = [0] + [i for i in range(1, len(ids)) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [len(ids)]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 40]
a, b = segs[seg]
cols = 4
rows = (len(frames) + cols - 1) // cols
o = Image.new('RGB', (cols * w * scale, rows * h * scale))
for i, f in enumerate(frames):
    im = Image.fromarray(rec[a + f, 4:].reshape(h, w, 3)).resize((w * scale, h * scale), Image.NEAREST)
    ImageDraw.Draw(im).text((4, 2), 'f %d (id %d)' % (f, ids[a + f]), fill=(255, 255, 0))
    o.paste(im, ((i % cols) * w * scale, (i // cols) * h * scale))
o.save(out)
print(b - a, 'frames; size', w, h)
