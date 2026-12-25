import sys, os
import numpy as np


def load_ppm(path):
    with open(path, 'rb') as f:
        magic = f.readline().strip()
        assert magic == b'P6', f'Bad PPM {path}: {magic}'
        line = f.readline()
        while line.startswith(b'#'):
            line = f.readline()
        w, h = map(int, line.split())
        maxv = int(f.readline().strip())
        data = np.frombuffer(f.read(), dtype=np.uint8).reshape(h, w, 3).astype(np.float32)
    return data


def luma(img):
    return img[..., 0] * 0.2126 + img[..., 1] * 0.7152 + img[..., 2] * 0.0722


def lap_stats(roi):
    l = luma(roi)
    lap = np.abs(l[:-2, 1:-1] + l[2:, 1:-1] + l[1:-1, :-2] + l[1:-1, 2:] - 4.0 * l[1:-1, 1:-1])
    return float(np.mean(lap)), float(np.percentile(lap, 95)), float(np.percentile(lap, 99))


def roi_stats(img, x0, y0, x1, y1):
    h, w, _ = img.shape
    r = img[int(y0*h):int(y1*h), int(x0*w):int(x1*w)]
    l = luma(r)
    return float(np.mean(l)), float(np.percentile(l, 50)), float(np.percentile(l, 95)), float(np.percentile(l, 99))


def compare_pair(label, path_a, path_b, rois):
    if not (os.path.exists(path_a) and os.path.exists(path_b)):
        print(f'[SKIP] {label}: missing files')
        return
    a = load_ppm(path_a)
    b = load_ppm(path_b)
    print(f'=== {label} ({os.path.basename(path_a)} vs {os.path.basename(path_b)}) ===')
    for name, x0, y0, x1, y1 in rois:
        ma, p50a, p95a, p99a = roi_stats(a, x0, y0, x1, y1)
        mb, p50b, p95b, p99b = roi_stats(b, x0, y0, x1, y1)
        ratio = ma / max(mb, 1e-4)
        h, w, _ = a.shape
        ra = a[int(y0*h):int(y1*h), int(x0*w):int(x1*w)]
        rb = b[int(y0*h):int(y1*h), int(x0*w):int(x1*w)]
        diff = float(np.mean(np.abs(luma(ra) - luma(rb))))
        lma, l95a, l99a = lap_stats(ra)
        lmb, l95b, l99b = lap_stats(rb)
        print(f'  {name:20s}: mean {ma:6.2f} vs {mb:6.2f} (ratio {ratio:5.3f}) | p95 {p95a:6.1f} vs {p95b:6.1f} | |d|={diff:5.2f} | lap_p95 {l95a:5.2f}/{l95b:5.2f} p99 {l99a:5.2f}/{l99b:5.2f}')


def main():
    d = sys.argv[1]
    mode = sys.argv[2] if len(sys.argv) > 2 else 'step1'
    if mode == 'step1':
        compare_pair('1P Weapon DarkBox (occ1 vs occ0)',
                     os.path.join(d, '01_wpn_darkbox_occ1.ppm'),
                     os.path.join(d, '02_wpn_darkbox_occ0.ppm'),
                     [('wpn_quad_br', 0.55, 0.52, 0.96, 0.98),
                      ('wpn_barrel', 0.58, 0.56, 0.82, 0.80),
                      ('box_bg_top', 0.20, 0.10, 0.80, 0.30)])
        compare_pair('1P Weapon Sun (occ1 vs occ0)',
                     os.path.join(d, '03_wpn_sun_occ1.ppm'),
                     os.path.join(d, '04_wpn_sun_occ0.ppm'),
                     [('wpn_quad_br', 0.55, 0.52, 0.96, 0.98),
                      ('wpn_barrel', 0.58, 0.56, 0.82, 0.80),
                      ('sky_top', 0.20, 0.05, 0.80, 0.20)])
        compare_pair('Open Stand (occ1 vs occ0)',
                     os.path.join(d, '05_stand_occ1.ppm'),
                     os.path.join(d, '06_stand_occ0.ppm'),
                     [('full_frame', 0.05, 0.05, 0.95, 0.95),
                      ('center_stand', 0.20, 0.35, 0.80, 0.72),
                      ('sky_ref', 0.25, 0.05, 0.75, 0.18)])
        compare_pair('DarkBox LampOFF (occ1 vs occ0)',
                     os.path.join(d, '07_darkbox_occ1.ppm'),
                     os.path.join(d, '08_darkbox_occ0.ppm'),
                     [('box_interior', 0.22, 0.28, 0.78, 0.72),
                      ('box_floor', 0.25, 0.62, 0.75, 0.88),
                      ('box_spheres', 0.30, 0.42, 0.70, 0.66),
                      ('sun_ref_outer', 0.02, 0.75, 0.14, 0.92)])
    elif mode == 'step2':
        compare_pair('Open Stand (vox1 vs vox0)',
                     os.path.join(d, '01_stand_vox1.ppm'),
                     os.path.join(d, '02_stand_vox0.ppm'),
                     [('full_frame', 0.05, 0.05, 0.95, 0.95),
                      ('center_stand', 0.20, 0.35, 0.80, 0.72),
                      ('sky_ref', 0.25, 0.05, 0.75, 0.18)])
        compare_pair('Closeup Chrome & Gloss (vox1 vs vox0)',
                     os.path.join(d, '03_spheres_vox1.ppm'),
                     os.path.join(d, '04_spheres_vox0.ppm'),
                     [('left_half', 0.15, 0.30, 0.50, 0.75),
                      ('right_half', 0.50, 0.30, 0.85, 0.75),
                      ('center', 0.35, 0.35, 0.65, 0.70)])
        compare_pair('DarkBox LampOFF (vox1 vs vox0)',
                     os.path.join(d, '05_darkbox_vox1.ppm'),
                     os.path.join(d, '06_darkbox_vox0.ppm'),
                     [('box_interior', 0.22, 0.28, 0.78, 0.72),
                      ('box_floor', 0.25, 0.62, 0.75, 0.88),
                      ('box_spheres', 0.30, 0.42, 0.70, 0.66),
                      ('sun_ref_outer', 0.02, 0.75, 0.14, 0.92)])
        compare_pair('1P Weapon DarkBox (vox1 vs vox0)',
                     os.path.join(d, '07_wpn_darkbox_vox1.ppm'),
                     os.path.join(d, '08_wpn_darkbox_vox0.ppm'),
                     [('wpn_quad_br', 0.55, 0.52, 0.96, 0.98),
                      ('wpn_barrel', 0.58, 0.56, 0.82, 0.80),
                      ('box_bg_top', 0.20, 0.10, 0.80, 0.30)])
        compare_pair('1P Weapon Sun (vox1 vs vox0)',
                     os.path.join(d, '09_wpn_sun_vox1.ppm'),
                     os.path.join(d, '10_wpn_sun_vox0.ppm'),
                     [('wpn_quad_br', 0.55, 0.52, 0.96, 0.98),
                      ('wpn_barrel', 0.58, 0.56, 0.82, 0.80),
                      ('sky_top', 0.20, 0.05, 0.80, 0.20)])
        compare_pair('Ground Parallax (envground 1 vs 0)',
                     os.path.join(d, '11_stand_gnd1.ppm'),
                     os.path.join(d, '01_stand_vox1.ppm'),
                     [('sky_top', 0.10, 0.02, 0.90, 0.28),
                      ('center_stand', 0.20, 0.35, 0.80, 0.72),
                      ('lower_ground', 0.15, 0.72, 0.85, 0.96)])


if __name__ == '__main__':
    main()
