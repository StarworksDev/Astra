"""Python ports of the plan builders, to explore factoring parameters on the probed chunk layouts."""
import sys, statistics, random
sys.argv = [sys.argv[0], sys.argv[1], '20', sys.argv[2]]
exec(open('analyze.py').read().split("NAMES = ")[0])  # reuse simulate/SCEN/COSTS/counters

def ru64(n): return (n + 63) // 64 * 64

def cuts_plan(counts, sizes):
    total = sum(counts)
    targets, acc = [], 0
    for s in sizes[:-1]:
        acc += s; targets.append(acc)
    # effective cuts
    starts, st = [], 0
    for c in counts: starts.append(st); st += c
    cuts = []
    j = 0
    for t in targets:
        if t <= 0 or t >= total: continue
        while t >= starts[j] + counts[j]: j += 1
        o = min((t - starts[j] + 32) // 64 * 64, counts[j])
        e = starts[j] + o
        if e == 0 or e >= total or (cuts and cuts[-1] >= e): continue
        cuts.append(e)
    # items as (entities, ranges)
    bounds = [0] + cuts + [total]
    items = []
    for a, b in zip(bounds, bounds[1:]):
        r = 0
        for s0, c in zip(starts, counts):
            if c and s0 < b and s0 + c > a: r += 1
        items.append((b - a, r))
    return items

def factoring(total, W, floor=256, cap=16384, x=2, tailfloor=None):
    sizes, R = [], total
    while R > 0:
        s = ru64(-(-R // (x * W)))
        s = max(s, floor); s = min(s, cap)
        if tailfloor is not None and s == floor and R <= W * floor:
            s = max(tailfloor, ru64(-(-R // W)))   # last batch: spread what is left over W items
        for _ in range(W):
            if R <= 0: break
            t = min(s, R); sizes.append(t); R -= t
    if len(sizes) >= 2 and sizes[-1] < floor // 2:
        sizes[-2] += sizes[-1]; sizes.pop()
    return sizes

layouts = {tag: [e for e, _ in pols[9]] for tag, pols in plans.items() if 9 in pols}
def adapt(c, W):
    n = sum(c)
    fl = min(256, max(64, ru64(-(-n // (4 * W)))))
    return factoring(n, W, floor=fl)
variants = {
    'factor': lambda c, W: factoring(sum(c), W),
    'f128': lambda c, W: factoring(sum(c), W, floor=128),
    'f64': lambda c, W: factoring(sum(c), W, floor=64),
    'adapt': adapt,
}
# check the port against the C++ factoring plan
for tag, pols in plans.items():
    if 9 in pols and 2 in pols:
        mine = cuts_plan(layouts[tag], factoring(sum(layouts[tag]), 20))
        if [e for e, _ in mine] != [e for e, _ in pols[2]]:
            print('PORT MISMATCH', tag)
for tag, ch in layouts.items():
    if sum(ch) < 2000: continue
    base = plans[tag][0]
    bs = sims(base)
    line = f'{tag[:40]:40s}'
    for vn, fn in variants.items():
        its = cuts_plan(ch, fn(ch, 20))
        s = sims(its)
        r = [s[k] / bs[k] for k in s]
        line += f' | {vn} n={len(its):3d} med={statistics.median(r):.3f} worst={max(r):.3f}'
    print(line)
