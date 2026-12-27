"""Phase 2 profiler report: resolves CrySampler2 stacks using PE .pdata (with UNW_FLAG_CHAININFO coalescing),
Ghidra name tables (names_6156.txt, names_vtables_6156.txt), and llvm-nm on build/CryMT.dll.

Usage:
  phase2_report.py <clean_dir> <sample_prefix> <main_idx> <rt_idx> [top=25] [stream_idx=-1]
"""
import bisect
import os
import re
import struct
import subprocess
import sys
from collections import Counter, defaultdict

BIN_DIR = r"D:\Games\Crysis\Bin64"
GHIDRA_NAMES = [
    r"D:\Games\Crysis-RE\tools\prof\ghidra\names_6156.txt",
    r"D:\Games\Crysis-RE\tools\prof\ghidra\names_vtables_6156.txt",
]
LLVM_NM = r"D:\Games\Crysis-RE\tools\llvm\bin\llvm-nm.exe"
CRYMT_SYM_DLL = r"D:\Games\Crysis-RE\build\sym\CryMT.dll"
CRYMT_REL_DLL = r"D:\Games\Crysis-RE\build\CryMT.dll"

KNOWN_EXTRA = {
    ("Cry3DEngine.dll", 0x3007CFA0): "CPartManager::Update",
    ("Cry3DEngine.dll", 0x30071C60): "CParticleContainer::Render",
    ("Cry3DEngine.dll", 0x301A37C0): "COctreeNode::Render",
    ("Cry3DEngine.dll", 0x300EE220): "CObjManager::RenderObject",
    ("Cry3DEngine.dll", 0x300EAB10): "CObjManager::IsBoxOccluded",
    ("Cry3DEngine.dll", 0x301402F0): "CCoverageBuffer::IsObjectVisible",
    ("Cry3DEngine.dll", 0x3010D270): "RenderPotentialOccludersIntoCoverageBuffer",
    ("Cry3DEngine.dll", 0x30102740): "PrepareLightSourcesForRendering",
    ("Cry3DEngine.dll", 0x3010AAC0): "RenderInner",
    ("Cry3DEngine.dll", 0x3010E800): "RenderScene",
    ("Cry3DEngine.dll", 0x30101C60): "C3DEngine::InitShadowFrustums",
    ("Cry3DEngine.dll", 0x301B1300): "CShadowCache::GatherCasters",
    ("Cry3DEngine.dll", 0x301B1710): "CShadowCache::PrepareFrustum",
    ("Cry3DEngine.dll", 0x301AF640): "CShadowCache::CollectCasterNodes",
    ("Cry3DEngine.dll", 0x300EF2D0): "CObjManager::RenderShadowCaster",
    ("Cry3DEngine.dll", 0x300E6B10): "PerTriLightTest_300E6B10",
    ("Cry3DEngine.dll", 0x300B4090): "CTerrain::Render",
    ("Cry3DEngine.dll", 0x300C2E00): "CTerrainNode::Render",
    ("Cry3DEngine.dll", 0x300D2980): "CVegetation::Render",
    ("Cry3DEngine.dll", 0x300F8132): "C3DEngine::Update",
    ("Cry3DEngine.dll", 0x300E9C70): "CObjManager::Update",
    ("CrySystem.dll", 0x365378E0): "CSystem::Update_AI_tail",
    ("CryRenderD3D10.dll", 0x380A4480): "FX_ProcessBatchesList",
    ("CryRenderD3D10.dll", 0x380A4DD0): "GeneralPass_380A4DD0",
    ("CryRenderD3D10.dll", 0x380A4990): "GeneralGroup_380A4990",
    ("CryRenderD3D10.dll", 0x380268D0): "BatchStaticLoop",
    ("CryRenderD3D10.dll", 0x38025690): "InstancedPath",
    ("CryRenderD3D10.dll", 0x380A4080): "FX_ObjectChange",
    ("CryRenderD3D10.dll", 0x3803E670): "ParamSetter",
    ("CryRenderD3D10.dll", 0x3801BA60): "PassSetup",
    ("CryRenderD3D10.dll", 0x3805B870): "Shader_SetShaders",
    ("CryRenderD3D10.dll", 0x380A5470): "ZPrepass",
    ("CryRenderD3D10.dll", 0x380A6D20): "FlushPreprocess",
    ("CryRenderD3D10.dll", 0x380BEE30): "FlushShadowPrep",
    ("CryRenderD3D10.dll", 0x380ADC40): "EF_EndEf3D",
    ("CryRenderD3D10.dll", 0x38104840): "EF_AddParticlesToScene",
    ("CryRenderD3D10.dll", 0x38103600): "MergeParticleObject",
    ("CryRenderD3D10.dll", 0x38128430): "CREParticle_Create",
    ("CryRenderD3D10.dll", 0x380C40A0): "DrawFarSprites",
    ("CryRenderD3D10.dll", 0x380C0710): "FlushSprites",
}

