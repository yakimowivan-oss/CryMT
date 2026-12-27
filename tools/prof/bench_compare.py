"""Compare A/B timedemo runs saved by corepin_ab_bench.ps1 or particle_ab_bench.ps1.
bench_compare.py <dir> <varA> <varB> <levels...>
Reads <dir>/<level>_<var>/crymt_frames.txt, crymt_detail.txt, crymt_stats.txt, and Game.log (or bench log).
"""
import os
import re
import sys


def load_pass2(frames_path, min_pass=400):
    if not os.path.exists(frames_path):
        return None
    toks = open(frames_path, encoding="utf-8", errors="replace").read().split()
    if len(toks) < 20 or toks[0] != "qpcfreq":
        return None
    freq = int(toks[1])
    stamps = [int(x) for x in toks[2:]]
    dur = [(stamps[i + 1] - stamps[i]) * 1000.0 / freq for i in range(len(stamps) - 1)]
    # Skip initial load frames (> 100 ms in first 80 frames).
    start = max((i for i in range(min(len(dur), 80)) if dur[i] > 100.0), default=-1) + 1
    n = len(dur) - start
    if n < 2 * min_pass:
        # Fallback: single pass or short demo, skip first 30 and last 5.
        sel = [d for d in dur[start + 30:len(dur) - 5] if 0.5 < d < 100.0]
        return (start + 30, len(dur) - 5, dur, sel, 0.0) if len(sel) >= 100 else None
    mid = range(start + int(n * 0.35), start + int(n * 0.65))
    cut = max(mid, key=lambda i: dur[i])
    a = cut + 30
    b = len(dur) - 5
    sel_idx = [i for i in range(a, b) if 0.5 < dur[i] < 100.0]
    sel = [dur[i] for i in sel_idx]
    return (a, b, dur, sel_idx, sel, dur[cut])


def load_detail(path):
    rows = {}
    if not os.path.exists(path):
        return rows
    lines = open(path, encoding="utf-8", errors="replace").read().splitlines()
    for line in lines[1:]:
        p = line.split()
        if len(p) >= 13:
            rows[int(p[0])] = [float(x) for x in p[1:6]] + [float(p[11])]
    return rows


def metrics(run_dir):
    res = {}
    fp = os.path.join(run_dir, "crymt_frames.txt")
    p2 = load_pass2(fp)
    if p2:
        a, b, dur, sel_idx, sel, cut_ms = p2
        n = len(sel)
        mean_ms = sum(sel) / n
        s_sorted = sorted(sel)
        k1 = max(1, int(round(n * 0.01)))
        worst1_ms = sum(s_sorted[-k1:]) / k1
        p99_ms = s_sorted[min(n - 1, int(n * 0.99))]
        res.update(n=n, mean_ms=mean_ms, avg_fps=1000.0 / mean_ms, low1_fps=1000.0 / worst1_ms, p99_ms=p99_ms, cut_ms=cut_ms)
        det = load_detail(os.path.join(run_dir, "crymt_detail.txt"))
        dsel = [i for i in sel_idx if i in det]
        if dsel:
            m = [sum(det[i][k] for i in dsel) / len(dsel) for k in range(6)]
            fr = sum(dur[i] for i in dsel) / len(dsel)
            res["main_work"] = fr - m[0] - m[1] - m[2]
            res["wait_end"] = m[0]
            res["wait_barr"] = m[1]
            res["rt_pre"] = m[3]
            res["rt_flush"] = m[4]
    sp = os.path.join(run_dir, "crymt_stats.txt")
    if os.path.exists(sp):
        st = open(sp, encoding="utf-8", errors="replace").read()
        for pat, key in [
            (r"corePin:\s*(.+)", "core_pin"),
            (r"particleMerge:\s*(.+)", "particle_merge"),
            (r"Average FPS:\s*([\d.]+)", "demo_avg"),
        ]:
            m = re.search(pat, st)
            if m:
                res[key] = m.group(1).strip()
    bp = os.path.join(run_dir, "bench.log")
    if os.path.exists(bp):
        bt = open(bp, encoding="utf-8", errors="replace").read()
        avgs = [float(x) for x in re.findall(r"Average FPS:\s*([\d.]+)", bt)]
        mins = [float(x) for x in re.findall(r"Min FPS:\s*([\d.]+)", bt)]
        if len(avgs) >= 2:
            res["demo_avg"] = avgs[1]
        elif avgs:
            res["demo_avg"] = avgs[0]
        if len(mins) >= 2:
            res["demo_min"] = mins[1]
        elif mins:
            res["demo_min"] = mins[0]
    return res


def main():
    if len(sys.argv) < 5:
        print("usage: bench_compare.py <dir> <varA> <varB> <level> [<level>...]")
        sys.exit(1)
    root, va, vb, levels = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
    print(f"{'level':<9} {'var':<6} {'avgFPS':>8} {'1%low':>8} {'meanMs':>8} {'p99Ms':>8} {'mainW':>7} {'wEnd':>7} {'wBarr':>7} {'rtFl':>7} {'demoAvg':>8} {'demoMin':>8} {'n':>5}")
    print("-" * 112)
    for lvl in levels:
        ma = metrics(os.path.join(root, f"{lvl}_{va}"))
        mb = metrics(os.path.join(root, f"{lvl}_{vb}"))
        for v, m in ((va, ma), (vb, mb)):
            def fmt(k, f=".2f"):
                return f"{m[k]:{f}}" if isinstance(m.get(k), (int, float)) else "-"
            print(f"{lvl:<9} {v:<6} {fmt('avg_fps'):>8} {fmt('low1_fps'):>8} {fmt('mean_ms'):>8} {fmt('p99_ms'):>8} "
                  f"{fmt('main_work'):>7} {fmt('wait_end'):>7} {fmt('wait_barr'):>7} {fmt('rt_flush'):>7} "
                  f"{fmt('demo_avg'):>8} {fmt('demo_min'):>8} {fmt('n', 'd'):>5}")
        if "avg_fps" in ma and "avg_fps" in mb:
            d_avg = (mb["avg_fps"] - ma["avg_fps"]) * 100.0 / ma["avg_fps"]
            d_1p = (mb["low1_fps"] - ma["low1_fps"]) * 100.0 / ma["low1_fps"]
            d_ms = mb["mean_ms"] - ma["mean_ms"]
            print(f"  delta {vb} vs {va}: avg {d_avg:+.2f}%, 1%low {d_1p:+.2f}%, frame {d_ms:+.3f} ms")
        for v, m in ((va, ma), (vb, mb)):
            if "core_pin" in m:
                print(f"  [{v}] corePin: {m['core_pin']}")
            if "particle_merge" in m:
                print(f"  [{v}] particleMerge: {m['particle_merge']}")
        print()


if __name__ == "__main__":
    main()
