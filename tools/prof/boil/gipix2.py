import sys, numpy as np
d = sys.argv[1]; px = eval(sys.argv[2])
data = np.fromfile(d + '/aostream.raw', dtype=np.uint8)
ids, frames, pos = [], [], 0
while pos + 12 <= len(data):
    fid, w, h = (int(v) for v in data[pos:pos + 12].view(np.uint32))
    a = data[pos + 12:pos + 12 + w * h]
    if len(a) < w * h: break
    ids.append(fid); frames.append(a.reshape(h, w)); pos += 12 + w * h
n = len(ids)
cuts = [0] + [i for i in range(1, n) if ids[i] - ids[i - 1] > 5 or ids[i] < ids[i - 1]] + [n]
segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 10]
print([(b - a) for a, b in segs])
for si in eval(sys.argv[3]):
    a, b = segs[si]
    print('seg', si, 'jitter phase', ids[a + 2] % 16)
    for (x, y) in px:
        print('  ', (x, y), ' '.join('%3d' % frames[t][y, x] for t in range(a + 2, min(b, a + 26))))
