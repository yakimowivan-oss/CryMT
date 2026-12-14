"""Offline compiler check for CryMT's patched Water.cfx (WaterVS and WaterPS at RT80401 / RTc0401 QUALITY_VERYHIGH)
using both fxc.exe (/Fc instruction & temp register counts) and C:\\Windows\\System32\\d3dx10_34.dll
(D3DX10CompileFromMemory -> D3DCompiler_34.dll) with a 10s hang timeout.

Usage:
  python tools/prof/water_compile_check.py [--pak path/to/zzCryMT.pak]
"""
import argparse
import ctypes
import datetime
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
FXC = r'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\fxc.exe'
STOCK_PAK = r'D:\Games\Crysis\Game\Shaders.pak'
TEST_PAK = os.path.join(ROOT, 'logs', 'pak', 'Game', 'zzCryMT.pak')

MAX_PS_INSNS = 1950
MAX_PS_TEMPS = 38
MAX_D3D10_SEC = 1.0
TIMEOUT_D3D10_SEC = 10.0


def make_defines(q0: str, q1: str, s4: str):
    return [
        ('D3D10', '1'),
        ('DX10', '1'),
        ('SUN_SHINE', '1'),
        ('WAVE_DECAL', '0'),
        ('SCREEN_SPACE_GRID', '0'),
        ('NO_REFRACTION_BUMP', '0'),
        ('FAKE_CAMERA_MOVEMENT', '0'),
        ('_RT_FOG', '1'),
        ('_RT_QUALITY', q0),
        ('_RT_QUALITY1', q1),
        ('_RT_HDR_MODE', '1'),
        ('_RT_GSM_COMBINED', '1'),
        ('_RT_SAMPLE4', s4),
        ('_RT_DEBUG0', '0'),
        ('_RT_DEBUG1', '0'),
        ('_RT_DEBUG2', '0'),
        ('_RT_DEBUG3', '0'),
    ]


class D3D10ShaderMacro(ctypes.Structure):
    _fields_ = [('Name', ctypes.c_char_p), ('Definition', ctypes.c_char_p)]