def load_ghidra_names():
    names = {}
    for p in GHIDRA_NAMES:
        if not os.path.exists(p):
            continue
        for line in open(p, encoding="utf-8", errors="replace"):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split(None, 3)
            if len(parts) >= 4 and parts[0] in ("F", "V"):
                mod = parts[1]
                try:
                    va = int(parts[2], 16)
                except ValueError:
                    continue
                nm = parts[3].split()[0]
                names[(mod, va)] = nm
    for k, v in KNOWN_EXTRA.items():
        names[k] = v
    return names


class PePdata:
    def __init__(self, path):
        d = open(path, "rb").read()
        pe = struct.unpack_from("<I", d, 0x3C)[0]
        nsec = struct.unpack_from("<H", d, pe + 6)[0]
        optsz = struct.unpack_from("<H", d, pe + 20)[0]
        opt = pe + 24
        self.base = struct.unpack_from("<Q", d, opt + 24)[0]
        prva, psize = struct.unpack_from("<II", d, opt + 112 + 3 * 8)
        self.secs = [struct.unpack_from("<IIII", d, opt + optsz + 40 * i + 8) for i in range(nsec)]
        self.d = d
        self.entries = []
        self.unwind = {}
        off = self.rva_to_off(prva)
        if off is not None:
            for i in range(0, psize, 12):
                b, e, uw = struct.unpack_from("<III", d, off + i)
                self.entries.append((b, e, uw))
                self.unwind[b] = uw
        self.entries.sort()
        self.starts = [x[0] for x in self.entries]

    def rva_to_off(self, rva):
        for vs, va, rs, rp in self.secs:
            if va <= rva < va + max(vs, rs):
                if rva - va < rs:
                    return rva - va + rp
                return None
        return None

    def root_func_va(self, rva):
        i = bisect.bisect_right(self.starts, rva) - 1
        if i < 0:
            return self.base + rva
        b, e, uw = self.entries[i]
        if rva >= e:
            return self.base + rva
        # Follow UNW_FLAG_CHAININFO (0x4) to parent function start.
        for _ in range(16):
            uoff = self.rva_to_off(uw)
            if uoff is None or uoff + 4 > len(self.d):
                break
            ver_flags = self.d[uoff]
            flags = ver_flags >> 3
            if (flags & 0x4) == 0:
                break
            code_cnt = self.d[uoff + 2]
            aligned = (code_cnt + 1) & ~1
            coff = uoff + 4 + aligned * 2
            if coff + 12 > len(self.d):
                break
            pb, pe2, puw = struct.unpack_from("<III", self.d, coff)
            if pb == b:
                break
            b, e, uw = pb, pe2, puw
        return self.base + b


def load_crymt_syms():
    dll = CRYMT_REL_DLL if os.path.exists(CRYMT_REL_DLL) else CRYMT_SYM_DLL
    if not os.path.exists(dll) or not os.path.exists(LLVM_NM):
        return [], []
    out = subprocess.run([LLVM_NM, "--demangle", "--defined-only", dll], capture_output=True, text=True).stdout
    syms = []
    for line in out.splitlines():
        p = line.split(" ", 2)
        if len(p) == 3 and p[1] in "tT":
            syms.append((int(p[0], 16) - 0x180000000, p[2]))
    syms.sort()
    return [a for a, _ in syms], syms


