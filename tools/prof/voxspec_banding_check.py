"""Multi-scale mirror banding & voxel-halo checker for CryMT Voxel Specular Cone.

Modes:
  python tools/prof/voxspec_banding_check.py --selftest
      Compares the old (a4e256d: 2-layer terrain zebra + step=0.55 + full voxRadG on mirrors)
      vs new (uniform terrain shell + Beer-Lambert step=0.36 + wVoxCol/skyHemi/skyClear)
      algorithms along a vertical reflection profile of Chrome (r=0.05) and GlossPlastic (r=0.15)
      0.5 m above flat terrain. Prints multi-scale second difference D2_k for k=6,12,20 px
      and derivative sign-flip (ring) counts.

  python tools/prof/voxspec_banding_check.py <capture_dir>
      Reads real 12345 PPM pairs from voxspec_step2_repro_12345.ps1:
      - Close-up Chrome (03_chrome_close_vox1/0.ppm) and GlossPlastic (12_gloss_close_vox1/0.ppm):
        D2_{6,12,20} p95/mean and vertical oscillation count inside the lower hemisphere,
        plus left-edge BlackCloth halo delta.
      - DarkBox spheres (05_darkbox_vox1/0.ppm) and 1P weapon (07_wpn_darkbox_vox1/0.ppm):
        sky/roof darkening and doorway bounce sanity metrics.
"""
import math
import os
import sys
import numpy as np


