r"""Makes src\crymt_wars: CryMT's source for Crysis Wars 6729 (git-ignored), from src\crymt with
  - every 0x3xxxxxxx literal of the address map (tools\prof\addrmap.py) replaced by the Wars address,
  - the build-specific edits below (module stamps, interface slots, an RVA),
  - RenderLevelSites.h generated for Wars' Cry3DEngine (tools\prof\level_sites.py).
Then: build.ps1 -Only CryMTWars -> build\CryMT_Wars.dll (install as CryMT\CryMT.dll in the Wars folder).
  tools\venv\Scripts\python.exe tools\build_wars.py
"""
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, 'src', 'crymt')
DST = os.path.join(ROOT, 'src', 'crymt_wars')
WARS = r'D:\Games\Crysis Wars'
PY = os.path.join(ROOT, 'tools', 'venv', 'Scripts', 'python.exe')
MAP = os.path.join(ROOT, 'logs', 'addrmap_wars.tsv')
# Literals in a module's range that are not module addresses (the same in every build).
NOT_MODULE = {0x34000000}  # CryMT's stub cave for the per-thread render level (CryMT.cpp InstallThreadLevel)

# (file, old, new, expected count): exact text edits; the build stops when a count differs (the source moved on).
EDITS = [
    ('CryMT.cpp', '{L"CrySystem.dll", 0x47D6E0A0, 0x2FC000, 0x36500000},', '{L"CrySystem.dll", 0x49D158E7, 0x303000, 0x36500000},', 1),
    ('CryMT.cpp', '{L"CryRenderD3D10.dll", 0x47D6DBAA, 0xA9E000, 0x38000000},', '{L"CryRenderD3D10.dll", 0x49D15813, 0xAA1000, 0x38000000},', 1),
    ('CryMT.cpp', '{L"Cry3DEngine.dll", 0x47D6E566, 0x25C000, 0x30000000},', '{L"Cry3DEngine.dll", 0x49D159CA, 0x25E000, 0x30000000},', 1),
    ('CryMT.cpp', '{L"CryAnimation.dll", 0x47D6E4D7, 0x1BC000, 0x31500000},', '{L"CryAnimation.dll", 0x49D15989, 0x1BC000, 0x31500000},', 1),
    ('CryMT.cpp', 'is not the Crysis 1.2.1 64-bit build 6156 module', 'is not the Crysis Wars 64-bit build 6729 module', 1),
    ('engine/console_save.inc', 'stamp == 0x47D6DE82', 'stamp == 0x49D15892', 2),            # CryAction
    ('engine/console_save.inc', 'stamp == 0x47D6E17A', 'stamp == 0x49D15913', 1),            # CryInput
    ('engine/console_save.inc', 'base + 0x370188', 'base + 0x36FA18', 1),                    # CXmlSaveGame vtable
    ('engine/console_save.inc', 'base + 0x380C78', 'base + 0x3804E8', 1),                    # CXMLRichSaveGame vtable
    ('engine/console_save.inc', '[0x280 / 8]', '[0x290 / 8]', 1),                            # ISystem::GetViewCamera: +2 slots in Wars
    ('engine/console_save.inc', '(tod))[4])(tod)', '(tod))[5])(tod)', 1),                    # ITimeOfDay::GetTime (ResetVariables at 3)
    ('engine/console_save.inc', '(tod))[3])(tod, hours, force)', '(tod))[4])(tod, hours, force)', 1),  # ITimeOfDay::SetTime
    ('engine/render_thread.inc', '[0x280 / 8]', '[0x290 / 8]', 1),                           # ISystem::GetViewCamera in CasterCensus
    ('engine/locks_fences.inc', 'TimeDateStamp != 0x47D6E2DF', 'TimeDateStamp != 0x49D15938', 1),  # CryPhysics (same size 0x451000)
    ('engine/skinning_level.inc', 'mod + 0xBBAA8', 'mod + 0xBBAD8', 1),                      # CRenderProxy's IRenderNode vtable (RTTI)
]


