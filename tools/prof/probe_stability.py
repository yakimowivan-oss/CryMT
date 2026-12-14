"""GI probe stability and QHD A/B artifact checker.

Usage:
  python tools/prof/probe_stability.py gistream <gistream.raw> [names=1250,1240,1119]
  python tools/prof/probe_stability.py probes <shot_probes.raw>
  python tools/prof/probe_stability.py dir <verify_dir> [--names ...]
"""
import os
import sys
import numpy as np
from PIL import Image

LUM = np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)


def analyze_gistream(path, names=None):
    raw = np.fromfile(path, dtype=np.uint8)
    w, h = (int(v) for v in raw[:8].view(np.uint32))
    rec_size = 12 + w * h * 20
    n = (len(raw) - 8) // rec_size
    if n <= 0:
        print(f"gistream {path}: empty ({len(raw)} bytes)")
        return []
    rec = raw[8:8 + n * rec_size].reshape(n, rec_size)
    times = rec[:, 4:12].copy().view(np.float64).ravel()
    data = rec[:, 12:]
    cuts = [0] + [i for i in range(1, n) if times[i] - times[i - 1] > 0.7] + [n]
    segments = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 20]
    print(f"gistream {path}: {n} frames, {w}x{h} blocks, segments={len(segments)}")
    out = []
    for idx, (a, b) in enumerate(segments):
        start = a + min(5, max(0, (b - a) - 16))
        end = min(b, start + 96)
        x = data[start:end].copy().view(np.float32).reshape(end - start, h, w, 5)
        fps = (end - start - 1) / max(times[end - 1] - times[start], 1e-4)
        luma = x[..., :3] @ LUM
        dist = np.median(x[..., 4], axis=0)
        dstd = x[..., 4].std(axis=0)
        mask = (dist > 1.2) & (dist < 30.0)
        if mask.sum() < 20:
            mask = (dist > 0.5) & (dist < 60.0)
        smask = mask & (dstd < 0.01)
        t_std = luma.std(axis=0)[mask]
        mean_seq = luma[:, mask].mean(axis=1)
        m_start = float(mean_seq[:min(8, len(mean_seq))].mean())
        m_end = float(mean_seq[-min(8, len(mean_seq)):].mean())
        cs = np.cumsum(np.concatenate([np.zeros((1, h, w), np.float32), luma], 0), 0)
        ti = np.arange(len(luma))
        lo = np.maximum(ti - 4, 0)
        hi = np.minimum(ti + 5, len(luma))
        hp = luma - (cs[hi] - cs[lo]) / (hi - lo)[:, None, None]
        hp_std = hp.std(axis=0)[mask]
        if end - start > 4:
            d4 = np.abs(luma[4:] - luma[:-4])[:, mask]
            d4_p99 = float(np.percentile(d4, 99))
            d4_max = float(d4.max())
        else:
            d4_p99 = d4_max = 0.0
        if smask.sum() >= 10:
            s_hp_p99 = float(np.percentile(hp.std(axis=0)[smask], 99))
            s_hp_max = float(hp.std(axis=0)[smask].max())
            if end - start > 4:
                sd4 = np.abs(luma[4:] - luma[:-4])[:, smask]
                s_d4_p99 = float(np.percentile(sd4, 99))
                s_d4_max = float(sd4.max())
            else:
                s_d4_p99 = s_d4_max = 0.0
        else:
            s_hp_p99 = s_hp_max = s_d4_p99 = s_d4_max = 0.0
        nm = names[idx] if names and idx < len(names) else f"seg{idx}"
        res = {
            "name": nm,
            "frames": end - start,
            "fps": float(fps),
            "blocks": int(mask.sum()),
            "static_blocks": int(smask.sum()),
            "std_med": float(np.median(t_std)),
            "std_p99": float(np.percentile(t_std, 99)),
            "std_max": float(t_std.max()),
            "hp_med": float(np.median(hp_std)),
            "hp_p99": float(np.percentile(hp_std, 99)),
            "hp_max": float(hp_std.max()),
            "s_hp_p99": s_hp_p99,
            "s_hp_max": s_hp_max,
            "m_start": m_start,
            "m_end": m_end,
            "d4_p99": d4_p99,
            "d4_max": d4_max,
            "s_d4_p99": s_d4_p99,
            "s_d4_max": s_d4_max,
        }
        out.append(res)
        print(
            f"  [{nm}] N={res['frames']} fps={res['fps']:.1f} mean={res['m_start']:.4f}->{res['m_end']:.4f} | "
            f"hp_std med={res['hp_med']:.5f} p99={res['hp_p99']:.5f} max={res['hp_max']:.5f} | "
            f"raw_std p99={res['std_p99']:.5f} | |L(t)-L(t-4)| p99={res['d4_p99']:.5f} max={res['d4_max']:.5f}\n"
            f"    static(dstd<0.01, n={res['static_blocks']}/{res['blocks']}): "
            f"hp_p99={res['s_hp_p99']:.5f} hp_max={res['s_hp_max']:.5f} "
            f"d4_p99={res['s_d4_p99']:.5f} d4_max={res['s_d4_max']:.5f}"
        )
    return out


