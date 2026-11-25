"""The health counters (golden_health.json) of a session's logs: the player's own, or any run's. The preset is found from the logs.
health_check.py                    the last session of both games (<game>\\CryMT\\logs\\mt) and the sessions put aside by run_game.ps1
health_check.py <dir> [...]        these folders (crymt_stats.txt, d3d10_census.txt, d3d12.txt)
Only what is out of its range is printed, with hang records written within an hour of it."""
import datetime
import glob
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
RULES = json.load(open(os.path.join(HERE, "golden_health.json"), encoding="utf-8"))
# In an editor (several viewports) these are not 0 in sessions that looked right (2026-11-25, Sandbox X, 238000 frames): told, not red.
EDITOR = ("GI reads after the scene", "shadow lights left out", "carry-back conflicts")
SESSIONS = r"D:\Games\Crysis-RE\logs\sessions"


def read(d, name):
    p = os.path.join(d, name)
    return open(p, encoding="utf-8", errors="replace").read() if os.path.exists(p) else None


def check(d):
    stats_path = os.path.join(d, "crymt_stats.txt")
    if not os.path.exists(stats_path):
        print("%s: no crymt_stats.txt" % d)
        return 0
    when = os.path.getmtime(stats_path)
    census_path = os.path.join(d, "d3d10_census.txt")
    census = read(d, "d3d10_census.txt") if os.path.exists(census_path) and abs(os.path.getmtime(census_path) - when) < 120 else None
    stats = read(d, "crymt_stats.txt")
    gi = re.search(r", GI (\d+), voxel updates", census) if census else None
    preset = "mt" if census is None else "full" if gi and int(gi.group(1)) > 0 else "dx12"
    texts = {"crymt_stats.txt": stats, "d3d10_census.txt": census, "d3d12.txt": read(d, "d3d12.txt")}
    editor = "editor's main viewport" in stats
    out, told, n = [], [], 0
    for r in RULES:
        if preset not in r.get("presets", [preset]) or texts.get(r["file"]) is None or "min" in r:
            continue
        if r.get("count"):
            v = float(len(re.findall(r["pattern"], texts[r["file"]], re.M)))
        else:
            m = re.search(r["pattern"], texts[r["file"]], re.M)
            if not m:
                continue
            v = float(m.group(1))
        n += 1
        if "max" in r and v > r["max"]:
            (told if editor and r["name"] in EDITOR else out).append("%s %g (at most %g)" % (r["name"], v, r["max"]))
    frames = re.search(r"^frames=(\d+)", stats, re.M)
    hang = read(d, "crymt_hang.txt") or ""
    stamp = datetime.datetime.fromtimestamp(when)
    hangs = [m for m in re.findall(r"^(\d\d:\d\d:\d\d) (stall|no frames)", hang[-200000:], re.M)
             if os.path.exists(os.path.join(d, "crymt_hang.txt")) and abs(os.path.getmtime(os.path.join(d, "crymt_hang.txt")) - when) < 3600]
    if hangs:
        out.append("hang records near the session: %s" % " ".join(t for t, _ in hangs[-3:]))
    print("%s  %s  %s%s, %s frames: %s" % (stamp.strftime("%m-%d %H:%M"), d, preset, " in an editor" if editor else "", frames.group(1) if frames else "?",
                                         "green (%d counters)" % n if not out else "RED\n    " + "\n    ".join(out)))
    for t in told:
        print("    in an editor, not judged: " + t)
    return len(out)


dirs = sys.argv[1:]
if not dirs:
    dirs = [r"D:\Games\Crysis\CryMT\logs\mt", r"D:\Games\Crysis Wars\CryMT\logs\mt"] + sorted(glob.glob(os.path.join(SESSIONS, "*")))[-6:]
bad = sum(check(d) for d in dirs)
sys.exit(1 if bad else 0)