def load_clean_metrics(clean_dir):
    out = {}
    fp = os.path.join(clean_dir, "crymt_frames.txt")
    dp = os.path.join(clean_dir, "crymt_detail.txt")
    cp = os.path.join(clean_dir, "d3d10_census.txt")
    sp = os.path.join(clean_dir, "crymt_stats.txt")
    if os.path.exists(fp):
        toks = open(fp).read().split()
        freq = int(toks[1])
        st = [int(x) for x in toks[2:]]
        dur = [(st[i + 1] - st[i]) * 1000.0 / freq for i in range(len(st) - 1)]
        start = max((i for i in range(min(len(dur), 80)) if dur[i] > 100.0), default=-1) + 1
        n = len(dur) - start
        mid = range(start + int(n * 0.35), start + int(n * 0.65))
        cut = max(mid, key=lambda i: dur[i])
        a, b = cut + 30, len(dur) - 5
        sel_idx = [i for i in range(a, b) if 0.5 < dur[i] < 100.0]
        sel = [dur[i] for i in sel_idx]
        mean_ms = sum(sel) / len(sel)
        s_sorted = sorted(sel)
        k1 = max(1, int(round(len(sel) * 0.01)))
        out.update(frame_ms=mean_ms, avg_fps=1000.0 / mean_ms, low1_fps=1000.0 / (sum(s_sorted[-k1:]) / k1), n=len(sel))
        if os.path.exists(dp):
            det = {}
            lines = open(dp).read().splitlines()
            hdr = lines[0].split() if lines else []
            for ln in lines[1:]:
                p = ln.split()
                if len(p) >= len(hdr):
                    det[int(p[0])] = [float(x) for x in p[1:]]
            dsel = [i for i in sel_idx if i in det]
            if dsel:
                col = {nm: idx - 1 for idx, nm in enumerate(hdr)}
                def avg_c(nm):
                    return sum(det[i][col[nm]] for i in dsel) / len(dsel) if nm in col else 0.0
                fr = sum(dur[i] for i in dsel) / len(dsel)
                we, wb, wo = avg_c("waitEnd"), avg_c("waitBarrier"), avg_c("waitOther")
                out.update(
                    main_work=fr - we - wb - wo,
                    wait_end=we, wait_barrier=wb, wait_other=wo,
                    rt_pre=avg_c("rtPre"), rt_flush=avg_c("rtFlush"), rt_shadow=avg_c("rtShadow"),
                    detail_frame=fr,
                )
    if os.path.exists(cp):
        ct = open(cp, errors="replace").read()
        m = re.search(r"GPU busy ([\d.]+) ms/frame", ct)
        if m:
            out["gpu_busy"] = float(m.group(1))
        m = re.search(r"stream thread busy ([\d.]+) ms/frame", ct)
        if m:
            out["stream_busy"] = float(m.group(1))
    if os.path.exists(sp):
        stxt = open(sp, errors="replace").read()
        m = re.search(r"particleMerge:\s*(.+)", stxt)
        if m:
            out["particle_merge"] = m.group(1).strip()
        m = re.search(r"corePin:\s*(.+)", stxt)
        if m:
            out["core_pin"] = m.group(1).strip()
    return out


