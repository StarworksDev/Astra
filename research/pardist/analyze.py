"""Reads a PARDIST_DUMP file and prints deterministic counters plus simulated makespans.

dump line: TAG;POLICY;e:r e:r ...   (entities:ranges per item, item index order)
"""
import sys, math, random, statistics
from collections import OrderedDict

W = int(sys.argv[2]) if len(sys.argv) > 2 else 20
plans = OrderedDict()
for line in open(sys.argv[1]):
    line = line.strip()
    if not line:
        continue
    if line.startswith('MISMATCH'):
        print('!!', line); continue
    tag, pol, items = line.split(';')
    its = [tuple(int(x) for x in t.split(':')) for t in items.split()] if items else []
    plans.setdefault(tag, OrderedDict())[int(pol)] = its

def counters(its):
    e = [a for a, _ in its]
    if not e:
        return dict(items=0)
    tot = sum(e)
    mean = tot / len(e)
    # static round robin (k % W): max worker load / mean worker load
    loads = [0] * W
    for k, x in enumerate(e):
        loads[k % W] += x
    return dict(items=len(e), total=tot, maxItem=max(e), mom=max(e) / mean,
                ranges=sum(r for _, r in its), lastW=max(e[-W:]),
                rr=max(loads) / (tot / W))

def simulate(its, c, oItem, oRange, starts, speeds, noise=None, rng=None):
    """In-order dynamic claim (atomic cursor / TestWorkerPool): a free worker takes the next item."""
    import heapq
    free = [(starts[i], i) for i in range(len(starts))]
    heapq.heapify(free)
    end = 0.0
    for e, r in its:
        t, i = heapq.heappop(free)
        cost = (oItem + r * oRange + e * c) / speeds[i]
        if noise:
            cost *= rng.lognormvariate(0, noise)
        t += cost
        end = max(end, t)
        heapq.heappush(free, (t, i))
    return end

SCEN = {
    # name: (starts, speeds)
    'homog': ([0.0] * W, [1.0] * W),
    'wake1us': ([i * 1.0e3 for i in range(W)], [1.0] * W),
    'hetero': ([i * 1.0e3 for i in range(W)], [1.0] * 16 + [0.6] * (W - 16)),
}
COSTS = {'light2ns': 2.0, 'bw40ns': 40.0, 'heavy200ns': 200.0}   # ns per entity (effective)

OITEM = float(sys.argv[3]) if len(sys.argv) > 3 else 500.0
SHUFFLE = len(sys.argv) > 4 and sys.argv[4] == 'shuffle'

def sims(its, oItem=None, oRange=20.0):
    oItem = OITEM if oItem is None else oItem
    out = {}
    for cn, c in COSTS.items():
        for sn, (st, sp) in SCEN.items():
            if SHUFFLE:
                rng = random.Random(99)
                out[(cn, sn)] = statistics.mean(simulate(rng.sample(its, len(its)), c, oItem, oRange, st, sp) for _ in range(100))
            else:
                out[(cn, sn)] = simulate(its, c, oItem, oRange, st, sp)
        rng = random.Random(1234)
        st, sp = SCEN['hetero']
        out[(cn, 'noisy')] = statistics.mean(simulate(rng.sample(its, len(its)) if SHUFFLE else its, c, oItem, oRange, st, sp, 0.25, rng) for _ in range(200))
    return out

NAMES = {0: 'a', 1: 'even', 2: 'factor', 9: 'chunks'}
VERBOSE = len(sys.argv) > 5
rows = []
for tag, pols in plans.items():
    base = pols.get(0)
    if base is None:
        continue
    bs = sims(base)
    for p, its in pols.items():
        if p == 9:
            ch = [e for e, _ in its]
            print(f'{tag:48s} chunks={len(ch)} max={max(ch) if ch else 0} min={min(ch) if ch else 0}')
            continue
        cn = counters(its)
        if cn['items'] == 0:
            continue
        s = sims(its)
        ratios = {k: s[k] / bs[k] for k in s}
        worst = max(ratios.values()); best = min(ratios.values())
        med = statistics.median(ratios.values())
        name = ('fixed1024', 'grain', 'factor')[p] if tag.startswith('SPARSE') else NAMES[p]
        if VERBOSE:
            print(f"{tag:44s} {name:9s} " + ' '.join(f"{k[0][:5]}/{k[1][:5]}={v:.3f}" for k, v in ratios.items()))
        print(f"{tag:44s} {name:9s} items={cn['items']:4d} maxItem={cn['maxItem']:6d} mom={cn['mom']:.3f} "
              f"rr={cn['rr']:.3f} lastW={cn['lastW']:6d} ranges={cn['ranges']:4d}  sim: best={best:.3f} med={med:.3f} worst={worst:.3f}")
