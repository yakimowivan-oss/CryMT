"""Numerical temporal-stability detectors for CryMT (v60 -> v61):
  1. 1P arms & weapon MV accuracy (mv_scale_ratio, |dp_mv - dp_true| p50/p90, objmv coverage) + 1P skin HF_ratio.
  2. 3P character idle flicker (2A ca_NoAnim=1 temporal noise, 2B ca_NoAnim=0 HF jitter across DLAA/GTAO/NearCS/LocalGtao)
     + x20 PNG flicker heatmaps.
  3. GTAO trails on a static bright wall after a moving occluder passes (dAO at k = 1, 2, 4, 8, 16 frames after clear).

Usage:
  python tools/prof/temporal_polish_metrics.py mv   <dir> <tag> <label> [--out <out_dir>]
  python tools/prof/temporal_polish_metrics.py hf   <dir> <dlaa_tag> <off_tag> <label>
  python tools/prof/temporal_polish_metrics.py char <dir> <tag> <mode:still|idle> <label> [--ao <ao_raw>] [--out <out_dir>]
  python tools/prof/temporal_polish_metrics.py trail <dir> <hist_tag> <hist_ao_raw> <clean_ao_raw> <inst_ao_raw> <label> [--out <out_dir>]
"""
import argparse
import json
import os
import sys

import numpy as np
from PIL import Image


def read_f16(path, ch):
    with open(path, 'rb') as f:
        w, h = np.frombuffer(f.read(8), dtype=np.uint32)
        d = np.frombuffer(f.read(), dtype=np.float16)
    return d[: int(w) * int(h) * ch].reshape(int(h), int(w), ch).astype(np.float32)


def read_r32(path):
    with open(path, 'rb') as f:
        w, h = np.frombuffer(f.read(8), dtype=np.uint32)
        d = np.frombuffer(f.read(), dtype=np.float32)
    return d[: int(w) * int(h)].reshape(int(h), int(w))


def read_rgba8(path):
    with open(path, 'rb') as f:
        w, h = np.frombuffer(f.read(8), dtype=np.uint32)
        d = np.frombuffer(f.read(), dtype=np.uint8)
    return d[: int(w) * int(h) * 4].reshape(int(h), int(w), 4)


def read_pgm(path):
    with open(path, 'rb') as f:
        magic = f.readline().strip()
        assert magic == b'P5', f'Not P5 PGM: {path}'
        line = f.readline()
        while line.startswith(b'#'):
            line = f.readline()
        w, h = map(int, line.split())
        _ = f.readline()  # 255
        d = np.frombuffer(f.read(), dtype=np.uint8)
    return d[: w * h].reshape(h, w)


def read_aostream(path):
    data = np.fromfile(path, dtype=np.uint8)
    frames, fids = [], []
    pos = 0
    while pos + 12 <= len(data):
        fid, w, h = (int(v) for v in data[pos : pos + 12].view(np.uint32))
        n = w * h
        if pos + 12 + n > len(data):
            break
        frames.append(data[pos + 12 : pos + 12 + n].reshape(h, w).astype(np.float32))
        fids.append(fid)
        pos += 12 + n
    return fids, frames


def read_mvinfo(path):
    info = {}
    if not os.path.exists(path):
        return info
    for line in open(path, 'r', encoding='utf-8', errors='replace'):
        t = line.split()
        if len(t) < 3:
            continue
        idx = int(t[0])
        d = info.setdefault(idx, {})
        if t[1] == 'jitter' and len(t) >= 10:
            d['jx'] = float(t[2])
            d['jy'] = float(t[3])
            d['reset'] = int(t[5])
            d['time'] = float(t[-1])
        elif t[1] == 'proj' and len(t) >= 18:
            p = [float(x) for x in t[2:18]]
            d['proj'] = p
    return info


def tone(c):
    return 1.0 - np.exp(-np.maximum(c[..., :3], 0.0))


def lum(c):
    return tone(c) @ np.array([0.299, 0.587, 0.114], dtype=np.float32)


def linear_z(hw_depth, proj):
    p10, p14 = proj[10], proj[14]
    denom = hw_depth + p10
    # Right-handed CryEngine projection: p10 < 0 (~-1.0), p14 < 0 (~-near), denom < 0 -> z > 0.
    z = np.where(np.abs(denom) > 1e-6, p14 / np.where(np.abs(denom) > 1e-6, denom, -1e-6), 1e4)
    return np.clip(z, 0.0, 1e4)


