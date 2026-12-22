"""Summarizes BM_AB_* paired timings: ratio = median over pairs of t_candidate / t_baseline."""
import json, sys, re
from collections import defaultdict
names = {0: 'A/A', 1: 'even', 2: 'factor', 3: 'factor+cursor', 4: 'base+cursor'}
snames = {0: 'A/A', 1: 'grain', 2: 'factor', 3: 'grain+cursor', 4: 'factor+cursor'}
rows = defaultdict(dict)
for path in sys.argv[1:]:
    for b in json.load(open(path))['benchmarks']:
        m = re.match(r'BM_AB_(\w+)/(\d+)/(\d)', b['name'])
        if not m:
            continue
        fam, n, v = m.group(1), int(m.group(2)), int(m.group(3))
        rows[(fam, n)].setdefault(v, []).append((b['ratio'], b['lo'], b['hi'], int(b['pairs'])))
for (fam, n), vs in sorted(rows.items()):
    line = f'{fam:12s} {n:>8d}'
    for v in sorted(vs):
        for r, lo, hi, p in vs[v]:
            nm = (snames if fam == 'SparseWrite' else names)[v]
            line += f' | {nm} {r:.3f} [{lo:.3f},{hi:.3f}]'
    print(line)