def run_d3d10_worker(hlsl_path: str, entry: str, profile: str, q0: str, q1: str, s4: str) -> int:
    src = open(hlsl_path, 'rb').read()
    d3dx10 = ctypes.WinDLL(r'C:\Windows\System32\d3dx10_34.dll')
    fn = d3dx10.D3DX10CompileFromMemory
    fn.argtypes = [
        ctypes.c_char_p,
        ctypes.c_size_t,
        ctypes.c_char_p,
        ctypes.POINTER(D3D10ShaderMacro),
        ctypes.c_void_p,
        ctypes.c_char_p,
        ctypes.c_char_p,
        ctypes.c_uint,
        ctypes.c_uint,
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_void_p),
        ctypes.POINTER(ctypes.c_void_p),
        ctypes.c_void_p,
    ]
    fn.restype = ctypes.c_long

    defs = make_defines(q0, q1, s4)
    arr_t = D3D10ShaderMacro * (len(defs) + 1)
    macros = arr_t()
    for i, (k, v) in enumerate(defs):
        macros[i].Name = k.encode('ascii')
        macros[i].Definition = v.encode('ascii')
    macros[len(defs)].Name = None
    macros[len(defs)].Definition = None

    shader = ctypes.c_void_p()
    err = ctypes.c_void_p()
    flags = 0x1000  # D3D10_SHADER_ENABLE_BACKWARDS_COMPATIBILITY
    t0 = time.perf_counter()
    tc0 = time.thread_time()
    hr = fn(src, len(src), os.path.basename(hlsl_path).encode('ascii'), macros, None,
            entry.encode('ascii'), profile.encode('ascii'), flags, 0, None,
            ctypes.byref(shader), ctypes.byref(err), None)
    dt = time.perf_counter() - t0
    dtc = time.thread_time() - tc0
    print(f'D3DX10CompileFromMemory {entry} ({profile}): hr=0x{hr & 0xffffffff:08x} time={dt:.3f}s cpu={dtc:.3f}s')
    if err.value:
        # ID3D10Blob vtable: [0] QI, [1] AddRef, [2] Release, [3] GetBufferPointer, [4] GetBufferSize
        vtbl = ctypes.cast(ctypes.cast(err.value, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
        get_ptr = ctypes.WINFUNCTYPE(ctypes.c_char_p, ctypes.c_void_p)(vtbl[3])
        msg = get_ptr(err.value)
        if msg:
            for l in msg.decode('latin1', errors='replace').splitlines():
                if 'error' in l.lower() or 'warning X' in l:
                    print('  ' + l)
    return 0 if hr == 0 else 1


def strip_cryfx_angles(text: str) -> str:
    """Remove < ... > CryFX annotation blocks outside comments/strings."""
    out = []
    i = 0
    n = len(text)
    in_line_cmt = False
    in_blk_cmt = False
    in_str = False
    depth = 0
    while i < n:
        c = text[i]
        c2 = text[i:i + 2]
        if in_line_cmt:
            out.append(c)
            if c == '\n':
                in_line_cmt = False
            i += 1
        elif in_blk_cmt:
            if c2 == '*/':
                out.append('*/')
                in_blk_cmt = False
                i += 2
            else:
                if c == '\n':
                    out.append(c)
                i += 1
        elif in_str:
            if depth == 0:
                out.append(c)
            if c == '\\' and i + 1 < n:
                i += 2
                if depth == 0:
                    out.append(text[i - 1])
                continue
            if c == '"':
                in_str = False
            i += 1
        elif depth > 0:
            if c == '"':
                in_str = True
                i += 1
            elif c == '<':
                depth += 1
                i += 1
            elif c == '>':
                depth -= 1
                i += 1
            else:
                if c == '\n':
                    out.append(c)
                i += 1
        else:
            if c2 == '//':
                in_line_cmt = True
                out.append('//')
                i += 2
            elif c2 == '/*':
                in_blk_cmt = True
                out.append('/*')
                i += 2
            elif c == '"':
                in_str = True
                out.append(c)
                i += 1
            elif c == '<' and (i + 1 < n and text[i + 1] not in ('=', '<') and not text[i + 1:i + 2].isdigit()):
                j = i + 1
                found_semi = False
                bad = False
                d2 = 1
                s2 = False
                while j < n and d2 > 0:
                    cj = text[j]
                    if s2:
                        if cj == '"':
                            s2 = False
                    elif cj == '"':
                        s2 = True
                    elif cj in ('{', '}', '#'):
                        bad = True
                        break
                    elif cj == '<':
                        d2 += 1
                    elif cj == '>':
                        d2 -= 1
                    elif cj == ';':
                        found_semi = True
                    j += 1
                inner = text[i + 1:j - 1]
                is_annot = any(k in inner for k in ('string ', 'psregister', 'vsregister', 'register =', 'register=', 'UIName', 'UIWidget', 'UIHelp', 'UIMin', 'UIMax', 'Script'))
                if not bad and d2 == 0 and is_annot:
                    depth = 1
                    i += 1
                else:
                    out.append(c)
                    i += 1
            else:
                out.append(c)
                i += 1
    return ''.join(out)


def strip_techniques(text: str) -> str:
    """Remove `technique Name [<...>] { ... }` blocks by balancing braces."""
    out = []
    pos = 0
    for m in re.finditer(r'(?m)^\s*technique\s+\w+[^{;]*\{', text):
        if m.start() < pos:
            continue
        out.append(text[pos:m.start()])
        j = m.end()
        depth = 1
        while j < len(text) and depth > 0:
            if text[j] == '{':
                depth += 1
            elif text[j] == '}':
                depth -= 1
            j += 1
        out.append('\n' * text[m.start():j].count('\n'))
        pos = j
    out.append(text[pos:])
    return ''.join(out)


def preprocess_cryfx(text: str) -> str:
    text = text.replace('\r\n', '\n')
    text = re.sub(r'\\\n', ' ', text)
    # Replace %MACRO tokens
    text = re.sub(r'%([A-Za-z_][A-Za-z0-9_]*)', r'\1', text)
    # Remove CryFX-only preprocessor lines
    text = re.sub(r'^\s*#register_env\b.*$', '', text, flags=re.M)
    text = re.sub(r'^\s*#ifcvar\b.*$', '#if 0', text, flags=re.M)
    # Convert CryFX `#ifdef A || B` to `#if defined(A) || defined(B)`
    def fix_ifdef_or(m):
        expr = re.sub(r'\b([A-Za-z_][A-Za-z0-9_]*)\b', r'defined(\1)', m.group(1))
        return '#if ' + expr
    text = re.sub(r'^\s*#ifdef\s+([A-Za-z0-9_\s\|\&\!\(\)]*\|\|[^\n]*)$', fix_ifdef_or, text, flags=re.M)
    # Remove float Script : STANDARDSGLOBAL <...>;
    text = re.sub(r'float\s+Script\s*:\s*STANDARDSGLOBAL\s*<.*?>\s*;', '', text, flags=re.S)
    # Remove CryFX annotations <...>
    text = strip_cryfx_angles(text)
    # Remove technique blocks (after annotations so `<string ...>` inside technique header are stripped)
    text = strip_techniques(text)
    # Collapse both `= sampler_state { ... }` and direct `sampler* name { Texture = ...; }` blocks
    text = re.sub(r'(sampler(?:2D|3D|CUBE|2D_native)\s+\w+(?:\s*:\s*register\s*\([^)]+\))?)\s*(?:=\s*sampler_state\s*)?\{[^}]*\}', r'\1', text, flags=re.S)
    text = re.sub(r'=\s*sampler_state\s*\{.*?\}', '', text, flags=re.S)
    text = re.sub(r'\bsampler_state\s*\{.*?\}', '', text, flags=re.S)
    # Drop CryFX { PI_FromObject[...], PF_time ... } initializers and semantic array indices
    text = re.sub(r'=\s*\{[^;]*?\bP[IBF]_[A-Za-z0-9_]+[^;]*?\}', '', text, flags=re.S)
    text = re.sub(r':\s*(P[IBF]_[A-Za-z0-9_]+)\[\d+\]', r': \1', text)
    # Collapse CryFX-only `#define NAME \ ... #if ...` macros (not valid standard HLSL)
    def fix_ifdef_macro(m):
        name = m.group(1)
        if name in ('INST_STREAM_POS', 'INST_STREAM_CUSTOM'):
            return f'#define {name}'
        return m.group(0)
    text = re.sub(r'^\s*#define\s+(INST_STREAM_POS|INST_STREAM_CUSTOM)\b(?:[^\n]*\\\n)*[^\n]*', fix_ifdef_macro, text, flags=re.M)
    text = re.sub(r'\s*:\s*register\s*\(\s*s\d+\s*\)', '', text)
    # Assign TEXCOORD0..15 per struct block
    def fix_struct(m):
        blk = m.group(0)
        idx = 0
        out_lines = []
        for l in blk.splitlines():
            if 'TEXCOORDN' in l:
                l = l.replace('TEXCOORDN', f'TEXCOORD{idx}', 1)
                idx += 1
            out_lines.append(l)
        return '\n'.join(out_lines)
    text = re.sub(r'\bstruct\s+\w+\s*\{.*?\}', fix_struct, text, flags=re.S)
    text = text.replace('return rgbe.rgb * fScale);', 'return rgbe.rgb * fScale;')
    text = text.replace('3.402823466e+38', '3.4e38')
    return text


def build_combined_hlsl(work_dir: str, test_pak: str) -> str:
    cryfx_dir = os.path.join(work_dir, 'Shaders', 'HWScripts', 'CryFX')
    os.makedirs(cryfx_dir, exist_ok=True)
    with zipfile.ZipFile(STOCK_PAK) as z:
        for n in z.namelist():
            if not n.endswith('/') and n.startswith('Shaders/HWScripts/CryFX/'):
                dst = os.path.join(work_dir, n)
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                open(dst, 'wb').write(z.read(n))
    with zipfile.ZipFile(test_pak) as z:
        for n in z.namelist():
            if not n.endswith('/') and n.startswith('Shaders/HWScripts/CryFX/'):
                dst = os.path.join(work_dir, n)
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                open(dst, 'wb').write(z.read(n))

    included = set()

    def expand(fname: str) -> str:
        if fname in included:
            return ''
        included.add(fname)
        fpath = os.path.join(cryfx_dir, fname)
        raw = open(fpath, encoding='latin1').read()
        pre = preprocess_cryfx(raw)
        lines = []
        for l in pre.splitlines():
            m = re.match(r'^\s*#include\s+"([^"]+)"', l)
            if m:
                inc = m.group(1)
                lines.append(f'// --- begin {inc} ---')
                lines.append(expand(inc))
                lines.append(f'// --- end {inc} ---')
            else:
                lines.append(l)
        return '\n'.join(lines)

    body = expand('Water.cfx')
    # CryFX defines D3D10 semantic aliases & half in D3D10
    header = (
        '#define sampler2D_native sampler2D\n'
        '#define LOG(b, x) (log(max(x, 1e-6)) / log(b))\n'
        'struct fragPassCustom { int _dummy; };\n'
        'struct fragLightPassCustom { int _dummy; };\n'
    )
    combined = header + body
    out_path = os.path.join(work_dir, 'Water_combined.hlsl')
    open(out_path, 'w', encoding='latin1').write(combined)
    return out_path


def run_fxc(hlsl_path: str, entry: str, profile: str, asm_path: str, q0: str, q1: str, s4: str):
    cmd = [FXC, '/nologo', '/Gec', '/O3', '/T', profile, '/E', entry, '/Fc', asm_path, '/Fo', os.devnull]
    for k, v in make_defines(q0, q1, s4):
        cmd.append(f'/D{k}={v}')
    cmd.append(hlsl_path)
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print(f'fxc FAIL {entry} ({profile}):')
        errs = [l for l in (r.stdout + r.stderr).splitlines() if 'error' in l.lower()]
        print('\n'.join(errs[:25]) if errs else (r.stdout + r.stderr)[-2500:])
        sys.exit(1)
    asm = open(asm_path, encoding='latin1', errors='replace').read()
    m_insns = re.search(r'approximately\s+(\d+)\s+instruction\s+slots\s+used', asm, re.I)
    m_temps = re.search(r'dcl_temps\s+(\d+)', asm)
    insns = int(m_insns.group(1)) if m_insns else -1
    temps = int(m_temps.group(1)) if m_temps else 0
    print(f'fxc {entry} ({profile}): insns={insns}, temps={temps}')
    return insns, temps


def main():
    if len(sys.argv) == 8 and sys.argv[1] == '--d3d10':
        sys.exit(run_d3d10_worker(sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5], sys.argv[6], sys.argv[7]))

    parser = argparse.ArgumentParser(description='Offline compiler check for patched Water.cfx')
    parser.add_argument('--pak', default=TEST_PAK, help='Path to zzCryMT.pak to validate')
    args = parser.parse_args()
    test_pak = os.path.abspath(args.pak)
    if not os.path.isfile(test_pak):
        print(f'ERROR: pak not found: {test_pak}', file=sys.stderr)
        sys.exit(2)
    st = os.stat(test_pak)
    ts = datetime.datetime.fromtimestamp(st.st_mtime).strftime('%Y-%m-%d %H:%M:%S')
    print(f'Checking pak: {test_pak} ({st.st_size} bytes, mtime {ts})')

    work_dir = os.path.join(tempfile.gettempdir(), 'crymt_water_check')
    if os.path.exists(work_dir):
        shutil.rmtree(work_dir)
    os.makedirs(work_dir, exist_ok=True)
    hlsl_path = build_combined_hlsl(work_dir, test_pak)

    failed = False
    perms = [
        ('RT80401', '0', '1', '0'),
        ('RTc0401', '1', '1', '0'),
        ('RT80401_S4', '0', '1', '1'),
        ('RTc0401_S4', '1', '1', '1'),
    ]
    for pname, q0, q1, s4 in perms:
        print(f'=== {pname} (_RT_QUALITY={q0}, _RT_QUALITY1={q1}, _RT_SAMPLE4={s4}) ===')
        vs_insns, vs_temps = run_fxc(hlsl_path, 'WaterVS', 'vs_4_0', os.path.join(work_dir, f'WaterVS_{pname}.asm'), q0, q1, s4)
        ps_insns, ps_temps = run_fxc(hlsl_path, 'WaterPS', 'ps_4_0', os.path.join(work_dir, f'WaterPS_{pname}.asm'), q0, q1, s4)

        for entry, prof in [('WaterVS', 'vs_4_0'), ('WaterPS', 'ps_4_0')]:
            t0 = time.perf_counter()
            try:
                r = subprocess.run(
                    [sys.executable, __file__, '--d3d10', hlsl_path, entry, prof, q0, q1, s4],
                    capture_output=True, text=True, timeout=TIMEOUT_D3D10_SEC,
                )
                dt = time.perf_counter() - t0
                print(r.stdout.strip())
                if r.stderr.strip():
                    print(r.stderr.strip())
                if 'warning X4000' in r.stdout or 'warning X4000' in r.stderr:
                    print(f'FAIL: {pname} {entry} emitted warning X4000')
                    failed = True
                m_time = re.search(r'\btime=(\d+(?:\.\d+)?)s\b', r.stdout)
                pure_dt = float(m_time.group(1)) if m_time else dt
                if r.returncode != 0 or pure_dt > MAX_D3D10_SEC:
                    print(f'FAIL: {pname} {entry} {prof} rc={r.returncode} time={pure_dt:.3f}s (wall={dt:.2f}s, limit {MAX_D3D10_SEC}s)')
                    failed = True
            except subprocess.TimeoutExpired:
                print(f'HANG/TIMEOUT: {pname} {entry} ({prof}) exceeded {TIMEOUT_D3D10_SEC}s!')
                failed = True

        if ps_insns < 0 or ps_insns > MAX_PS_INSNS:
            print(f'FAIL: {pname} WaterPS insns={ps_insns} (limit <= {MAX_PS_INSNS})')
            failed = True
        if ps_temps > MAX_PS_TEMPS:
            print(f'FAIL: {pname} WaterPS temps={ps_temps} (limit <= {MAX_PS_TEMPS})')
            failed = True
    if failed:
        sys.exit(1)
    print('OK: WaterVS & WaterPS passed fxc + d3dx10_34.dll (D3DCompiler_34.dll) checks!')


if __name__ == '__main__':
    main()
