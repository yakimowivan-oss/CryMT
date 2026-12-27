"""Compiles an embedded HLSL shader of CryMT offline with fxc (the back end compiles them only at run time).
  python tools/prof/shader_check.py kGiShader trace filter motion ...   (entry points; cs_5_0 unless -t gives a target)
  python tools/prof/shader_check.py all                                 (every shader in src/crymt/shaders with its entries)
The shaders live in src/crymt/shaders/*.hlsl as C++ raw string literals (R"CRYMT( ... )CRYMT"), included by
D3D12Backend.cpp / BendSss.h; a constant still written inline in D3D12Backend.cpp is read from there.
Prints each entry's result and fxc's errors; exit code 1 when one fails."""
import os, re, subprocess, sys, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
SRC = os.path.join(ROOT, 'src', 'crymt')
FXC = r'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe'

# Every shader, its entry points and target, as the back end compiles them.
ALL = {
    'kGiShader': (['trace', 'filter', 'motion', 'upsample', 'camera', 'exposure', 'sanitize', 'sanitizeOut', 'gtao', 'gtaoBlur',
                   'gtaoApply', 'pvolume', 'envmap', 'probes'], 'cs_5_0'),
    'kVoxShader': (['update', 'view', 'downsample', 'light', 'roof', 'inject'], 'cs_5_0'),
    'kProbeViewShader': (['vsSphere', 'vsLine'], 'vs_5_0'),
    'kProbeViewShader ': (['psSphere', 'psLine'], 'ps_5_0'),
    'kVoxGeomShader': (['voxelize'], 'ps_5_0'),
    'kVfogShader': (['vfog', 'fogRays', 'fogRaysBlur', 'globalFogRays', 'globalFogRaysBlur'], 'cs_5_0'),
    'kWaterShadowShader': (['waterShadow'], 'cs_5_0'),
    'kOptic1pShader': (['vsMain'], 'vs_5_0'),
    'kOptic1pShader ': (['psMain'], 'ps_5_0'),
    'kOptic1pShader  ': (['optic1pLighting'], 'cs_5_0'),
    'kWaterFluidShader': (['initStep', 'fluxStep', 'heightStep', 'foamStep', 'build',
                          'jfaSeed', 'jfaStep', 'jfaResolve', 'jfaNorm',
                          'nsStep', 'nsDiv', 'nsJacobi', 'nsProject', 'foamAdvectFwd'], 'cs_5_0'),
    'kRiverFluidShader': (['riverInit', 'riverFlux', 'riverHeight', 'riverNsDiv', 'riverNsJacobi', 'riverNsProject',
                          'riverFoamAdvectFwd', 'riverFoamStep', 'riverBuild',
                          'riverJfaSeed', 'riverJfaStep', 'riverJfaResolve'], 'cs_5_0'),
    'kHizShader': (['hizInit', 'hizDown'], 'cs_5_0'),
    'kCubeShader': (['cubeDecode', 'cubeDown', 'cubePrefilter', 'cubeGiMean', 'cubeGi', 'cubeGiProbe', 'cubeData'], 'cs_5_0'),
    'kEnv2DShader': (['env2d'], 'cs_5_0'),
    'kPbrEmisBakeShader': (['main'], 'cs_5_0'),
    'kThumbDownscaleShader': (['main'], 'cs_5_0'),
    'kDepthAlignShader': (['AlignDepth'], 'cs_5_0'),
    'kBendSssShader': (['main', 'skinBlur'], 'cs_5_0'),
    'kNearSssShader': (['nearTrace', 'nearTemporal', 'nearAtrous'], 'cs_5_0'),
    'kWeaponDofShader': (['main'], 'cs_5_0'),
    'kMatSsrShader': (['ps'], 'ps_5_0'),  # its vs: -t vs_5_0
    'kMatSsrShader ': (['trace', 'resolve', 'temporal', 'voxSpec'], 'cs_5_0'),
    'kSsrBlurShader': (['downFirst', 'downNext', 'copyScene'], 'cs_5_0'),
    'kSsmsShader': (['prefilter', 'down', 'up', 'composite'], 'cs_5_0'),
    'kTaaShader': (['main', 'sharpen'], 'cs_5_0'),
}

def extract(name):
    name = name.strip()
    for f in ('D3D12Backend.cpp', 'BendSss.h'):
        src = open(os.path.join(SRC, f), encoding='utf-8').read()
        m = re.search(r'const char\* const ' + re.escape(name) + r' =\s*#include "([^"]+)"', src)
        if m:
            text = open(os.path.join(SRC, m.group(1)), encoding='utf-8').read()
            return text[text.index('R"CRYMT(') + len('R"CRYMT('):text.rindex(')CRYMT"')] + '\n'
        m = re.search(r'const char\* const ' + re.escape(name) + r' = R"\((.*?)\n\)";', src, re.S)
        if m:
            return m.group(1) + '\n'
    sys.exit('no shader ' + name)

