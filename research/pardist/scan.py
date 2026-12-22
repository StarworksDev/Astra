import sys, statistics
src = open('explore.py').read().split("layouts = ")[0].replace("sys.argv = [sys.argv[0], sys.argv[1], '20', '500']", "sys.argv=[sys.argv[0],'plans-W20.txt',__import__('os').environ.get('SCAN_W','20'),'500']")
exec(src)
def ru(n): return (n + 63) // 64 * 64
def baseline(counts, W):
    total = sum(counts); w = max(W, 1); per = w * 4
    g = min(max(ru(-(-total // per)), 256), 16384)
    items, fill, cur = [], 0, None
    def add(n):
        nonlocal fill, cur
        if fill > 0 and fill + n > g:
            items.append(cur); fill = 0; cur = None
        cur = (cur[0] + n, cur[1] + 1) if cur else (n, 1); fill += n
    for n in counts:
        if n == 0: continue
        if n <= g: add(n); continue
        p = -(-n // g); step = ru(-(-n // p)); b = 0
        while b < n: add(min(step, n - b)); b += step
    items.append(cur)
    return items
# check port
for tag, pols in plans.items():
    if 9 in pols and 0 in pols:
        ch = [e for e, _ in pols[9]]
        if [e for e, _ in baseline(ch, 20)] != [e for e, _ in pols[0]]: print('BASE PORT MISMATCH', tag)
def layout(N, growth=1.5, first=255, cap=32767, smalls=0):
    c, s, x = [], 0, first
    while s < N:
        n = min(int(x), cap, N - s); c.append(n); s += n; x = min(x * growth, cap)
    return c + [100] * smalls
import os; W = int(os.environ.get("SCAN_W", "20"))
for smalls in (0, 32):
    for cap in (32767, 16381, 9357):
        print(f'-- W={W} cap={cap} smalls={smalls}')
        for N in (3000, 6000, 10240, 12000, 15000, 20000, 25000, 30000, 40000, 60000, 100000, 300000):
            ch = layout(N, cap=cap, smalls=smalls)
            a = baseline(ch, W)
            f = cuts_plan(ch, factoring(sum(ch), W))
            sa, sf = sims(a), sims(f)
            r = [sf[k] / sa[k] for k in sa]
            print(f'N={N:7d} a={len(a):4d} f={len(f):4d} med={statistics.median(r):.3f} worst={max(r):.3f} best={min(r):.3f}')