def analyze_probes(path, label=None):
    with open(path, "rb") as f:
        w, h, bpp = np.fromfile(f, dtype=np.uint32, count=3)
        arr = np.fromfile(f, dtype=np.float16).astype(np.float32).reshape(int(h), int(w), 4)
    nm = label or os.path.basename(path)
    tot_v = tot_d = tot_r = 0
    near_v = near_d = near_r = 0
    per_c = []
    for c in range(5):
        st = arr[1024:1152, c * 1024:c * 1024 + 128]
        off = arr[1024:1152, c * 1024 + 128:c * 1024 + 256]
        valid = st[..., 3] >= 1.0
        hw = off[..., 3]
        drift = valid & (hw > 0.5) & (hw < 99.5)
        reloc = valid & (hw >= 99.5)
        nv, nd, nr = int(valid.sum()), int(drift.sum()), int(reloc.sum())
        tot_v += nv
        tot_d += nd
        tot_r += nr
        if c <= 2:
            near_v += nv
            near_d += nd
            near_r += nr
        per_c.append((c, nv, nd, nr))
    near_dp = 100.0 * near_d / max(near_v, 1)
    near_rp = 100.0 * near_r / max(near_v, 1)
    all_dp = 100.0 * tot_d / max(tot_v, 1)
    all_rp = 100.0 * tot_r / max(tot_v, 1)
    c_str = " ".join(f"C{c}:{nd}/{nr}/{nv}" for c, nv, nd, nr in per_c)
    print(
        f"  [{nm}] C0..2 valid={near_v} drift={near_d} ({near_dp:.2f}%) reloc={near_r} ({near_rp:.2f}%) | "
        f"All valid={tot_v} drift={tot_d} ({all_dp:.2f}%) reloc={tot_r} ({all_rp:.2f}%) [{c_str}]"
    )


def load_f16(path):
    with open(path, "rb") as f:
        w, h = np.fromfile(f, dtype=np.uint32, count=2)
        g = np.fromfile(f, dtype=np.float16).astype(np.float32).reshape(int(h), int(w), 4)
    flags = np.floor(g[..., 3] * 0.5)
    sh = g[..., 3] - 2.0 * flags
    return g[..., :3], sh


def load_r32(path):
    with open(path, "rb") as f:
        w, h = np.fromfile(f, dtype=np.uint32, count=2)
        d = np.fromfile(f, dtype=np.float32).reshape(int(h), int(w))
    return d


def analyze_shot(shots_dir, tag):
    gi_path = os.path.join(shots_dir, f"{tag}_gi.f16")
    ppm_path = os.path.join(shots_dir, f"{tag}_frame.ppm")
    dist_path = os.path.join(shots_dir, f"{tag}_dist.r32")
    probes_path = os.path.join(shots_dir, f"{tag}_probes.raw")
    line = f"  {tag}:"
    if os.path.exists(gi_path):
        rgb, sh = load_f16(gi_path)
        luma = rgb @ LUM
        green_excess = np.maximum(rgb[..., 1] - 0.5 * (rgb[..., 0] + rgb[..., 2]), 0.0)
        mrgb = rgb.mean(axis=(0, 1))
        line += (
            f" gi_luma={luma.mean():.4f} gi_occ(sh)={sh.mean():.4f}"
            f" rgb=({mrgb[0]:.4f},{mrgb[1]:.4f},{mrgb[2]:.4f}) green_ex={float(green_excess.mean()):.4f}"
        )
        if "z260" in tag and os.path.exists(dist_path):
            dist = load_r32(dist_path)
            h, w = dist.shape
            road = sh[int(h * 0.55):int(h * 0.85), int(w * 0.35):int(w * 0.65)]
            r_gt80 = 100.0 * float((road > 0.80).mean())
            line += f" road_occ={road.mean():.4f} road>0.80={r_gt80:.2f}%"
    if os.path.exists(ppm_path):
        im = Image.open(ppm_path)
        arr = np.asarray(im, dtype=np.float32) / 255.0
        fl = float((arr @ LUM).mean())
        im.save(os.path.join(shots_dir, f"{tag}.png"))
        line += f" frame_luma={fl:.4f}"
    print(line)
    if os.path.exists(probes_path):
        analyze_probes(probes_path, label=f"{tag}_probes")


def analyze_dir(root, names=None):
    for sub in sorted(os.listdir(root)):
        d = os.path.join(root, sub)
        if not os.path.isdir(d):
            continue
        print(f"=== {sub} ===")
        dbg = os.path.join(d, "d3dlayer_new.txt")
        if os.path.exists(dbg):
            txt = open(dbg, encoding="utf-8", errors="replace").read()
            errs = [l for l in txt.splitlines() if "ERROR" in l]
            warns = [l for l in txt.splitlines() if "WARNING" in l]
            corrs = [l for l in txt.splitlines() if "CORRUPTION" in l]
            print(f"  D3D12Debug: errors={len(errs)}, warnings={len(warns)}, corruptions={len(corrs)}")
            for l in (errs + corrs + warns)[:5]:
                print("    !", l)
        census = os.path.join(d, "d3d10_census.txt")
        if os.path.exists(census):
            for l in open(census, encoding="utf-8", errors="replace"):
                if any(k in l for k in ["draws ", "GPU busy", "GI passes", "GI v2 probes", "CryMT GI", "CryMT GTAO"]):
                    print("  GPU:", l.strip())
        gs = os.path.join(d, "gistream.raw")
        if os.path.exists(gs):
            analyze_gistream(gs, names=names)
        shots = os.path.join(d, "shots")
        if os.path.isdir(shots):
            tags = sorted(set(
                fn.rsplit("_", 1)[0]
                for fn in os.listdir(shots)
                if fn.endswith(("_gi.f16", "_frame.ppm"))
            ))
            for tag in tags:
                analyze_shot(shots, tag)


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    cmd, target = sys.argv[1], sys.argv[2]
    names = None
    for a in sys.argv[3:]:
        if a.startswith("names="):
            names = a.split("=", 1)[1].split(",")
    if cmd == "gistream":
        analyze_gistream(target, names=names)
    elif cmd == "probes":
        analyze_probes(target)
    elif cmd == "dir":
        analyze_dir(target, names=names)
    else:
        print(f"Unknown cmd: {cmd}")
        sys.exit(1)