def check(name, entries, target):
    path = os.path.join(tempfile.gettempdir(), 'crymt_' + name + '.hlsl')
    open(path, 'w', encoding='utf-8').write(extract(name))
    bad = 0
    for e in entries:
        r = subprocess.run([FXC, '/nologo', '/T', target, '/E', e, '/O3', '/Fo', os.devnull, path], capture_output=True, text=True)
        errors = [l for l in (r.stdout + r.stderr).splitlines() if 'error' in l]
        print(('ok   ' if r.returncode == 0 else 'FAIL ') + name + ' ' + e)
        for l in errors[:8]:
            print('     ' + l.replace(path, name))
        bad += r.returncode != 0
    return bad

def check_fraglib_no_pcustom():
    """Forbids pCustom. inside fragLib.cfi patches in Settings.cpp (fragPassCustom differs per shader)."""
    path = os.path.join(SRC, 'settings', 'Settings.cpp')
    src = open(path, encoding='utf-8').read()

    # Collect C++ string constants (raw R"(...)" and adjacent "..." literals) named k*.
    consts = {}
    for m in re.finditer(r'const\s+char\s*\*\s*(?:const\s+)?(k\w+)\s*=\s*R"\((.*?)\)";', src, re.S):
        consts[m.group(1)] = m.group(2)

    def read_call_end(text, open_paren):
        i = open_paren + 1
        depth = 1
        n = len(text)
        while i < n and depth > 0:
            ch = text[i]
            if ch == '/' and i + 1 < n and text[i + 1] == '/':
                nl = text.find('\n', i)
                i = n if nl < 0 else nl + 1
                continue
            if ch == '/' and i + 1 < n and text[i + 1] == '*':
                end = text.find('*/', i + 2)
                i = n if end < 0 else end + 2
                continue
            if ch == 'R' and i + 1 < n and text[i + 1] == '"':
                lp = text.find('(', i + 2)
                if lp > i + 1:
                    delim = text[i + 2:lp]
                    end = text.find(')' + delim + '"', lp + 1)
                    i = n if end < 0 else end + len(delim) + 2
                    continue
            if ch == '"':
                i += 1
                while i < n and text[i] != '"':
                    if text[i] == '\\':
                        i += 1
                    i += 1
                i += 1
                continue
            if ch == '(':
                depth += 1
            elif ch == ')':
                depth -= 1
            i += 1
        return i

    bad = 0
    pat = re.compile(r'\bpCustom\.')
    pat_defined = re.compile(r'\bdefined\s*\(')
    for m in re.finditer(r'\bReplace\s*\(\s*frag\s*,', src):
        end = read_call_end(src, m.start() + m.group(0).find('('))
        call = src[m.start():end]
        line = src.count('\n', 0, m.start()) + 1
        if pat.search(call):
            print(f'FAIL fragLib pCustom in Settings.cpp:{line}')
            for l in call.splitlines():
                if pat.search(l):
                    print('     ' + l.strip()[:140])
            bad += 1
        for ident in set(re.findall(r'\b(k\w+)\b', call)):
            if ident in consts and pat.search(consts[ident]):
                print(f'FAIL fragLib pCustom in {ident} (referenced at Settings.cpp:{line})')
                for l in consts[ident].splitlines():
                    if pat.search(l):
                        print('     ' + l.strip()[:140])
                bad += 1
    for m in re.finditer(r'\bReplace\s*\(\s*(frag|glass|frozenLayer|ice)\s*,', src):
        target = m.group(1)
        end = read_call_end(src, m.start() + m.group(0).find('('))
        call = src[m.start():end]
        line = src.count('\n', 0, m.start()) + 1
        if pat_defined.search(call):
            print(f'FAIL CryFX defined() in Replace({target}, ...) at Settings.cpp:{line}')
            for l in call.splitlines():
                if pat_defined.search(l):
                    print('     ' + l.strip()[:140])
            bad += 1
        for ident in set(re.findall(r'\b(k\w+)\b', call)):
            if ident in consts and pat_defined.search(consts[ident]):
                print(f'FAIL CryFX defined() in {ident} (referenced at Settings.cpp:{line})')
                for l in consts[ident].splitlines():
                    if pat_defined.search(l):
                        print('     ' + l.strip()[:140])
                bad += 1
    if not bad:
        print('ok   fragLib no pCustom. / no CryFX defined()')
    return bad

def main():
    args = sys.argv[1:]
    target = 'cs_5_0'
    if '-t' in args:
        i = args.index('-t')
        target = args[i + 1]
        del args[i:i + 2]
    if args and args[0] == 'all':
        bad = sum(check(n, e, t) for n, (e, t) in ALL.items())
        bad += check_fraglib_no_pcustom()
    else:
        bad = check(args[0], args[1:], target)
    sys.exit(1 if bad else 0)

main()
