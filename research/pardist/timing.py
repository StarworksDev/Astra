import json, sys, random, statistics, re
from collections import defaultdict
d = json.load(open(sys.argv[1]))
runs = defaultdict(list)
for b in d['benchmarks']:
    if b.get('run_type') != 'iteration':
        continue
    name = b['run_name'] if 'run_name' in b else b['name']
    m = re.match(r'(.*?)/(\d+)(/50)?/(\d)(/real_time)?$', name)
    if not m:
        continue
    fam, size, var = m.group(1), int(m.group(2)), int(m.group(4))
    runs[(fam, size, var)].append(b['real_time'])
rng = random.Random(5)
def boot(a, b, n=2000):
    rs = []
    for _ in range(n):
        x = statistics.median(rng.choices(a, k=len(a))); y = statistics.median(rng.choices(b, k=len(b)))
        rs.append(x / y)
    rs.sort()
    return rs[int(0.05 * n)], rs[int(0.95 * n)]
names = {0: 'a', 1: 'even', 2: 'factor', 3: 'factor+cur', 4: 'a+cur'}
snames = {0: 'fixed1024', 1: 'grain', 2: 'factor', 3: 'grain+cur', 4: 'factor+cur'}
keys = sorted({(f, s) for f, s, _ in runs})
for fam, size in keys:
    base = runs.get((fam, size, 0))
    if not base:
        continue
    out = f'{fam.replace("BM_ParallelIterate", "PI_").replace("BM_ParIter_", "PX_").replace("BM_Storage_SparseDrivenWrite_Parallel", "SparseWrite"):26s} {size:>8d} base={statistics.median(base)/1000:9.1f}us n={len(base)}'
    for v in range(1, 5):
        r = runs.get((fam, size, v))
        if not r:
            continue
        ratio = statistics.median(r) / statistics.median(base)
        lo, hi = boot(r, base)
        nm = (snames if 'Sparse' in fam else names)[v]
        out += f' | {nm} {ratio:.3f} [{lo:.3f},{hi:.3f}]'
    print(out)