def smooth1d(arr, win=3):
    if win <= 1:
        return arr
    k = np.ones(win, dtype=np.float64) / float(win)
    return np.convolve(np.pad(arr, win // 2, mode="edge"), k, mode="valid")


def d2_metrics(prof, ks=(6, 12, 20)):
    out = {}
    for k in ks:
        if len(prof) <= 2 * k:
            out[k] = (0.0, 0.0)
            continue
        d2 = np.abs(prof[2 * k:] + prof[:-2 * k] - 2.0 * prof[k:-k])
        out[k] = (float(np.mean(d2)), float(np.percentile(d2, 95)))
    return out


def sign_flips(prof, eps=0.002):
    sm = smooth1d(prof, 3)
    d = np.diff(sm)
    s = np.where(np.abs(d) > eps, np.sign(d), 0.0)
    nz = s[s != 0.0]
    if len(nz) < 2:
        return 0
    return int(np.sum(nz[1:] != nz[:-1]))


def smoothstep(edge0, edge1, x):
    t = max(0.0, min(1.0, (x - edge0) / max(edge1 - edge0, 1e-6)))
    return t * t * (3.0 - 2.0 * t)


def sat(x):
    return max(0.0, min(1.0, x))


def sample_terrain_3d(z, vs, mip, old_zebra):
    """Exact 1D trilinear MIP approximation of the 2-voxel terrain shell centered at z_terr = 0.0.
    Cell centres in level 0 sit at (k + 0.5) * vs.
    inShell: centre.z <= 0.10*vs and centre.z >= -2.0*vs  -> cells k = -2 (centre -1.5*vs) and k = -1 (centre -0.5*vs).
    """
    n_lo, n_hi = -16, 16
    span = n_hi - n_lo
    alpha0 = np.zeros(span, dtype=np.float64)
    col0 = np.zeros(span, dtype=np.float64)
    for idx, k in enumerate(range(n_lo, n_hi)):
        cz = (k + 0.5) * vs
        in_shell = (cz <= 0.10 * vs) and (cz >= -2.0 * vs)
        if in_shell:
            alpha0[idx] = 1.0
            if old_zebra:
                surface_cell = cz >= -0.85 * vs
                # Upper surface cell: sun+sky ~ 0.90; lower shell cell: skyVis 0.15, sun 0 -> ~ 0.1125
                col0[idx] = 0.90 if surface_cell else 0.1125
            else:
                col0[idx] = 0.90
    # Build mip pyramid by 2x box averaging (premultiplied rgb & a)
    levels_a = [alpha0]
    levels_c = [col0 * alpha0]
    for _ in range(4):
        pa, pc = levels_a[-1], levels_c[-1]
        m = len(pa) // 2
        levels_a.append(0.5 * (pa[0:2 * m:2] + pa[1:2 * m:2]))
        levels_c.append(0.5 * (pc[0:2 * m:2] + pc[1:2 * m:2]))

    def sample_level(lvl, z_w):
        cell_w = vs * (2.0 ** lvl)
        coord = (z_w - n_lo * vs) / cell_w - 0.5
        i0 = int(math.floor(coord))
        f = coord - i0
        arr_a, arr_c = levels_a[lvl], levels_c[lvl]
        n = len(arr_a)
        a0 = arr_a[max(0, min(n - 1, i0))]
        a1 = arr_a[max(0, min(n - 1, i0 + 1))]
        c0 = arr_c[max(0, min(n - 1, i0))]
        c1 = arr_c[max(0, min(n - 1, i0 + 1))]
        return (c0 * (1.0 - f) + c1 * f), (a0 * (1.0 - f) + a1 * f)

    l0 = max(0, min(3, int(math.floor(mip))))
    l1 = min(4, l0 + 1)
    lf = max(0.0, min(1.0, mip - l0))
    c0, a0 = sample_level(l0, z)
    c1, a1 = sample_level(l1, z)
    return c0 * (1.0 - lf) + c1 * lf, a0 * (1.0 - lf) + a1 * lf


def trace_profile(rough, old_algo, n_px=240):
    """Simulate a vertical slice across the lower-mid hemisphere of a mirror sphere
    sitting 0.5 m above flat terrain (reflection angle R.z in [-0.45, 0.12]).
    """
    vs = 0.25
    oz = 0.50
    cube_gnd = 0.35
    cube_sky = 0.90
    rz_vals = np.linspace(-0.45, 0.12, n_px)
    out = np.zeros(n_px, dtype=np.float64)
    for idx, rz in enumerate(rz_vals):
        # Smooth hdrCube horizon transition
        sky_w = smoothstep(-0.02, 0.04, rz)
        hdr_cube = cube_gnd * (1.0 - sky_w) + cube_sky * sky_w
        if old_algo:
            mirror_f = 1.0 - smoothstep(0.04, 0.22, rough)
            half_tan_occ = max(rough * 0.65, 0.11)
            half_tan_col = max(rough * 0.78, 0.15)
            min_mip_occ = 1.15
            min_mip_col = 1.25 * (1.0 - mirror_f) + 1.65 * mirror_f
            d = 1.45 * vs
            light, blocked = 0.0, 0.0
            for _ in range(24):
                if blocked >= 0.96 or d >= 24.0:
                    break
                diam_occ = max(2.0 * d * half_tan_occ, 2.0 * vs)
                diam_col = max(2.0 * d * half_tan_col, 2.2 * vs)
                z = oz + rz * d
                mip_occ = max(min_mip_occ, min(4.0, math.log2(diam_occ / vs)))
                mip_col = max(min_mip_col, min(4.0, math.log2(diam_col / vs)))
                cell_occ = vs * (2.0 ** mip_occ)
                c_rad, mean_a = sample_terrain_3d(z, vs, mip_col, old_zebra=True)
                _, va = sample_terrain_3d(z, vs, mip_occ, old_zebra=True)
                base_step = diam_occ * 0.55
                step = max(diam_occ, cell_occ) * 0.55
                if step > base_step * 1.01 and va > 1e-4:
                    ratio = min(step / max(base_step, 1e-4), 4.0)
                    va = 1.0 - math.pow(max(1.0 - sat(va), 1e-4), ratio)
                alpha_step = sat(va)
                surf_rad = c_rad * (smoothstep(0.005, 0.04, mean_a) / max(mean_a, 0.04))
                light += (1.0 - blocked) * alpha_step * min(surf_rad, 16.0)
                blocked += (1.0 - blocked) * alpha_step
                d += step
            out[idx] = light + (1.0 - sat(blocked)) * hdr_cube
        else:
            half_tan = max(rough * 0.75, 0.13)
            min_mip = 1.25
            d = 1.45 * vs
            light, blocked = 0.0, 0.0
            for _ in range(32):
                if blocked >= 0.97 or d >= 24.0:
                    break
                diam = max(2.0 * d * half_tan, 2.2 * vs)
                z = oz + rz * d
                mip = max(min_mip, min(4.0, math.log2(diam / vs)))
                cell = vs * (2.0 ** mip)
                c_rad, mean_a = sample_terrain_3d(z, vs, mip, old_zebra=False)
                va = mean_a
                base_step = diam * 0.50
                step = max(diam, cell) * 0.36
                alpha_raw = sat(va)
                if alpha_raw > 1e-4:
                    ext = -math.log(max(1.0 - min(alpha_raw, 0.995), 1e-3)) / max(base_step, 1e-4)
                    alpha_raw = 1.0 - math.exp(-ext * step)
                edge_fade = smoothstep(0.005, 0.05, mean_a)
                alpha_step = sat(alpha_raw * edge_fade)
                surf_rad = c_rad * (edge_fade / max(mean_a, 0.05))
                light += (1.0 - blocked) * alpha_step * min(surf_rad, 16.0)
                blocked += (1.0 - blocked) * alpha_step
                d += step
            w_vox_col = smoothstep(0.14, 0.34, rough)
            sky_hemi = smoothstep(0.0, 0.10, rz)
            eff_occ = (smoothstep(0.08, 0.78, sat(blocked)) * (1.0 - w_vox_col) + sat(blocked) * w_vox_col)
            t_vox = 1.0 - eff_occ
            full_vox = light + t_vox * hdr_cube
            mirror_sky = t_vox * hdr_cube + eff_occ * 0.25
            mirror_gnd = hdr_cube
            mirror = mirror_gnd * (1.0 - sky_hemi) + mirror_sky * sky_hemi
            out[idx] = mirror * (1.0 - w_vox_col) + full_vox * w_vox_col
    return out


def selftest():
    print("=== Self-test: old (a4e256d) vs new (uniform terr + Beer-Lambert + mirror split) ===")
    ok = True
    # Ground only: R.z in [-0.45, -0.05] -> first 168 of 240 samples (excludes horizon step cube_gnd -> cube_sky)
    gnd_n = 168
    for name, rough in [("Chrome", 0.05), ("GlossPlastic", 0.15), ("Anodized", 0.30)]:
        old_p = trace_profile(rough, old_algo=True)[:gnd_n]
        new_p = trace_profile(rough, old_algo=False)[:gnd_n]
        old_d2 = d2_metrics(old_p)
        new_d2 = d2_metrics(new_p)
        old_fl = sign_flips(old_p, eps=0.001)
        new_fl = sign_flips(new_p, eps=0.001)
        print(f"  {name} (r={rough:.2f}, ground rz<-0.05):")
        print(f"    OLD: min={old_p.min():.4f} max={old_p.max():.4f} flips={old_fl:2d}  D2_6={old_d2[6][1]:.4f}  D2_12={old_d2[12][1]:.4f}  D2_20={old_d2[20][1]:.4f}")
        print(f"    NEW: min={new_p.min():.4f} max={new_p.max():.4f} flips={new_fl:2d}  D2_6={new_d2[6][1]:.4f}  D2_12={new_d2[12][1]:.4f}  D2_20={new_d2[20][1]:.4f}")
        if rough <= 0.16 and (new_fl > 0 or new_d2[12][1] >= 0.003):
            ok = False
        if rough >= 0.28 and (new_p.min() < 0.55 or new_fl > 1):
            ok = False
    print("SELFTEST:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def read_ppm(path):
    with open(path, "rb") as f:
        magic = f.readline().strip()
        if magic != b"P6":
            raise ValueError(f"Unsupported PPM format in {path}: {magic}")
        tokens = []
        while len(tokens) < 3:
            line = f.readline()
            if not line:
                break
            line = line.split(b"#", 1)[0].strip()
            if line:
                tokens.extend(line.split())
        w, h, maxv = int(tokens[0]), int(tokens[1]), int(tokens[2])
        data = np.frombuffer(f.read(w * h * 3), dtype=np.uint8).reshape((h, w, 3)).astype(np.float32)
        if maxv != 255:
            data *= 255.0 / float(maxv)
        return data


def luma(img):
    return img[..., 0] * 0.2126 + img[..., 1] * 0.7152 + img[..., 2] * 0.0722


def analyze_pair(label, p1, p0, roi, halo_roi=None):
    if not (os.path.exists(p1) and os.path.exists(p0)):
        print(f"  [{label}] missing pair: {p1} / {p0}")
        return True
    y1 = luma(read_ppm(p1)) / 255.0
    y0 = luma(read_ppm(p0)) / 255.0
    h, w = y1.shape
    x0, x1, r0, r1 = int(roi[0] * w), int(roi[1] * w), int(roi[2] * h), int(roi[3] * h)
    # Aggregate vertical profile per column, report median D2 across columns to avoid 1-px noise spikes
    d2_1 = {k: [] for k in (6, 12, 20)}
    d2_0 = {k: [] for k in (6, 12, 20)}
    fl1, fl0 = [], []
    for x in range(x0, x1, max(1, (x1 - x0) // 24)):
        c1 = y1[r0:r1, x]
        c0 = y0[r0:r1, x]
        m1 = d2_metrics(c1)
        m0 = d2_metrics(c0)
        for k in (6, 12, 20):
            d2_1[k].append(m1[k][1])
            d2_0[k].append(m0[k][1])
        fl1.append(sign_flips(c1, eps=0.004))
        fl0.append(sign_flips(c0, eps=0.004))
    diff = np.abs(y1[r0:r1, x0:x1] - y0[r0:r1, x0:x1])
    print(f"  [{label}] lower-hemi mean|d|={diff.mean()*255:.2f}  p95|d|={np.percentile(diff,95)*255:.2f}  flips med={np.median(fl1):.1f} vs {np.median(fl0):.1f}")
    ratios = {}
    for k in (6, 12, 20):
        v1 = float(np.median(d2_1[k]))
        v0 = float(np.median(d2_0[k]))
        ratio = v1 / max(v0, 1e-4)
        ratios[k] = ratio
        print(f"    D2_{k:2d} p95(med col): vox1={v1*255:.2f} vs vox0={v0*255:.2f}  ratio={ratio:.3f}")
    if halo_roi:
        hx0, hx1, hr0, hr1 = int(halo_roi[0] * w), int(halo_roi[1] * w), int(halo_roi[2] * h), int(halo_roi[3] * h)
        hd = y1[hr0:hr1, hx0:hx1] - y0[hr0:hr1, hx0:hx1]
        print(f"    left-edge halo: mean d={hd.mean()*255:+.2f}  p05={np.percentile(hd,5)*255:+.2f}  p95={np.percentile(hd,95)*255:+.2f}")
    return max(ratios[12], ratios[20]) <= 1.05


def analyze_dir(d):
    print(f"=== Analyzing real captures in {d} ===")
    ok = True
    # Close-up sphere centered in 2560x1440 frame; lower hemisphere lies roughly x=0.40..0.60, y=0.52..0.78
    ok &= analyze_pair("Chrome close-up", os.path.join(d, "03_chrome_close_vox1.ppm"), os.path.join(d, "04_chrome_close_vox0.ppm"),
                       (0.42, 0.58, 0.52, 0.76), halo_roi=(0.33, 0.41, 0.35, 0.62))
    ok &= analyze_pair("GlossPlastic close-up", os.path.join(d, "12_gloss_close_vox1.ppm"), os.path.join(d, "13_gloss_close_vox0.ppm"),
                       (0.42, 0.58, 0.52, 0.76))
    # DarkBox sanity checks
    for label, f1, f0, roi in [
        ("DarkBox spheres", "05_darkbox_vox1.ppm", "06_darkbox_vox0.ppm", (0.20, 0.80, 0.35, 0.75)),
        ("1P weapon DarkBox", "07_wpn_darkbox_vox1.ppm", "08_wpn_darkbox_vox0.ppm", (0.35, 0.90, 0.45, 0.98)),
        ("1P weapon Sun", "09_wpn_sun_vox1.ppm", "10_wpn_sun_vox0.ppm", (0.35, 0.90, 0.45, 0.98)),
    ]:
        p1, p0 = os.path.join(d, f1), os.path.join(d, f0)
        if os.path.exists(p1) and os.path.exists(p0):
            y1, y0 = luma(read_ppm(p1)), luma(read_ppm(p0))
            h, w = y1.shape
            r1 = y1[int(roi[2]*h):int(roi[3]*h), int(roi[0]*w):int(roi[1]*w)]
            r0 = y0[int(roi[2]*h):int(roi[3]*h), int(roi[0]*w):int(roi[1]*w)]
            print(f"  [{label}] mean: vox1={r1.mean():.2f} vs vox0={r0.mean():.2f} (ratio={r1.mean()/max(r0.mean(),1e-3):.3f})  p95: {np.percentile(r1,95):.1f} vs {np.percentile(r0,95):.1f}")
    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    if len(sys.argv) >= 2 and sys.argv[1] == "--selftest":
        sys.exit(selftest())
    if len(sys.argv) >= 2:
        sys.exit(analyze_dir(sys.argv[1]))
    print(__doc__)
    sys.exit(2)