def main():
    if len(sys.argv) < 5:
        print("usage: phase2_report.py <clean_dir> <sample_prefix> <main_idx> <rt_idx> [top=25] [stream_idx=-1]")
        sys.exit(1)
    clean_dir, prefix, main_idx, rt_idx = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
    top = int(sys.argv[5]) if len(sys.argv) > 5 else 25
    stream_idx = int(sys.argv[6]) if len(sys.argv) > 6 else -1

    gh = load_ghidra_names()
    crymt_addrs, crymt_syms = load_crymt_syms()
    pdatas = {}

    def resolve(frame):
        if not frame or frame == "?" or "!+0x" not in frame:
            return frame or "?"
        mod, rva_s = frame.split("!+0x", 1)
        rva = int(rva_s, 16)
        if mod.lower() == "crymt.dll" and crymt_addrs:
            i = bisect.bisect_right(crymt_addrs, rva) - 1
            if i >= 0:
                nm = crymt_syms[i][1]
                return "CryMT!" + (nm if len(nm) <= 68 else nm[:65] + "...")
        if mod not in pdatas:
            p = os.path.join(BIN_DIR, mod)
            pdatas[mod] = PePdata(p) if os.path.exists(p) else None
        pd = pdatas[mod]
        if pd:
            va = pd.root_func_va(rva)
            nm = gh.get((mod, va))
            if nm:
                return f"{mod[:-4]}!{nm}"
            return f"{mod[:-4]}!0x{va:X}"
        return f"{mod}!+0x{rva:X}"

    cm = load_clean_metrics(clean_dir)
    frame_ms = cm.get("frame_ms", 10.0)
    print(f"=== CLEAN TIMINGS ({clean_dir}) ===")
    print(
        f"  frame={cm.get('frame_ms',0):.2f} ms ({cm.get('avg_fps',0):.2f} avg FPS, 1%low {cm.get('low1_fps',0):.2f}, n={cm.get('n',0)})"
    )
    print(
        f"  mainWork={cm.get('main_work',0):.2f}  waitBarrier={cm.get('wait_barrier',0):.2f}  "
        f"waitEnd={cm.get('wait_end',0):.2f}  waitOther={cm.get('wait_other',0):.2f}  "
        f"(sum={cm.get('main_work',0)+cm.get('wait_barrier',0)+cm.get('wait_end',0)+cm.get('wait_other',0):.2f}, detail_frame={cm.get('detail_frame',0):.2f})"
    )
    print(
        f"  rtPre={cm.get('rt_pre',0):.2f}  rtFlush={cm.get('rt_flush',0):.2f}  rtShadow={cm.get('rt_shadow',0):.2f}  "
        f"streamBusy={cm.get('stream_busy',0):.2f}  gpuBusy={cm.get('gpu_busy',0):.2f}"
    )
    if "core_pin" in cm:
        print(f"  corePin: {cm['core_pin']}")
    if "particle_merge" in cm:
        print(f"  particleMerge: {cm['particle_merge']}")

    threads_path = prefix + ".threads.txt"
    if os.path.exists(threads_path):
        print("\n=== THREADS SUMMARY ===")
        for line in open(threads_path, encoding="utf-8", errors="replace"):
            p = line.rstrip("\n").split("\t")
            if len(p) >= 4:
                print(f"  idx={p[0]}  tid={p[1]:>6s}  {p[3]:16s}  start={resolve(p[2])} ({p[2]})")

    samples_path = prefix + ".samples.txt"
    by_t = defaultdict(list)
    for line in open(samples_path, encoding="utf-8", errors="replace"):
        p = line.rstrip("\n").split("\t")
        if len(p) >= 3:
            by_t[int(p[0])].append(p[2])

    for label, tidx in (("MAIN THREAD", main_idx), ("RENDER THREAD", rt_idx)):
        stacks = by_t.get(tidx, [])
        if not stacks:
            print(f"\n=== {label} (idx={tidx}): NO SAMPLES ===")
            continue
        n = len(stacks)
        incl, excl = Counter(), Counter()
        mod_excl = Counter()
        watch = Counter()
        watch_keys = [
            "CPartManager::Update",
            "COctreeNode::Render",
            "CObjManager::RenderObject",
            "CObjManager::IsBoxOccluded",
            "CCoverageBuffer::IsObjectVisible",
            "RenderPotentialOccludersIntoCoverageBuffer",
            "PrepareLightSourcesForRendering",
            "InitShadowFrustums",
            "CShadowCache::GatherCasters",
            "CShadowCache::PrepareFrustum",
            "CShadowCache::CollectCasterNodes",
            "CObjManager::RenderShadowCaster",
            "PerTriLightTest_300E6B10",
            "CTerrain::Render",
            "CTerrainNode::Render",
            "CVegetation::Render",
            "EF_AddParticlesToScene",
            "MergeParticleObject",
            "CREParticle_Create",
            "CParticleContainer::Render",
            "FlushPreprocess",
            "FlushShadowPrep",
            "ZPrepass",
            "DrawFarSprites",
            "FlushSprites",
        ]
        for raw_st in stacks:
            fs = [resolve(x) for x in raw_st.split(";") if x and x != "?"]
            if not fs:
                excl["(unknown)"] += 1
                continue
            leaf = fs[-1]
            excl[leaf] += 1
            mod_excl[leaf.split("!")[0]] += 1
            uniq = set(fs)
            for f in uniq:
                incl[f] += 1
                for wk in watch_keys:
                    if wk in f:
                        watch[wk] += 1
        print(f"\n=== {label} (idx={tidx}, {n} samples, normalized to {frame_ms:.2f} ms/frame) ===")
        print("  By module (exclusive):", ", ".join(f"{m}={c*frame_ms/n:.2f}ms" for m, c in mod_excl.most_common(10)))
        print("  --- Exclusive top ---")
        for f, c in excl.most_common(top):
            print(f"    {c*frame_ms/n:6.2f} ms ({100.0*c/n:5.1f}%)  {f}")
        print("  --- Inclusive top ---")
        for f, c in incl.most_common(top):
            print(f"    {c*frame_ms/n:6.2f} ms ({100.0*c/n:5.1f}%)  {f}")
        if watch:
            print("  --- Key engine functions (inclusive) ---")
            for wk in watch_keys:
                if watch[wk]:
                    print(f"    {watch[wk]*frame_ms/n:6.2f} ms ({100.0*watch[wk]/n:5.1f}%)  {wk}")

    if stream_idx >= 0:
        stacks = by_t.get(stream_idx, [])
        if stacks:
            n = len(stacks)
            excl = Counter()
            mod_excl = Counter()
            for raw_st in stacks:
                fs = [resolve(x) for x in raw_st.split(";") if x and x != "?"]
                leaf = fs[-1] if fs else "(unknown)"
                excl[leaf] += 1
                mod_excl[leaf.split("!")[0]] += 1
            print(f"\n=== D3D12 STREAM THREAD (idx={stream_idx}, {n} samples, normalized to {frame_ms:.2f} ms/frame) ===")
            print("  By module (exclusive):", ", ".join(f"{m}={c*frame_ms/n:.2f}ms" for m, c in mod_excl.most_common(10)))
            print("  --- Exclusive top 10 ---")
            for f, c in excl.most_common(10):
                print(f"    {c*frame_ms/n:6.2f} ms ({100.0*c/n:5.1f}%)  {f}")


if __name__ == "__main__":
    main()
