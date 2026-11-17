"""Thread split per preset and test from a preset_bench.ps1 -Split <tag> run.
bench_split.py <dir: logs\\bench\\<tag>> [min_pass_frames=800]

For each <test>_<preset>.frames.txt (+ .detail.txt, .census.txt): the second benchmark pass (the last run of frames
between hitches over 250 ms that is at least min_pass_frames long), mean per frame of
  frame      main frame time (ms)
  mainWork   frame - waitEnd - waitBarrier - waitOther (main's own work)
  waitEnd    main waits for the previous flush at frame queue
  waitBarr   main held until the render thread's preprocess + shadow prep are done
  waitOther  other main waits (fences, sync slots)
  rtPre      render thread: flush start to the engine callbacks done
  rtFlush    render thread: whole flush
  rtShadow   render thread: shadow prep inside the flush
and from the census the GPU busy time per frame (whole run, D3D12 modes only).
"""
import os
import re
import sys

d = sys.argv[1]
min_pass = int(sys.argv[2]) if len(sys.argv) > 2 else 800


def pass2(frames_path):
    toks = open(frames_path).read().split()
    freq = int(toks[1])
    stamps = [int(x) for x in toks[2:]]
    dur = [(stamps[i + 1] - stamps[i]) * 1000.0 / freq for i in range(len(stamps) - 1)]
    # A timedemo plays a fixed number of frames per pass (1500 on cpu2): two passes, the boundary is the longest frame
    # (a ~190 ms hitch) in the middle of the run after the load.
    start = max((i for i in range(min(len(dur), 50)) if dur[i] > 100), default=-1) + 1
    n = len(dur) - start
    if n < 2 * min_pass:
        return None, dur, 0
    mid = range(start + int(n * 0.35), start + int(n * 0.65))
    cut = max(mid, key=lambda i: dur[i])
    return (cut + 30, len(dur) - 5), dur, round(dur[cut])  # skip the first frames of the pass (camera cut)


def detail(path):
    rows = {}
    if not os.path.exists(path):
        return rows
    lines = open(path).read().splitlines()
    for line in lines[1:]:
        p = line.split()
        if len(p) >= 13:
            rows[int(p[0])] = [float(x) for x in p[1:6]] + [float(p[11])]
    return rows


def gpu_busy(path):
    if not os.path.exists(path):
        return None
    m = re.search(r"GPU busy ([\d.]+) ms/frame", open(path, errors="replace").read())
    return float(m.group(1)) if m else None


names = sorted(f[:-11] for f in os.listdir(d) if f.endswith(".frames.txt"))
tests = ["cpu2", "gpu", "village", "harbor"]
order = ["mt", "dx12", "dlaa", "full", "dlaa_cb"]
names.sort(key=lambda n: (tests.index(n.split("_")[0]) if n.split("_")[0] in tests else 9,
                          order.index(n.split("_", 1)[1]) if n.split("_", 1)[1] in order else 9))
hdr = ["frame", "fps", "mainWork", "waitEnd", "waitBarr", "waitOther", "rtPre", "rtFlush", "rtShadow", "gpuBusy", "n", "cutMs"]
print(f"{'run':<16}" + "".join(f"{h:>10}" for h in hdr))
for n in names:
    win, dur, nruns = pass2(os.path.join(d, n + ".frames.txt"))
    if not win:
        print(f"{n:<16} no pass of {min_pass}+ frames")
        continue
    a, b = win
    sel = [i for i in range(a, b) if dur[i] < 100]
    frame = sum(dur[i] for i in sel) / len(sel)
    rows = detail(os.path.join(d, n + ".detail.txt"))
    dsel = [i for i in sel if i in rows]
    if dsel:
        m = [sum(rows[i][k] for i in dsel) / len(dsel) for k in range(6)]
        fr = sum(dur[i] for i in dsel) / len(dsel)
        work = fr - m[0] - m[1] - m[2]
        vals = [frame, 1000 / frame, work, m[0], m[1], m[2], m[3], m[4], m[5]]
    else:
        vals = [frame, 1000 / frame] + [None] * 7
    vals += [gpu_busy(os.path.join(d, n + ".census.txt")), len(sel), nruns]
    print(f"{n:<16}" + "".join(f"{v:>10}" if isinstance(v, int) else (f"{v:10.2f}" if v is not None else f"{'-':>10}") for v in vals))
