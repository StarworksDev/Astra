import sys
sys.argv = [sys.argv[0], 'plans-W20.txt', '20', '500']
exec(open('analyze.py').read().split("NAMES = ")[0])
exec(open('explore.py').read().split("layouts = ")[0].split("exec(open")[0].split("import sys, statistics, random")[1]) if False else None
import statistics
from importlib import util
spec = util.spec_from_file_location('ex', 'explore.py')
# reuse the port: hybrid = baseline when total <= 2*W*256
src = open('explore.py').read().split("layouts = ")[0]
src = src.replace("sys.argv = [sys.argv[0], sys.argv[1], '20', '500']", "")
exec(src)
rows = [('PI_Single', 'BM_ParallelIterateSingleComponent'), ('PI_Two', 'BM_ParallelIterateTwoComponents'),
        ('PI_Three', 'BM_ParallelIterateThreeComponents'), ('PI_Five', 'BM_ParallelIterateFiveComponents'),
        ('PX_Skewed', 'BM_ParIter_Skewed'), ('PX_HeavyBody', 'BM_ParIter_HeavyBody'),
        ('PX_HalfDisabled', 'BM_ParIter_HalfDisabled'), ('PX_ChangedTracked', 'BM_ParIter_ChangedTracked')]
print('| workload | N | (a) items / max_over_mean / last-W max | even items / mom / sim med, worst | factoring items / mom / last-W max / sim med, worst |')
print('|---|---|---|---|---|')
for short, fam in rows:
    for n in (4000, 10000, 100000, 1000000):
        tag = f'{fam}/{n}'
        if tag not in plans: continue
        pols = plans[tag]
        ch = [e for e, _ in pols[9]]
        a = pols[0]; ev = pols[1]
        fa = cuts_plan(ch, factoring(sum(ch), 20)) if sum(ch) > 8 * 20 * 256 else a
        bs = sims(a)
        def summ(its):
            s = sims(its); r = [s[k] / bs[k] for k in s]
            return statistics.median(r), max(r)
        ca, ce, cf = counters(a), counters(ev), counters(fa)
        me, we = summ(ev); mf, wf = summ(fa)
        print(f"| {short} | {n//1000}K | {ca['items']} / {ca['mom']:.2f} / {ca['lastW']} | {ce['items']} / {ce['mom']:.2f} / {me:.2f}, {we:.2f} | {cf['items']} / {cf['mom']:.2f} / {cf['lastW']} / {mf:.2f}, {wf:.2f} |")
