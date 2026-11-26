"""Per-frame change of the GI share in a region along the walk, and how it repeats: the mean |a(t)-a(t-1)| per frame index mod 2/4/8."""
import sys, numpy as np
d = sys.argv[1]; var = int(sys.argv[2]); box = eval(sys.argv[3])
data = np.fromfile(d + '/aostream.raw', dtype=np.uint8)
ids, frames, pos = [], [], 0
while pos + 12 <= len(data):
    fid, w, h = (int(v) for v in data[pos:pos + 12].view(np.uint32))
    a = data[pos + 12:pos + 12 + w * h]
    if len(a) < w * h: break
    x0, y0, x1, y1 = box
    ids.append(fid); frames.append(a.reshape(h, w)[int(y0*h):int(y1*h), int(x0*w):int(x1*w)].astype(np.float32)); pos += 12 + w * h
n = len(ids)
cuts = [0] + [i for i in range(1, n) if ids[i] - ids[i - 1] > 5 or ids[i] < ids[i - 1]] + [n]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 10]
st, wk = segs[2 * var], segs[2 * var + 1]
for name, (a, b) in (('still', st), ('walk', wk)):
    b = min(b, a + 120)
    dlt = np.array([np.abs(frames[i] - frames[i - 1]).mean() for i in range(a + 1, b)])
    fids = np.array(ids[a + 1:b])
    print(name, 'mean %.2f' % dlt.mean(), 'by world frame mod 8:', ' '.join('%.2f' % dlt[fids % 8 == k].mean() for k in range(8)))
    print('   first 40:', ' '.join('%.1f' % v for v in dlt[:40]))