def main():
    if not os.path.exists(MAP):
        sys.exit('no %s: run tools\\prof\\addrmap.py "%s" -src manual=tools\\prof\\addrmap_wars_manual.tsv out=%s' % (MAP, WARS, MAP))
    amap = {}
    for line in open(MAP):
        p = line.rstrip('\n').split('\t')
        if len(p) >= 3 and p[2] != '-':
            amap[int(p[1], 16)] = int(p[2], 16)
    # Every 6156 address in the code must be in the map, else it would stay a 6156 address in the Wars build (2026-11-19).
    # Only addresses inside the game modules' images count (0x34000000, CryMT's own stub cave, is the same in both).
    ranges = []
    for fn in os.listdir(r'D:\Games\Crysis\Bin64'):
        if fn.lower().endswith('.dll'):
            with open(os.path.join(r'D:\Games\Crysis\Bin64', fn), 'rb') as f:
                h = f.read(4096)
            if h[:2] == b'MZ':
                pe = int.from_bytes(h[0x3C:0x40], 'little')
                if h[pe:pe + 4] == b'PE\0\0' and int.from_bytes(h[pe + 24:pe + 26], 'little') == 0x20B:
                    b = int.from_bytes(h[pe + 48:pe + 56], 'little')
                    ranges.append((b, b + int.from_bytes(h[pe + 80:pe + 84], 'little')))
    unmapped = set()
    for dirpath, dirs, files in os.walk(SRC):
        dirs[:] = [x for x in dirs if not (dirpath == SRC and x == 'build')]
        for fn in files:
            if fn.endswith(('.cpp', '.h', '.inc')):
                for line in open(os.path.join(dirpath, fn), encoding='utf-8', errors='replace'):
                    for m in re.finditer(r'0x(3[0-9A-Fa-f]{7})\b', line.split('//')[0]):
                        v = int(m.group(1), 16)
                        if v not in amap and v not in NOT_MODULE and any(lo <= v < hi for lo, hi in ranges):
                            unmapped.add('%s:%s' % (fn, m.group(1).upper()))
    if unmapped:
        sys.exit('addresses not in %s (run tools\\prof\\addrmap.py again): %s' % (MAP, ' '.join(sorted(unmapped)[:12])))
    if os.path.exists(DST):
        shutil.rmtree(DST)
    # Source files only: src\crymt\build holds junctions to cache, logs (tens of GB) and streamline (2026-11-18: the
    # first version copied through them for minutes).
    def ignore(d, names):
        out = {n for n in names if n == 'build' and d == SRC}
        for n in names:
            p = os.path.join(d, n)
            if os.path.isdir(p) and (os.path.islink(p) or os.path.isjunction(p) if hasattr(os.path, 'isjunction') else os.path.islink(p)):
                out.add(n)
        return out
    shutil.copytree(SRC, DST, ignore=ignore)
    print('copied: %d files' % sum(len(f) for _, _, f in os.walk(DST)), flush=True)
    used = set()
    lit = re.compile(r'0x(3[0-9A-Fa-f]{7})\b')
    for dirpath, _, files in os.walk(DST):
        for fn in files:
            if not fn.endswith(('.cpp', '.h', '.inc')):
                continue
            path = os.path.join(dirpath, fn)
            text = open(path, encoding='utf-8', newline='').read()

            def sub(m):
                v = int(m.group(1), 16)
                if v in amap:
                    used.add(v)
                    return '0x%08X' % amap[v]
                return m.group(0)
            new = lit.sub(sub, text)
            if new != text:
                open(path, 'w', encoding='utf-8', newline='').write(new)
    missing = [a for a in amap if a not in used]
    print('literals: %d of %d map entries used' % (len(used), len(amap)), flush=True)
    if missing:
        sys.exit('map entries not found in the source: %s' % ' '.join('%X' % a for a in missing[:10]))
    for fn, old, new, count in EDITS:
        path = os.path.join(DST, fn)
        text = open(path, encoding='utf-8', newline='').read()
        n = text.count(old)
        if n != count:
            sys.exit('%s: "%s" found %d times, expected %d' % (fn, old, n, count))
        open(path, 'w', encoding='utf-8', newline='').write(text.replace(old, new))
    print('edits: %d applied' % len(EDITS), flush=True)
    # Wars' table of the render level's 100 sites: generated once (the Wars DLL never changes; level_sites.py takes 1-2
    # minutes of disassembly), kept in tools\prof\wars; --regen makes it again.
    hdr = os.path.join(DST, 'RenderLevelSites.h')
    kept = os.path.join(ROOT, 'tools', 'prof', 'wars', 'RenderLevelSites.h')
    if '--regen' in sys.argv or not os.path.exists(kept):
        print('RenderLevelSites.h: generating for Wars (1-2 minutes) ...', flush=True)
        r = subprocess.run([PY, os.path.join(ROOT, 'tools', 'prof', 'level_sites.py'), '--header', kept, '--dll',
                            os.path.join(WARS, 'Bin64', 'Cry3DEngine.dll'), '--target', '%X' % amap[0x302008E0]], capture_output=True, text=True)
        if r.returncode != 0 or 'header written: 100 sites' not in r.stdout:
            sys.exit('level_sites.py failed: ' + r.stdout[-300:] + r.stderr[-300:])
    text = open(kept, encoding='utf-8').read()
    if 'stamp 0x49D159CA' not in text or 'level 0x%08X' % amap[0x302008E0] not in text:
        sys.exit('%s is not for Wars Cry3DEngine 0x49D159CA / level %X: run with --regen' % (kept, amap[0x302008E0]))
    shutil.copyfile(kept, hdr)
    print('RenderLevelSites.h: Wars, 100 sites (level %X)' % amap[0x302008E0], flush=True)
    print('ready: build.ps1 -Only CryMTWars')


main()
