r"""Callers and callees of one function on one CrySampler2 thread, by the Ghidra function tables (rtfuncs.py's names):
inclusive share of the function, then the next frame up (caller) and down (callee) of every sample that holds it.
rtchildren.py <prefix> <thread index> <name or module!+0xRVA part> [depth=1]"""
import os
import sys
from collections import Counter

sys.argv, args = sys.argv[:1] + sys.argv[1:3], sys.argv  # rtfuncs reads argv at import: give it prefix and thread only
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import importlib.util
spec = importlib.util.spec_from_file_location('rtfuncs_names', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'rtfuncs.py'))
src = open(spec.origin).read().split("\n\nprefix, thread = ")[0]  # only the name tables and fn()
ns = {}
exec(compile(src, spec.origin, 'exec'), ns)
fn = ns['fn']

prefix, thread, target = args[1], args[2], args[3]
depth = int(args[4].split('=')[1]) if len(args) > 4 else 1
n = hit = 0
up, down, self_ = Counter(), Counter(), 0
for l in open(prefix + '.samples.txt'):
    p = l.rstrip('\n').split('\t')
    if len(p) < 3 or p[0] != thread:
        continue
    n += 1
    names = [x for x in (fn(f) or f for f in p[2].split(';') if f and f != '?')]
    idx = [i for i, x in enumerate(names) if target in x]
    if not idx:
        continue
    hit += 1
    top = idx[0]  # outermost occurrence (root first)
    if top > 0:
        up[names[top - 1]] += 1
    below = [x for x in names[top + 1:top + 1 + depth]]
    if below:
        down[' > '.join(below)] += 1
    else:
        self_ += 1
print('samples %d, holding "%s": %d (%.1f%%), self %.1f%%' % (n, target, hit, 100 * hit / max(n, 1), 100 * self_ / max(n, 1)))
print('callers:')
for k, v in up.most_common(8):
    print('  %5.1f%%  %s' % (100 * v / n, k))
print('callees:')
for k, v in down.most_common(25):
    print('  %5.1f%%  %s' % (100 * v / n, k))