def highpass_7x7(img, mask):
    """Masked 7x7 box high-pass so macro cylindrical shading does not bias skin pore optical flow."""
    m = mask.astype(np.float32)
    num = img * m
    # Separable 7-tap sum via edge-padded slicing (zero wrap-around)
    k = 3
    p_num = np.pad(num, k, mode='constant')
    p_den = np.pad(m, k, mode='constant')
    cs_n = np.cumsum(p_num, axis=0)
    cs_d = np.cumsum(p_den, axis=0)
    h_n = np.vstack([cs_n[2 * k], cs_n[2 * k + 1 :] - cs_n[: -(2 * k + 1)]])
    h_d = np.vstack([cs_d[2 * k], cs_d[2 * k + 1 :] - cs_d[: -(2 * k + 1)]])
    cs_n = np.cumsum(h_n, axis=1)
    cs_d = np.cumsum(h_d, axis=1)
    s_n = np.hstack([cs_n[:, 2 * k : 2 * k + 1], cs_n[:, 2 * k + 1 :] - cs_n[:, : -(2 * k + 1)]])
    s_d = np.hstack([cs_d[:, 2 * k : 2 * k + 1], cs_d[:, 2 * k + 1 :] - cs_d[:, : -(2 * k + 1)]])
    mean = s_n / np.maximum(s_d, 1e-6)
    return np.where(mask, img - mean, 0.0)


def exact_shift(a, b, mask=None):
    """Unbiased subpixel shift (dx, dy) such that b(x, y) approx a(x - dx, y - dy)."""
    h, w = a.shape
    win = np.outer(np.hanning(h), np.hanning(w)).astype(np.float32)
    a_mean = float(a[mask].mean()) if mask is not None else float(a.mean())
    b_mean = float(b[mask].mean()) if mask is not None else float(b.mean())
    a0 = a - a_mean
    b0 = b - b_mean
    if mask is not None:
        a0 = np.where(mask, a0, 0.0)
        b0 = np.where(mask, b0, 0.0)
    A = np.fft.fft2(a0 * win)
    B = np.fft.fft2(b0 * win)
    R = B * np.conj(A)
    R /= np.abs(R) + 1e-9
    r = np.real(np.fft.ifft2(R))
    iy, ix = np.unravel_index(np.argmax(r), r.shape)
    pk = float(r[iy, ix])
    if iy > h // 2:
        iy -= h
    if ix > w // 2:
        ix -= w
    dx, dy = float(ix), float(iy)
    fy = np.fft.fftfreq(h)[:, None]
    fx = np.fft.fftfreq(w)[None, :]
    FA = np.fft.fft2(a)
    inner = np.zeros((h, w), dtype=bool)
    inner[6 : h - 6, 6 : w - 6] = True
    if mask is not None:
        inner &= erode_mask(mask, r=2)
    if inner.sum() < 64:
        return dx, dy, 0.0
    for _ in range(5):
        aw = np.real(np.fft.ifft2(FA * np.exp(-2j * np.pi * (fx * dx + fy * dy))))
        gx = 0.5 * (np.roll(aw, -1, axis=1) - np.roll(aw, 1, axis=1))
        gy = 0.5 * (np.roll(aw, -1, axis=0) - np.roll(aw, 1, axis=0))
        dt = (aw - b)[inner]
        Jx, Jy = gx[inner], gy[inner]
        H00 = float(np.dot(Jx, Jx))
        H01 = float(np.dot(Jx, Jy))
        H11 = float(np.dot(Jy, Jy))
        det = H00 * H11 - H01 * H01
        if det < 1e-10:
            break
        rhs0 = float(np.dot(Jx, dt))
        rhs1 = float(np.dot(Jy, dt))
        ddx = (H11 * rhs0 - H01 * rhs1) / det
        ddy = (H00 * rhs1 - H01 * rhs0) / det
        dx += float(np.clip(ddx, -1.5, 1.5))
        dy += float(np.clip(ddy, -1.5, 1.5))
        if abs(ddx) < 1e-4 and abs(ddy) < 1e-4:
            break
    return dx, dy, pk


def erode_mask(mask, r=3):
    m = mask.astype(np.uint8)
    for _ in range(r):
        out = m.copy()
        out[1:, :] &= m[:-1, :]
        out[:-1, :] &= m[1:, :]
        out[:, 1:] &= m[:, :-1]
        out[:, :-1] &= m[:, 1:]
        m = out
    return m.astype(bool)


def list_frames(folder, tag, suffix='in.f16'):
    out = []
    for n in range(200):
        if os.path.exists(os.path.join(folder, f'{tag}_mv{n:02d}_{suffix}')):
            out.append(n)
        elif out:
            break
    return out


def save_heatmap(arr, out_path, gain=20.0):
    img = np.clip(arr * gain, 0.0, 255.0).astype(np.uint8)
    # Simple inferno-like ramp: black -> blue -> red -> yellow -> white
    v = img.astype(np.float32) / 255.0
    rgb = np.zeros((*v.shape, 3), dtype=np.uint8)
    rgb[..., 0] = np.clip(v * 2.5, 0.0, 1.0) * 255
    rgb[..., 1] = np.clip((v - 0.35) * 2.2, 0.0, 1.0) * 255
    rgb[..., 2] = np.clip(np.where(v < 0.35, v * 2.2, (1.0 - v) * 1.4), 0.0, 1.0) * 255
    Image.fromarray(rgb).save(out_path)


