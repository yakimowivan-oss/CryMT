"""How close fragLib's material shaders are to D3D10's 16 samplers, from the compiled pixel shaders in CryMT's PSO cache
(their RDEF chunks; the engine's own shader cache is compressed). Run after a session that drew the level.
  python tools/prof/pso_samplers.py
2026-11-15, mine: 7696 material pixel shaders; highest sampler slot + 1: 3 at 16, 20 at 15, 50 at 14, 144 at 13 -
so a patch adding samplers to fragLib (SSR on the materials) would break those combinations (flat materials)."""
import struct, collections

data = open(r'D:\Games\Crysis\CryMT\cache\d3d12_psos.bin', 'rb').read()
pos, seen = 0, set()
hist = collections.Counter()
worst = []
while True:
    i = data.find(b'DXBC', pos)
    if i < 0:
        break
    pos = i + 4
    size = struct.unpack_from('<I', data, i + 24)[0]
    if not (32 < size < 4_000_000) or i + size > len(data):
        continue
    b = data[i:i + size]
    h = hash(b)
    if h in seen:
        continue
    seen.add(h)
    n = struct.unpack_from('<I', b, 28)[0]
    rdef = shdr = None
    for k in range(min(n, 16)):
        off = struct.unpack_from('<I', b, 32 + 4 * k)[0]
        tag = b[off:off + 4]
        if tag == b'RDEF':
            rdef = off
        if tag in (b'SHDR', b'SHEX'):
            shdr = off
    if rdef is None or shdr is None:
        continue
    ver = struct.unpack_from('<I', b, shdr + 8)[0]
    if (ver >> 16) != 0:  # program type 0: pixel shader
        continue
    c = rdef + 8
    nb, bo = struct.unpack_from('<II', b, c + 8)
    texnames, s_max = [], 0
    for j in range(nb):
        e = c + bo + 32 * j
        name_off, typ, ret, dim, samples, bind, count, flags = struct.unpack_from('<8I', b, e)
        nm = b[c + name_off:b.index(b'\0', c + name_off)].decode('latin-1')
        if typ == 3:
            s_max = max(s_max, bind + count)
        elif typ == 2:
            texnames.append(nm)
    if not any('CryMT_GISampler' in t for t in texnames):
        continue
    hist[s_max] += 1
    worst.append((s_max, len(texnames), texnames))
print('fragLib pixel shaders:', sum(hist.values()))
print('highest sampler slot + 1 -> count:', sorted(hist.items()))
worst.sort(key=lambda w: -w[0])
for w in worst[:3]:
    print(w[0], w[1], w[2])
