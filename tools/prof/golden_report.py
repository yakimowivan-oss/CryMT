"""The measuring of golden_run.ps1.
golden_report.py measure <run dir>                    run.json + golden_stream.raw (or golden_w*_c*.ppm) + logs -> metrics.json
golden_report.py learn <out dir> <baseline.json>      learn_<preset>_<k>.json of every preset -> the baseline (other presets kept)
golden_report.py judge <out dir> <baseline.json> [presets]   metrics.json of the presets against it; exit code 1 when red

A still view (1/8 size: a stream pixel is an 8x8 block), per place:
  luma, r0..r15    mean luma, of the whole frame and of 4 x 4 regions
  step             the largest change of a region's luma from one frame to the next, % of its mean (2026-11-25: the voxel garbage
                   made the GI's shade step 10 % darker in a frame)
  swing            the largest range of a region's luma after a 0.25 s running mean, % (pulsing)
  flicker50/99     over the blocks: the luma's std over time with a 1 s running mean taken off, median and 99th percentile
  jumps            % of block-frames that change by more than 8 steps from one frame to the next
A still view and the turn:
  flashes          frames with at least 150 blocks that leave both neighbours by more than 20 steps in one direction while those agree
                   (shadow dropouts, objects in or out for a frame), per 1000 frames; flashblocks: such blocks, per frame
"""
import glob
import json
import os
import re
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
LUMA = np.array([0.2126, 0.7152, 0.0722], np.float32)
# metric: (the least tolerance, judged). Two-sided ones around the baseline; the others only upwards.
TWO_SIDED = {"luma": 1.0, "region": 2.0}
UPWARDS = {"step": 0.4, "swing": 0.6, "flicker50": 0.15, "flicker99": 1.5, "jumps": 0.1, "flashes": 8.0, "flashblocks": 0.5}