def cmd_mv(args):
    folder, tag, label = args.dir, args.tag, args.label
    frames = list_frames(folder, tag, 'in.f16')
    if len(frames) < 2:
        sys.exit(f'Not enough frames for {tag} in {folder}')
    mvinfo = read_mvinfo(os.path.join(folder, f'{tag}_mvinfo.txt'))
    print(f'=== DET1 MV [{label}] tag={tag} frames={len(frames)} ===')

    stats = {
        'world': {'true': [], 'mv': []},
        'skin': {'true': [], 'mv': []},
        'gun_all': {'true': [], 'mv': []},
        'gun_ok': {'true': [], 'mv': []},
        'gun_miss': {'true': [], 'mv': []},
    }
    cov_skin, cov_gun = [], []
    gun_px_counts = []
    skin_px_counts = []
    times = []
    saved_cov = False

    prev_l = None
    prev_skin = None
    prev_gun = None

    for n in frames:
        if n in mvinfo and 'time' in mvinfo[n]:
            times.append(mvinfo[n]['time'])
        cin = read_f16(os.path.join(folder, f'{tag}_mv{n:02d}_in.f16'), 4)
        mv = read_f16(os.path.join(folder, f'{tag}_mv{n:02d}_mvec.f16'), 2)
        h, w = cin.shape[:2]
        dp_map = mv * np.array([-w, -h], dtype=np.float32)  # picture shift t-1 -> t = -mvec * [W, H]
        l_cur = lum(cin)

        depth_p = os.path.join(folder, f'{tag}_mv{n:02d}_depth.r32')
        fol_p = os.path.join(folder, f'{tag}_mv{n:02d}_foliage.pgm')
        obj_p = os.path.join(folder, f'{tag}_mv{n:02d}_objmv.f16')
        has_d = os.path.exists(depth_p)
        has_f = os.path.exists(fol_p)
        has_o = os.path.exists(obj_p)

        hw = read_r32(depth_p) if has_d else None
        fol = read_pgm(fol_p) if has_f else None
        obj = read_f16(obj_p, 4) if has_o else None

        if hw is not None and fol is not None:
            is1p = (hw > 0.0) & (hw < 0.1)
            m_skin = is1p & (np.abs(fol.astype(np.int32) - 77) <= 3)
            m_gun = is1p & (np.abs(fol.astype(np.int32) - 77) > 3) & (np.abs(fol.astype(np.int32) - 97) > 3)
        elif obj is not None and fol is not None:
            is1p = obj[..., 3] > 1.75
            m_skin = is1p & (np.abs(fol.astype(np.int32) - 77) <= 3)
            m_gun = is1p & (np.abs(fol.astype(np.int32) - 77) > 3) & (np.abs(fol.astype(np.int32) - 97) > 3)
        else:
            is1p = np.zeros((h, w), dtype=bool)
            m_skin = np.zeros((h, w), dtype=bool)
            m_gun = np.zeros((h, w), dtype=bool)

        m_world = (~is1p) & (hw > 0.1 if hw is not None else True) & (hw < 0.9999 if hw is not None else True)
        if fol is not None:
            m_world &= (fol < 100)  # exclude grass/leaves for clean camera calibration

        skin_px_counts.append(int(m_skin.sum()))
        gun_px_counts.append(int(m_gun.sum()))
        if obj is not None:
            ok1p = obj[..., 3] > 1.75
            if m_skin.sum() > 100:
                cov_skin.append(float(ok1p[m_skin].mean()))
            if m_gun.sum() > 100:
                cov_gun.append(float(ok1p[m_gun].mean()))
            if args.out and not saved_cov and n >= min(4, frames[-1]) and m_gun.sum() > 500:
                os.makedirs(args.out, exist_ok=True)
                vis = (tone(cin) * 255).astype(np.uint8)
                vis[m_gun & ok1p] = (vis[m_gun & ok1p] * 0.4 + np.array([0, 255, 0]) * 0.6).astype(np.uint8)
                vis[m_gun & (~ok1p)] = (vis[m_gun & (~ok1p)] * 0.25 + np.array([255, 0, 0]) * 0.75).astype(np.uint8)
                vis[m_skin & ok1p] = (vis[m_skin & ok1p] * 0.6 + np.array([0, 180, 255]) * 0.4).astype(np.uint8)
                vis[m_skin & (~ok1p)] = (vis[m_skin & (~ok1p)] * 0.25 + np.array([255, 160, 0]) * 0.75).astype(np.uint8)
                Image.fromarray(vis[h // 4 :, w // 6 :]).save(os.path.join(args.out, f'{label}_objmv_cov.png'))
                saved_cov = True

        if prev_l is not None and not (n in mvinfo and mvinfo[n].get('reset', 0)):
            T = 64
            step = 32
            # World calibration (skip bottom-right where 1P weapon sits; stride 128 for speed)
            for y in range(64, h - T - 32, 128):
                for x in range(64, w - T - 32, 128):
                    wm = m_world[y : y + T, x : x + T]
                    if wm.mean() > 0.90 and (y < h // 2 or x < w // 3):
                        a = prev_l[y : y + T, x : x + T]
                        b = l_cur[y : y + T, x : x + T]
                        if a.std() > 0.015:
                            dx, dy, pk = exact_shift(a, b, wm)
                            if pk >= 0.25 and 0.025 <= np.hypot(dx, dy) <= 6.0:
                                mvp = dp_map[y : y + T, x : x + T][wm].mean(axis=0)
                                stats['world']['true'].append((dx, dy))
                                stats['world']['mv'].append((float(mvp[0]), float(mvp[1])))

            # 1P Skin and Gun tiles restricted strictly to their bounding box (3-4x faster, identical output)
            for key, cmask, pmask in (
                ('skin', m_skin, prev_skin),
                ('gun_all', m_gun, prev_gun),
            ):
                both = cmask & pmask
                ys_b, xs_b = np.where(both)
                if len(ys_b) < 200:
                    continue
                y0 = max(64, (int(ys_b.min()) // step) * step)
                y1 = min(h - T - 32, int(ys_b.max()))
                x0 = max(64, (int(xs_b.min()) // step) * step)
                x1 = min(w - T - 32, int(xs_b.max()))
                for y in range(y0, y1 + 1, step):
                    for x in range(x0, x1 + 1, step):
                        mm = both[y : y + T, x : x + T]
                        if mm.mean() < 0.60:
                            continue
                        a_raw = prev_l[y : y + T, x : x + T]
                        b_raw = l_cur[y : y + T, x : x + T]
                        if a_raw[mm].std() < 0.008:
                            continue
                        if key == 'skin':
                            a_in = highpass_7x7(a_raw, mm)
                            b_in = highpass_7x7(b_raw, mm)
                            dx, dy, pk = exact_shift(a_in, b_in, mm)
                        else:
                            dx, dy, pk = exact_shift(a_raw, b_raw, mm)
                        if pk < 0.25:
                            continue
                        mag = np.hypot(dx, dy)
                        if mag < 0.025 or mag > 6.0:
                            continue
                        mvp = dp_map[y : y + T, x : x + T][mm].mean(axis=0)
                        stats[key]['true'].append((dx, dy))
                        stats[key]['mv'].append((float(mvp[0]), float(mvp[1])))
                        if key == 'gun_all' and obj is not None:
                            ok_frac = float((obj[y : y + T, x : x + T, 3][mm] > 1.75).mean())
                            if ok_frac > 0.85:
                                stats['gun_ok']['true'].append((dx, dy))
                                stats['gun_ok']['mv'].append((float(mvp[0]), float(mvp[1])))
                            elif ok_frac < 0.25:
                                stats['gun_miss']['true'].append((dx, dy))
                                stats['gun_miss']['mv'].append((float(mvp[0]), float(mvp[1])))

        prev_l = l_cur
        prev_skin = m_skin
        prev_gun = m_gun

    fps = 0.0
    if len(times) >= 2 and (times[-1] - times[0]) > 1e-4:
        fps = (len(times) - 1) / (times[-1] - times[0])
    print(f'  est_fps={fps:.1f}  skin_px_avg={np.mean(skin_px_counts):.0f}  gun_px_avg={np.mean(gun_px_counts):.0f}  '
          f'objmv_cov_skin={100*np.mean(cov_skin) if cov_skin else 0:.1f}%  objmv_cov_gun={100*np.mean(cov_gun) if cov_gun else 0:.1f}%')

    res = {'label': label, 'tag': tag, 'fps': fps,
           'objmv_cov_skin': float(np.mean(cov_skin)) if cov_skin else 0.0,
           'objmv_cov_gun': float(np.mean(cov_gun)) if cov_gun else 0.0, 'rois': {}}
    for key in ('world', 'skin', 'gun_all', 'gun_ok', 'gun_miss'):
        t_arr = np.array(stats[key]['true'], dtype=np.float64)
        m_arr = np.array(stats[key]['mv'], dtype=np.float64)
        if len(t_arr) == 0:
            print(f'  {key:9s}: n=0')
            continue
        t2 = (t_arr ** 2).sum(axis=1)
        dot = (t_arr * m_arr).sum(axis=1)
        err = np.hypot(m_arr[:, 0] - t_arr[:, 0], m_arr[:, 1] - t_arr[:, 1])
        # Robust trimmed ratio (ignore top 5% outlier errors from repeating textures)
        ratios = dot / np.maximum(t2, 1e-9)
        inlier = err <= np.percentile(err, 95)
        ratio_ls = float(dot[inlier].sum() / max(t2[inlier].sum(), 1e-9)) if inlier.any() else float(dot.sum() / max(t2.sum(), 1e-9))
        ratio_med = float(np.median(ratios))
        p50, p90 = float(np.percentile(err, 50)), float(np.percentile(err, 90))
        tmag = np.hypot(t_arr[:, 0], t_arr[:, 1])
        # Breakdown by micro (<0.35 px) vs larger
        sm = tmag < 0.35
        r_sm = float(dot[sm].sum() / max(t2[sm].sum(), 1e-9)) if sm.sum() >= 3 else float('nan')
        print(f'  {key:9s}: n={len(t_arr):4d}  |dp_true|={tmag.mean():.3f}px  scale_ls={ratio_ls:.3f}  scale_med={ratio_med:.3f}  '
              f'scale_micro={r_sm:.3f}  err_p50={p50:.3f}px  err_p90={p90:.3f}px')
        res['rois'][key] = {'n': int(len(t_arr)), 'dp_true_mean': float(tmag.mean()),
                            'scale_ls': ratio_ls, 'scale_med': ratio_med, 'err_p50': p50, 'err_p90': p90}
    if args.out:
        os.makedirs(args.out, exist_ok=True)
        with open(os.path.join(args.out, f'{label}_mv.json'), 'w', encoding='utf-8') as f:
            json.dump(res, f, indent=2)


def lap_energy(l_img, mask):
    c = l_img[1:-1, 1:-1]
    lap = 4.0 * c - l_img[:-2, 1:-1] - l_img[2:, 1:-1] - l_img[1:-1, :-2] - l_img[1:-1, 2:]
    m = mask[1:-1, 1:-1]
    if m.sum() < 100:
        return float('nan'), 0
    return float((lap[m] ** 2).mean()), int(m.sum())


def cmd_hf(args):
    folder = args.dir
    def avg_e(tag, use_out):
        frames = list_frames(folder, tag, 'out.f16' if use_out else 'in.f16')
        use = frames[-8:] if len(frames) >= 8 else frames
        es, px = [], []
        for n in use:
            fn = f'{tag}_mv{n:02d}_out.f16' if use_out else f'{tag}_mv{n:02d}_in.f16'
            img = read_f16(os.path.join(folder, fn), 4)
            hw = read_r32(os.path.join(folder, f'{tag}_mv{n:02d}_depth.r32'))
            fol = read_pgm(os.path.join(folder, f'{tag}_mv{n:02d}_foliage.pgm'))
            mask = erode_mask((hw > 0.0) & (hw < 0.1) & (np.abs(fol.astype(np.int32) - 77) <= 3), r=3)
            e, cnt = lap_energy(lum(img), mask)
            if not np.isnan(e):
                es.append(e)
                px.append(cnt)
        return float(np.mean(es)) if es else float('nan'), float(np.mean(px)) if px else 0.0

    e_dlaa_out, px_d = avg_e(args.dlaa_tag, True)
    e_dlaa_in, _ = avg_e(args.dlaa_tag, False)
    e_off_in, px_o = avg_e(args.off_tag, False)
    ratio = e_dlaa_out / max(e_off_in, 1e-12)
    ratio_vs_in = e_dlaa_out / max(e_dlaa_in, 1e-12)
    print(f'=== DET1 HF [{args.label}] ===')
    print(f'  ROI_1P_Skin px: dlaa={px_d:.0f} off={px_o:.0f}')
    print(f'  LapE: DLAA_out={e_dlaa_out:.6e}  DLAA_in={e_dlaa_in:.6e}  AA_off={e_off_in:.6e}')
    print(f'  HF_ratio (DLAA_out/AA_off)={ratio:.3f}  (DLAA_out/DLAA_in)={ratio_vs_in:.3f}')


def cmd_char(args):
    folder, tag, mode, label = args.dir, args.tag, args.mode, args.label
    frames = list_frames(folder, tag, 'out.f16')
    if len(frames) < 6:
        sys.exit(f'Not enough frames for {tag}')
    mvinfo = read_mvinfo(os.path.join(folder, f'{tag}_mvinfo.txt'))
    ao_fids, ao_frames = read_aostream(args.ao) if (args.ao and os.path.exists(args.ao)) else ([], [])

    outs, ins, depths, objs, ssss = [], [], [], [], []
    for n in frames:
        outs.append(lum(read_f16(os.path.join(folder, f'{tag}_mv{n:02d}_out.f16'), 4)))
        ins.append(lum(read_f16(os.path.join(folder, f'{tag}_mv{n:02d}_in.f16'), 4)))
        dp = os.path.join(folder, f'{tag}_mv{n:02d}_depth.r32')
        depths.append(read_r32(dp) if os.path.exists(dp) else None)
        op = os.path.join(folder, f'{tag}_mv{n:02d}_objmv.f16')
        objs.append(read_f16(op, 4) if os.path.exists(op) else None)
        sp = os.path.join(folder, f'{tag}_mv{n:02d}_sss.rgba')
        ssss.append(read_rgba8(sp) if os.path.exists(sp) else None)

    H, W = outs[0].shape
    # Build ROI_3P_Char around center foreground depth (1.5m .. 4.5m)
    proj = mvinfo.get(frames[0], {}).get('proj')
    if depths[0] is not None and proj is not None:
        z0 = linear_z(depths[0], proj)
        roi = (z0 > 1.5) & (z0 < 4.5)
        roi[:, : int(W * 0.25)] = False
        roi[:, int(W * 0.75) :] = False
        roi[: int(H * 0.05), :] = False
        roi[int(H * 0.90) :, :] = False
        # Exclude flat ground near bottom if needed: keep pixels with objmv 3P OR above bottom 15%
        if objs[0] is not None:
            dyn_any = np.zeros((H, W), dtype=bool)
            for o in objs:
                if o is not None:
                    dyn_any |= (o[..., 3] > 0.25) & (o[..., 3] < 1.75)
            if dyn_any[roi].sum() > 2000:
                roi = roi & dyn_any
    else:
        roi = np.zeros((H, W), dtype=bool)
        roi[int(H * 0.15) : int(H * 0.85), int(W * 0.38) : int(W * 0.62)] = True

    def metric_map(seq, is_u8=False):
        a = np.stack(seq, axis=0).astype(np.float32)
        if not is_u8:
            a *= 255.0
        if mode == 'still':
            diff = np.abs(np.diff(a, axis=0))
        else:
            diff = np.abs(a[1:-1] - 0.5 * (a[:-2] + a[2:]))
        return diff.mean(axis=0)

    # Check actual breathing motion in objmv
    dyn_mv_vals = []
    for o in objs:
        if o is not None:
            m = roi & (o[..., 3] > 0.25) & (o[..., 3] < 1.75)
            if m.sum() > 100:
                mag = np.hypot(o[..., 0][m] * W, o[..., 1][m] * H)
                dyn_mv_vals.append(float(mag.mean()))

    print(f'=== DET2 CHAR [{label}] mode={mode} frames={len(frames)} ROI_px={int(roi.sum())} avg_objmv_px={np.mean(dyn_mv_vals) if dyn_mv_vals else 0:.3f} ===')
    if roi.sum() < 500:
        print('  WARNING: ROI_3P_Char too small!')
        return

    ys, xs = np.where(roi)
    y0, y1 = max(0, ys.min() - 24), min(H, ys.max() + 24)
    x0, x1 = max(0, xs.min() - 24), min(W, xs.max() + 24)

    dm_dlaa = metric_map(outs, False)
    dm_in = metric_map(ins, False)
    print(f'  DLAA_out : mean={dm_dlaa[roi].mean():.3f}  p95={np.percentile(dm_dlaa[roi], 95):.3f}')
    print(f'  DLAA_in  : mean={dm_in[roi].mean():.3f}  p95={np.percentile(dm_in[roi], 95):.3f}')
    if args.out:
        os.makedirs(args.out, exist_ok=True)
        save_heatmap(dm_dlaa[y0:y1, x0:x1], os.path.join(args.out, f'{label}_dlaa_heat20.png'), gain=20.0)

    if all(s is not None for s in ssss):
        for ch, cname in ((0, 'SunCS_R'), (1, 'LocalCS_G'), (3, 'LocalGtao_A')):
            dm = metric_map([s[..., ch] for s in ssss], True)
            scale = 2.0 if ch == 3 else 1.0
            print(f'  NearSSS {cname:11s}: mean={dm[roi].mean()*scale:.3f}  p95={np.percentile(dm[roi], 95)*scale:.3f}')
            if args.out:
                save_heatmap(dm[y0:y1, x0:x1] * scale, os.path.join(args.out, f'{label}_sss_{cname}_heat20.png'), gain=20.0)

    if ao_frames:
        # Synchronize AO stream frames with captured mv{n:02d} indices (stream 1 starts with capture).
        ao_use = [ao_frames[n] for n in frames if n < len(ao_frames)]
        if len(ao_use) < 6:
            ao_use = ao_frames[:len(frames)]
        if len(ao_use) >= 6:
            ah, aw = ao_use[0].shape
            roi_ao = roi[::2, ::2][:ah, :aw] if (ah * 2 >= H - 2 and aw * 2 >= W - 2) else roi[:ah, :aw]
            if roi_ao.sum() > 100:
                dm_ao = metric_map(ao_use, True)
                print(f'  GTAO_ao  : mean={dm_ao[roi_ao].mean():.3f}  p95={np.percentile(dm_ao[roi_ao], 95):.3f}  (stream {len(ao_frames)} frames, {aw}x{ah})')
                if args.out:
                    ay0, ay1 = y0 // 2, min(ah, (y1 + 1) // 2)
                    ax0, ax1 = x0 // 2, min(aw, (x1 + 1) // 2)
                    save_heatmap(dm_ao[ay0:ay1, ax0:ax1], os.path.join(args.out, f'{label}_gtao_heat20.png'), gain=20.0)


def cmd_trail(args):
    folder, tag, label = args.dir, args.hist_tag, args.label
    _, ao_hist = read_aostream(args.hist_ao)
    _, ao_clean = read_aostream(args.clean_ao)
    _, ao_inst = read_aostream(args.inst_ao) if (args.inst_ao and os.path.exists(args.inst_ao)) else ([], [])
    frames = list_frames(folder, tag, 'depth.r32')
    mvinfo = read_mvinfo(os.path.join(folder, f'{tag}_mvinfo.txt'))
    proj = mvinfo.get(frames[0], {}).get('proj') if frames else None
    if not ao_hist or not ao_clean or not frames or proj is None:
        sys.exit(f'Missing trail data: hist={len(ao_hist)} clean={len(ao_clean)} depth={len(frames)}')

    valid_frames = [n for n in frames if n < len(ao_hist)]
    if len(valid_frames) < 4:
        valid_frames = frames[:min(len(frames), len(ao_hist))]
    N = len(valid_frames)
    ao_h = [ao_hist[n] for n in valid_frames]
    ah, aw = ao_h[0].shape
    clean_mean = np.mean(ao_clean[-min(8, len(ao_clean)):], axis=0)[:ah, :aw]

    # Align depth strictly to the same captured frame indices as ao_h
    zs = []
    for n in valid_frames:
        hw = read_r32(os.path.join(folder, f'{tag}_mv{n:02d}_depth.r32'))
        z = linear_z(hw, proj)
        zs.append(z[::2, ::2][:ah, :aw] if (ah * 2 >= z.shape[0] - 2) else z[:ah, :aw])
    zs = np.stack(zs, axis=0)
    ao_h = np.stack([a[:ah, :aw] for a in ao_h], axis=0)

    # Reference wall depth: median across time (occluder only covers each pixel briefly)
    z_wall = np.median(zs, axis=0)
    wall_ok = (z_wall > 1.5) & (z_wall < 12.0)

    # Identify occluder mask per frame: z significantly closer than wall
    occ_mask = wall_ok[None, ...] & (zs < z_wall[None, ...] - 0.12)
    occ_px = occ_mask.sum(axis=(1, 2))

    # Instantaneous ground truth if provided (same sweep with CRYMT_GI_GTAOHISTORY=0), else clean_mean
    inst_shift = 0
    if len(ao_inst) >= 4:
        inst_arr = np.stack([a[:ah, :aw] for a in ao_inst], axis=0)
        inst_frames = list_frames(folder, args.inst_tag, 'depth.r32') if args.inst_tag else []
        if args.inst_tag and len(inst_frames) >= 4:
            inst_mvinfo = read_mvinfo(os.path.join(folder, f'{args.inst_tag}_mvinfo.txt'))
            inst_proj = inst_mvinfo.get(inst_frames[0], {}).get('proj') or proj
            inst_valid = [n for n in inst_frames if n < len(ao_inst)]
            if len(inst_valid) >= 4:
                xs_grid = np.arange(aw, dtype=np.float32)[None, :]
                def occ_cx(mask_2d):
                    cnt = float(mask_2d.sum())
                    if cnt <= 200.0:
                        return None
                    return float((mask_2d * xs_grid).sum() / cnt)
                hist_cx = [occ_cx(occ_mask[t]) for t in range(N)]
                inst_zs = []
                for n in inst_valid:
                    hw = read_r32(os.path.join(folder, f'{args.inst_tag}_mv{n:02d}_depth.r32'))
                    z = linear_z(hw, inst_proj)
                    inst_zs.append(z[::2, ::2][:ah, :aw] if (ah * 2 >= z.shape[0] - 2) else z[:ah, :aw])
                inst_occ = [(wall_ok & (z < z_wall - 0.12)) for z in inst_zs]
                inst_cx = [occ_cx(m) for m in inst_occ]
                deltas = []
                for t in range(N):
                    if hist_cx[t] is None:
                        continue
                    best_j, best_d = None, 1e9
                    for j in range(max(0, t - 3), min(len(inst_valid), t + 4)):
                        if inst_cx[j] is None:
                            continue
                        d = abs(inst_cx[j] - hist_cx[t])
                        if d < best_d:
                            best_d = d
                            best_j = j
                    if best_j is not None:
                        deltas.append(best_j - t)
                if deltas:
                    inst_shift = int(np.round(np.median(deltas)))
                idx_list = [inst_valid[int(np.clip(t + inst_shift, 0, len(inst_valid) - 1))] for t in range(N)]
                ao_t = inst_arr[idx_list]
            else:
                ao_t = inst_arr[[min(n, len(ao_inst) - 1) for n in valid_frames]]
        else:
            ao_t = inst_arr[[min(n, len(ao_inst) - 1) for n in valid_frames]]
        has_inst = True
    else:
        ao_t = np.broadcast_to(clean_mean[None, ...], ao_h.shape).copy()
        has_inst = False

    print(f'=== DET3 TRAIL [{label}] N={N} ao_size={aw}x{ah} ao_len=({len(ao_hist)},{len(ao_inst)}) inst_shift={inst_shift:+d} has_inst={has_inst} occ_px_range=[{occ_px.min()},{occ_px.max()}] wall_ao_mean={clean_mean[wall_ok].mean():.2f} ===')

    # For each wall pixel that saw significant occlusion shadow (peak ao_h - clean_mean >= 10) AND cleared before end
    # Determine t_clear = last frame where pixel was occluded by geometry OR (for no-inst) instant AO elevated > clean+2
    peak_diff = ao_h.max(axis=0) - clean_mean
    seen_shadow = wall_ok & (peak_diff >= 10.0) & (~occ_mask[0])
    # Collect dAO(k) for k = 1, 2, 4, 8, 16
    ks = [1, 2, 4, 8, 16]
    vals = {k: [] for k in ks}
    # Build pixel-wise clear frame: last frame index where pixel is still occluded or truth AO > clean + 2.5
    still_busy = occ_mask | (np.abs(zs - z_wall[None, ...]) > 0.03)
    if has_inst:
        # Also wait until ground-truth instant AO drops near baseline (within 3.0) after peak
        busy_ao = (ao_t - clean_mean[None, ...]) > 3.0
        still_busy_clear = still_busy | busy_ao
    else:
        # Without inst stream, wait 1 frame after geometry left pixel (approx far edge of shadow)
        still_busy_clear = still_busy

    ys, xs = np.where(seen_shadow)
    used_px = 0
    for y, x in zip(ys, xs):
        b = still_busy[:, y, x]
        # Must actually be affected by the passing occluder (either blocked or shadowed at peak >= t=1)
        t_peak = int(np.argmax(ao_h[:, y, x]))
        if t_peak == 0 or t_peak >= N - 2:
            continue
        # First frame after t_peak where pixel is static wall and truth AO settled
        bc = still_busy_clear[t_peak:, y, x]
        free = np.where(~bc)[0]
        if len(free) == 0:
            continue
        t_clear = t_peak + int(free[0])
        if t_clear >= N - 1:
            continue
        used_px += 1
        for k in ks:
            tk = t_clear + k - 1  # k=1 -> first cleared frame itself
            if tk < N and (not still_busy_clear[tk, y, x]):
                vals[k].append(float(ao_h[tk, y, x] - ao_t[tk, y, x]))

    print(f'  shadowed_wall_px={int(seen_shadow.sum())}  used_px={used_px}')
    parts = []
    for k in ks:
        if vals[k]:
            arr = np.array(vals[k])
            parts.append(f'k={k}: {arr.mean():+.2f} (p90={np.percentile(arr, 90):+.2f}, n={len(arr)})')
        else:
            parts.append(f'k={k}: n/a')
    print('  dAO (0..255): ' + ' | '.join(parts))

    if args.out and N >= 4:
        os.makedirs(args.out, exist_ok=True)
        # Save mid-pass trail visualization: ao_h - ao_t amplified x8
        mid = N // 2
        diff = np.maximum(ao_h[mid] - ao_t[mid], 0.0)
        save_heatmap(diff, os.path.join(args.out, f'{label}_trail_mid_heat8.png'), gain=8.0)


def main():
    p = argparse.ArgumentParser()
    sub = p.add_subparsers(dest='cmd', required=True)

    pm = sub.add_parser('mv')
    pm.add_argument('dir')
    pm.add_argument('tag')
    pm.add_argument('label')
    pm.add_argument('--out', default='')

    ph = sub.add_parser('hf')
    ph.add_argument('dir')
    ph.add_argument('dlaa_tag')
    ph.add_argument('off_tag')
    ph.add_argument('label')

    pc = sub.add_parser('char')
    pc.add_argument('dir')
    pc.add_argument('tag')
    pc.add_argument('mode', choices=['still', 'idle'])
    pc.add_argument('label')
    pc.add_argument('--ao', default='')
    pc.add_argument('--out', default='')

    pt = sub.add_parser('trail')
    pt.add_argument('dir')
    pt.add_argument('hist_tag')
    pt.add_argument('hist_ao')
    pt.add_argument('clean_ao')
    pt.add_argument('inst_ao', default='')
    pt.add_argument('label')
    pt.add_argument('--inst-tag', default='')
    pt.add_argument('--out', default='')

    args = p.parse_args()
    {'mv': cmd_mv, 'hf': cmd_hf, 'char': cmd_char, 'trail': cmd_trail}[args.cmd](args)


if __name__ == '__main__':
    main()