def runmean(x, k):
    k = max(1, k)
    c = np.cumsum(np.concatenate([np.zeros((1,) + x.shape[1:], np.float64), x.astype(np.float64)]), axis=0)
    t = np.arange(x.shape[0])
    a, b = np.maximum(t - k // 2, 0), np.minimum(t + k // 2 + 1, x.shape[0])
    n = (b - a).reshape((-1,) + (1,) * (x.ndim - 1))
    return (c[b] - c[a]) / n


def flashes(y):
    if len(y) < 3:
        return {}
    a, b, c = y[:-2], y[1:-1], y[2:]
    hit = (((b - a > 20) & (b - c > 20)) | ((a - b > 20) & (c - b > 20))) & (np.abs(a - c) < 10)
    per = hit.sum((1, 2))
    return {"flashes": 1000.0 * float((per >= 150).sum()) / len(y), "flashblocks": float(per.mean())}


def still(y, fps):
    """y: frames x h x w luma."""
    n, h, w = y.shape
    rows, cols = np.array_split(np.arange(h), 4), np.array_split(np.arange(w), 4)
    regions = np.stack([y[:, r[0]:r[-1] + 1, c[0]:c[-1] + 1].mean((1, 2)) for r in rows for c in cols], 1)
    means = regions.mean(0)
    out = {"frames": n, "luma": float(y.mean())}
    out.update({"r%d" % i: float(m) for i, m in enumerate(means)})
    safe = np.maximum(means, 4.0)
    out["step"] = float(100 * (np.abs(np.diff(regions, axis=0)) / safe).max())
    if n >= 30:
        smooth = runmean(regions, int(fps / 4))
        out["swing"] = float(100 * ((smooth.max(0) - smooth.min(0)) / safe).max())
        std = (y - runmean(y, int(fps))).std(0)
        out["flicker50"], out["flicker99"] = float(np.median(std)), float(np.percentile(std, 99))
        out["jumps"] = float(100 * (np.abs(np.diff(y, axis=0)) > 8).mean())
    out.update(flashes(y))
    return out


def read_stream(path):
    """(world frames, luma frames x h x w)."""
    data = np.fromfile(path, dtype=np.uint8)
    w, h = (int(v) for v in data[:8].view(np.uint32))
    size = 4 + w * h * 3
    n = (len(data) - 8) // size
    rec = data[8:8 + n * size].reshape(n, size)
    ids = rec[:, :4].copy().view(np.uint32).ravel().astype(np.int64)
    y = np.empty((n, h, w), np.float32)
    for i in range(n):
        y[i] = rec[i, 4:].reshape(h, w, 3).astype(np.float32) @ LUMA
    return ids, y


def read_ppm(path):
    with open(path, "rb") as f:
        assert f.readline().strip() == b"P6"
        w, h = map(int, f.readline().split())
        f.readline()
        a = np.frombuffer(f.read(w * h * 3), dtype=np.uint8).reshape(h, w, 3)
    h8, w8 = h // 8, w // 8
    return a[:h8 * 8, :w8 * 8].reshape(h8, 8, w8, 8, 3).astype(np.float32).mean((1, 3)) @ LUMA


def health(d, preset):
    rules = json.load(open(os.path.join(HERE, "golden_health.json"), encoding="utf-8"))
    out, bad = {}, []
    texts = {}
    for r in rules:
        if "presets" in r and preset not in r["presets"]:
            continue
        if r["file"] not in texts:
            p = os.path.join(d, r["file"])
            texts[r["file"]] = open(p, encoding="utf-8", errors="replace").read() if os.path.exists(p) else None
        text = texts[r["file"]]
        if text is None:
            bad.append("%s: no %s" % (r["name"], r["file"]))
            continue
        if r.get("count"):  # lines that must not be there
            v = float(len(re.findall(r["pattern"], text, re.M)))
        else:
            m = re.search(r["pattern"], text, re.M)
            if not m:
                bad.append("%s: its line is not in %s" % (r["name"], r["file"]))
                continue
            v = float(m.group(1))
        out[r["name"]] = v
        if ("max" in r and v > r["max"]) or ("min" in r and v < r["min"]):
            bad.append("%s %g (allowed %s..%s)" % (r["name"], v, r.get("min", ""), r.get("max", "")))
    return out, bad


def measure(d):
    run = json.load(open(os.path.join(d, "run.json"), encoding="utf-8-sig"))
    names = run["segments"].split(",")
    res, bad = {}, []
    if run["problem"]:
        bad.append("run: " + run["problem"])
    if run["d3d10"]:
        windows = {}
        for p in glob.glob(os.path.join(d, "golden_w*_c*.ppm")):
            m = re.search(r"_w(\d+)_c(\d+)\.ppm$", p)
            windows.setdefault(int(m.group(1)), []).append((int(m.group(2)), p))
        got = [np.stack([read_ppm(p) for _, p in sorted(v)]) for _, v in sorted(windows.items())]
        if len(got) != len(names):
            bad.append("run: %d pictures' places, expected %d" % (len(got), len(names)))
        for name, y in zip(names, got):
            res[name] = still(y, 100)
    else:
        p = os.path.join(d, "golden_stream.raw")
        if not os.path.exists(p):
            bad.append("run: no frame stream")
        else:
            ids, y = read_stream(p)
            cuts = [0] + [i for i in range(1, len(ids)) if ids[i] - ids[i - 1] > 10 or ids[i] < ids[i - 1]] + [len(ids)]
            segs = [(a, b) for a, b in zip(cuts[:-1], cuts[1:]) if b - a >= 60]
            if len(segs) != len(names):
                bad.append("run: %d records, expected %d (%s)" % (len(segs), len(names), " ".join(str(b - a) for a, b in segs)))
            for name, (a, b) in zip(names, segs):
                fps = (b - a) / float(run["still"])
                res[name] = still(y[a:b], fps) if name.endswith(".still") else dict(frames=b - a, **flashes(y[a:b]))
    h, hbad = health(d, run["preset"])
    info = {}
    c = os.path.join(d, "d3d10_census.txt")
    if os.path.exists(c) and not run["d3d10"]:
        m = re.search(r"GPU busy ([\d.]+) ms/frame", open(c, encoding="utf-8", errors="replace").read())
        if m:
            info["gpu_ms"] = float(m.group(1))
    out = {"run": run, "segments": res, "health": h, "bad": bad + hbad, "info": info}
    json.dump(out, open(os.path.join(d, "metrics.json"), "w"), indent=1)
    line = " ".join("%s %.1f/s" % (k, v["frames"] / float(run["still"])) for k, v in res.items() if k.endswith(".still") and not run["d3d10"])
    print("%-8s %3d s  GPU %s ms  frames: %s%s" % (run["preset"], run["seconds"], info.get("gpu_ms", "?"), line or "-", "  PROBLEMS: " + "; ".join(out["bad"]) if out["bad"] else ""))


def learn(out, base_path):
    base = json.load(open(base_path)) if os.path.exists(base_path) else {}
    runs = {}
    for p in sorted(glob.glob(os.path.join(out, "learn_*_*.json"))):
        m = re.search(r"learn_(\w+?)_(\d+)\.json$", p)
        runs.setdefault(m.group(1), []).append(json.load(open(p)))
        os.remove(p)
    for preset, ms in runs.items():
        bad = [b for m in ms for b in m["bad"]]
        if bad:
            print("%s: NOT learned, a run had problems: %s" % (preset, "; ".join(bad[:3])))
            continue
        segs = {}
        for name in ms[0]["segments"]:
            segs[name] = {}
            for k in ms[0]["segments"][name]:
                v = [m["segments"][name][k] for m in ms if name in m["segments"] and k in m["segments"][name]]
                segs[name][k] = [float(np.mean(v)), float(np.max(v) - np.min(v)), len(v)]
        r = ms[-1]["run"]
        base[preset] = {"segments": segs, "commit": r["commit"], "time": r["time"], "ini": r["ini"], "runs": len(ms)}
        print("%s: learned from %d runs (%s)" % (preset, len(ms), r["commit"]))
    json.dump(base, open(base_path, "w"), indent=1)
    return 0


def judge(out, base_path, only):
    base = json.load(open(base_path)) if os.path.exists(base_path) else {}
    red_all = 0
    for p in sorted(glob.glob(os.path.join(out, "*", "metrics.json"))):
        m = json.load(open(p))
        preset = m["run"]["preset"]
        if only and preset not in only.split(","):
            continue
        red, better, checks = list(m["bad"]), [], len(m["health"])
        b = base.get(preset)
        # what is known to be wrong: written with its value, not judged, until it is fixed and taken out of the file
        known = {k: why for e in json.load(open(os.path.join(HERE, "golden_known.json"), encoding="utf-8")) if e["preset"] == preset
                 for k, why in ((e["what"], e["why"]),)}
        told = []
        if not b:
            red.append("no baseline")
        else:
            for name, want in b["segments"].items():
                got = m["segments"].get(name)
                if got is None:
                    red.append("%s: not measured" % name)
                    continue
                for k, (mean, spread, _) in want.items():
                    if k not in got:
                        continue
                    v = got[k]
                    if "%s %s" % (name, k) in known:
                        told.append((known["%s %s" % (name, k)], "%s %s %.1f (%.1f)" % (name.replace(".still", ""), k, v, mean)))
                        continue
                    kind = "region" if re.fullmatch(r"r\d+", k) else k
                    if kind in TWO_SIDED:
                        tol = max(TWO_SIDED[kind], 3 * spread)
                        checks += 1
                        if abs(v - mean) > tol:
                            red.append("%s %s %.2f, baseline %.2f +- %.2f" % (name, k, v, mean, tol))
                    elif kind in UPWARDS:
                        tol = max(UPWARDS[kind], 3 * spread, 0.5 * mean)
                        checks += 1
                        if v > mean + tol:
                            red.append("%s %s %.2f, baseline %.2f, at most %.2f" % (name, k, v, mean, mean + tol))
                        elif mean > 2 * UPWARDS[kind] and v < 0.5 * mean:
                            better.append("%s %s %.2f (%.2f)" % (name, k, v, mean))
        note = ""
        if b and b["ini"] != m["run"]["ini"]:
            note = "  (CryMT.ini is not the baseline's)"
        print("%-8s %s  %d checks, commit %s%s" % (preset, "RED" if red else "green", checks, m["run"]["commit"], note))
        for r in red[:14]:
            print("    " + r)
        if len(red) > 14:
            print("    ... and %d more" % (len(red) - 14))
        for why in sorted({t[0] for t in told}):
            print("    known, not judged: %s: %s" % (why, ", ".join([t[1] for t in told if t[0] == why and re.search(r" (step|flicker50|jumps|flashes|flashblocks) ", t[1])])))
        if better:
            print("    better: " + "; ".join(better[:6]))
        red_all += bool(red)
        rec = {"time": m["run"]["time"], "preset": preset, "commit": m["run"]["commit"], "dll": m["run"]["dll"], "env": m["run"]["env"], "note": m["run"]["note"],
               "red": red, "info": m["info"], "segments": m["segments"]}
        with open(os.path.join(out, "history.jsonl"), "a") as f:
            f.write(json.dumps(rec) + "\n")
    print("ALL GREEN" if not red_all else "RED: %d presets" % red_all)
    return 1 if red_all else 0


if __name__ == "__main__":
    if sys.argv[1] == "measure":
        measure(sys.argv[2])
    elif sys.argv[1] == "learn":
        sys.exit(learn(sys.argv[2], sys.argv[3]))
    else:
        sys.exit(judge(sys.argv[2], sys.argv[3], sys.argv[4] if len(sys.argv) > 4 else ""))
