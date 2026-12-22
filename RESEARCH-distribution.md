# Parallel work distribution: grain (P6) and Sparse item size (P9)

Branch `research/parallel-distribution` (throwaway), based on `feat/parallel-ranges` @ b9951d5. W = 20 (i7-12700K, 19 pool threads + caller) unless stated.

## Recommendation (one page)

**P6 grain: keep (a). P9 Sparse: keep the fixed 1024.** No candidate passed the adoption gate in the measurements this machine allows; the best derived algorithm (F+C below) wins only in the idealised simulation and for the compute-bound body, and loses up to 2.8 % on light bodies at 100K in paired timing. One quiet P-core run (command at the end of this page) can still overturn this for F+C; nothing else is pending.

What was derived and tried (all in one binary, selected at run time):

- **F+C (factoring + in-order cursor)**, the Astra-specific candidate. Above N > 8·W·256 visited slots (40 960 at W = 20), cut the walk-order stream of slots into batches of W equal items, each batch taking half of what remains: `size = clamp(roundUp64(ceil(R / 2W)), 256, 16384)` (factoring, Hummel/Schonberg/Flynn 1992); cuts on 64-multiples inside a chunk or on chunk ends, so an item may span chunks. At or below the threshold the plan is exactly (a). Items are claimed from one atomic cursor in index order (`ParallelFor(min(W, items), 1)` lanes), because factoring needs big-first/small-last and enkiTS does not claim in index order. Sparse: the same rule over the driving set's dense array, (a)'s `ParallelGrain(n, W)` split below the threshold.
- **Even**: K = ceil(N / grain) equal items cut over the stream (chunk-boundary-aware packing, count-only grain).
- **Cost-derived grain** and **work stealing**: rejected by analysis (details).

**Measured (paired in-process A/B, leased machine).** Each pair times the baseline walk and the candidate walk back to back (ABBA), 3000 pairs at 10K, 600 at 100K, 150 at 1M; ratio = median of t_candidate / t_baseline, 90 % bootstrap interval. The A/A control sits within +-0.5 % at 10K/100K and +-1.5 % at 1M; HeavyBody/1M (40 pairs of 64 ms in that run) is unusable (A/A 2.3). For F+C at 10K the plan is (a) by construction, so its 10K row measures the cursor alone.

| workload | N | (a): items / max_over_mean / largest of last W items | even: items / mom / sim med, worst / **measured** | F+C: items / mom / largest of last W / sim med, worst / **measured** |
|---|---|---|---|---|
| Two | 10K | 45 / 1.15 / 256 | 40 / 1.15 / 1.00, 1.28 / **1.013** | = (a) / **1.006** (cursor) |
| Two | 100K | 84 / 1.08 / 1280 | 79 / 1.01 / 1.00, 1.03 / **1.009** | 96 / 2.48 / 320 / 0.92, 1.00 / **1.028** |
| Two | 1M | 121 / 1.43 / 10112 | 80 / 1.00 / 1.01, 1.11 / **0.999** | 176 / 2.89 / 323 / 0.91, 0.94 / **0.999** |
| Three | 10K | 45 / 1.15 / 256 | 40 / 1.17 / 0.99, 1.03 / **1.011** | = (a) / **1.003** |
| Three | 100K | 86 / 1.10 / 1216 | 79 / 1.04 / 1.00, 1.05 / **1.002** | 96 / 2.48 / 320 / 0.91, 0.99 / **1.010** |
| Three | 1M | 136 / 1.69 / 12448 | 80 / 1.00 / 0.96, 1.05 / **1.009** | 176 / 2.89 / 288 / 0.89, 0.91 / **1.011** |
| Skewed | 10K | 59 / 1.14 / 256 | 52 / 1.18 / 1.06, 1.14 / **1.016** | = (a) / **1.008** |
| Skewed | 100K | 83 / 1.08 / 1344 | 77 / 1.03 / 1.00, 1.02 / **1.013** | 103 / 2.67 / 300 / 0.93, 0.97 / **1.016** |
| Skewed | 1M | 93 / 1.06 / 11446 | 80 / 1.00 / 0.99, 1.12 / **1.003** | 179 / 2.93 / 300 / 0.91, 0.94 / **1.006** |
| HeavyBody | 4K | 19 / 1.22 / 256 | 16 / 1.15 / 1.00, 1.12 / **1.000** | = (a) / **0.998** |
| HeavyBody | 10K | 45 / 1.15 / 256 | 40 / 1.15 / 1.00, 1.28 / **1.001** | = (a) / **0.998** |
| HeavyBody | 100K | 84 / 1.08 / 1280 | 79 / 1.01 / 1.00, 1.03 / **0.998** | 96 / 2.48 / 320 / 0.92, 1.00 / **0.985** |
| HeavyBody | 1M | 121 / 1.43 / 10112 | 80 / 1.00 / 1.01, 1.11 / n/a | 176 / 2.89 / 323 / 0.91, 0.94 / n/a |
| HalfDisabled | 10K | 44 / 1.13 / 256 | 40 / 1.21 / 1.00, 1.06 / **1.023** | = (a) / **1.003** |
| HalfDisabled | 100K | 84 / 1.08 / 1280 | 79 / 1.03 / 1.00, 1.03 / **1.012** | 96 / 2.51 / 320 / 0.92, 0.99 / **1.012** |
| HalfDisabled | 1M | 122 / 1.45 / 8192 | 80 / 1.00 / 1.03, 1.12 / **1.001** | 176 / 2.89 / 338 / 0.92, 0.96 / **1.004** |
| Sparse write, n = 5000 | 10K | fixed: 5 items | grain: 20 items / 0.50, 1.15 / **1.017** | 20 items (= grain) / **1.009** |
| Sparse write, n = 50 000 | 100K | fixed: 49 items | grain: 79 items / 0.93, 1.05 / **1.012** | 80 items / 337 / 0.85, 1.04 / **1.016** |
| Sparse write, n = 500 000 | 1M | fixed: 489 items | grain: 80 items / 0.98, 1.18 / **0.993** | 148 items / 288 / 0.98, 1.04 / **0.979** (A/A 0.987) |

Counters (items, max_over_mean, largest of the last W items) are deterministic, from the real plans (probe). "sim median, worst" = simulated makespan relative to (a) over 16 scenarios (3 body costs x {equal workers, staggered wake-up, 4 workers at 0.6x, noisy}), in-order claiming, 500 ns per item. Measured = paired A/B ratio vs (a) (intervals in `research/pardist/ab-leased-1.json`, `ab.py`). More rows (Single, Five, ChangedTracked) are in Details.

**Reading.** (1) The 1M weakness is real in the counter and costs nothing measurable: even fixes max_over_mean to 1.00 and measures 0.999-1.009 at 1M, because dynamic claiming with ~4+ items per worker absorbs item-size spread. (2) F+C helps only the compute-bound body (HeavyBody/100K -1.5 %, interval [0.984, 0.987]); memory-light bodies measure +1 to +2.8 % at 100K (cause not isolated: its larger first items under preemption, or its extra items and ranges). (3) The cursor alone costs +0.3 to +0.7 % on light bodies at 10K (a second dispatch level and one contended counter) and nothing on HeavyBody. (4) More Sparse items cost more than they balance here (+1.2 to +2.3 % at n = 5000 / 50 000).

**Caveat.** Leased runs are rate-limited and share the machine, so 20 worker threads do not get 20 dedicated cores. A preempted thread holding a large item can stall the tail, which would penalise factoring's big first items (a hypothesis, not isolated), while the simulation assumes dedicated cores. The measured ratios are the better evidence for a shared desktop (and arguably for a game, whose job threads compete with render and audio threads); only the quiet P-core run can show the dedicated-core case.

**Determinism, if F+C is ever adopted (constraint i).** The plan is a pure function of the visited slot counts in walk order (decided on the calling thread in phase 1, as today) and W: `FactoringSizes(N, W)` -> cut targets -> `BuildPlanFromCuts`, no clock, no RNG, no per-run state. Item indices stay dense `[0, items)` and follow the walk order. The cursor changes only which thread runs item w, never what w contains or the index the factory receives, so deferred-command keys `{iterationIndex = w, recordSequence}` and therefore the flush order are unchanged. The Sparse split moves from f(n) to f(n, W), the same dependency the range path already documents ("do not store w or compare it across machines"). **Constraint ii:** every range boundary inside a chunk is a multiple of 64 (cuts are rounded to 64 or snapped to the chunk end), phase 1 / phase 2 are untouched. **Constraint iii:** the serial path (ForEach, below-threshold, no scheduler) never builds a plan; the only new work is on the parallel path (two small vectors per call, avoidable in production).

**Quiet P-core confirmation (owner's window).** Needs the branch's Dist bench binary (`premake5 vs2026`, then the build line in Method). In the quiet window, from Git Bash:

```
cd <worktree>
<local lease tool> bin/Dist-windows-x86_64/AstraBenchmark/AstraBenchmark.exe --benchmark_filter=BM_AB_ --benchmark_out=research/pardist/ab-quiet.json --benchmark_out_format=json
python research/pardist/ab.py research/pardist/ab-quiet.json
```

Decision rule: the A/A rows (variant 0) must sit within [0.99, 1.01], else the run is not quiet. Adopt F+C for P6 only if every `factor+cursor` row (variant 3) is <= 1.02 and it is < 1.00 at 100K on Two, Skewed and HeavyBody; adopt the Sparse split only if its `factor+cursor` rows (Sparse variant 4) pass the same test. Otherwise (a) and the fixed 1024 stay. HeavyBody/1M now runs 150 pairs (about 20 s per variant); the leased run used 40 and was unusable.

---

## Details

### Why (a)'s counters degrade at 1M (and why it does not matter)

The probe captured the exact plan input (visited slot counts per chunk, walk order). Chunks grow by 1.5x up to 512 KB, so at 1M most chunks are full: 16381 slots for Position+Velocity (32 B/entity), 14559 for three components, 9357 for five, 8160 for Position+EnPos. The 1M grain is 12544.

- Chunk count c in (grain, 2·grain) (Two, HeavyBody: 16381): (a) splits each chunk in two halves of 8192 and 8189. Two halves exceed the grain, so every half is its own item, while the small early chunks are packed up to a full grain. Items are 8.2K with a few 11-12K: max_over_mean 1.43.
- c in (grain/2, grain] (Three: 14559 -> halves of 7296/7263; HalfDisabled: 8160 slots): the same pattern, one chunk or half-chunk per item next to packed full-grain items: 1.69 and 1.45.
- Single (32767 slots, split in 3 x 10944) and the 100K layouts happen to divide evenly: 1.02-1.10.

So the weakness is packing per range with a hard per-item cap: an item never takes part of the next chunk. Any stream cut (even or factoring) removes it (max_over_mean 1.00 for even), and even then measures 0.999 / 1.009 / 1.003 / 1.001 at 1M (Two / Three / Skewed / HalfDisabled): with ~4-7 items per worker claimed dynamically, item-size spread is absorbed. max_over_mean is a poor predictor of time under dynamic claiming; the largest item among the last W claimed is the better one.

Remaining counter rows (no paired timing taken):

| workload | N | (a) items / mom / last-W max | even items / mom / sim med, worst | F+C items / mom / last-W max / sim med, worst |
|---|---|---|---|---|
| Single | 10K | 44 / 1.13 / 256 | 40 / 1.13 / 0.99, 1.21 | = (a) |
| Single | 100K | 85 / 1.09 / 1280 | 79 / 1.04 / 0.99, 1.05 | 96 / 2.51 / 320 / 0.90, 0.97 |
| Single | 1M | 93 / 1.02 / 10944 | 80 / 1.00 / 1.01, 1.13 | 176 / 2.89 / 310 / 0.92, 0.95 |
| Five | 10K | 43 / 1.10 / 256 | 40 / 1.14 / 0.99, 1.23 | = (a) |
| Five | 100K | 86 / 1.10 / 1216 | 79 / 1.02 / 1.00, 1.05 | 96 / 2.50 / 320 / 0.92, 0.98 |
| Five | 1M | 107 / 1.21 / 11297 | 80 / 1.00 / 1.00, 1.11 | 176 / 2.89 / 340 / 0.89, 0.94 |
| ChangedTracked | 10K | 44 / 1.13 / 256 | 40 / 1.20 / 0.99, 1.02 | = (a) |
| ChangedTracked | 100K | 86 / 1.10 / 1216 | 79 / 1.04 / 1.00, 1.07 | 96 / 2.51 / 320 / 0.91, 0.99 |
| ChangedTracked | 1M | 94 / 1.13 / 10944 | 80 / 1.00 / 1.01, 1.12 | 176 / 2.89 / 337 / 0.92, 0.96 |

### Candidates

1. **Cost-derived grain (columns, bytes, selectivity): rejected without a prototype.** PX_HeavyBody and PI_Two have the same view (`Position, Velocity`), the same columns and the same bytes, and differ about 30x in per-entity cost (64 hash rounds). A static estimate from the view cannot see the body, so it would size both alike; and any estimate from measured time would make item boundaries depend on timing, which breaks constraint (i). What a cost model can set is the floor (items big enough that per-item overhead stays small for the cheapest body); the existing 256 is kept. Factoring is the cost-oblivious answer: big items amortise overhead, small last items bound the tail, whatever the body costs.
2. **Chunk-boundary-aware packing ("even")**: K = ceil(N / ParallelGrain) equal items cut over the stream. Fixes max_over_mean (1.00) but gives exactly ~4 items per worker with no slack: with 4 slow cores or wake-up stagger the last round has no small items to balance with. Simulated worst +11 to +13 % at 1M, +28 % at 10K. Rejected.
3. **Factoring**: batches of W items, each half the remainder, floor 256, cap 16384. Simulated 8-11 % shorter makespan at 100K/1M, never worse in any scenario at >= 100K. Below ~25K at W = 20 it is mixed (median ~1.0, worst +18 % on Skewed/10K): the batches hit the floor at once and only the item count changes. Hence the threshold N > 8·W·256 (first item >= 4 floors), below which (a) is used unchanged.
4. **Dynamic distribution (cursor / stealing)**. Both schedulers Astra runs on already claim dynamically at item granularity: the test pool's `next.fetch_add(batch = 1)`, and Arcane's enkiTS (`m_RangeToRun = setSize / (T·(T-1))`, below 1 -> `m_MinRange = 1`, plus stealing). So a cursor adds nothing to (a). It matters for factoring: enkiTS splits the set into T-1 contiguous partitions, one per thread, so the small tail items run at the same time as the big head items. Simulated with a random claim order, factoring is **8-19 % slower** than (a) at 100K/1M. The cursor fixes the claim order to the index order on any scheduler. F+C ships them together.
5. **Sparse split**: fixed 1024 leaves workers idle at small n (n = 5000: 5 items for 20 workers) and costs 489 dispatches at n = 500 000. The grain rule gives 20 and 80 items; factoring above the threshold keeps the tail at ~300 entries.

### Method

- Code: `include/Astra/Registry/ParallelPlan.hpp` namespace `Detail::Research` (`BuildEvenPlan`, `FactoringSizes`, `BuildFactoringPlan`, `BuildPlanFromCuts`, `SparseItems`), selected at run time by `g_planPolicy` / `g_sparsePolicy` / `g_dispatchPolicy` (env `ASTRA_PARDIST_PLAN`, `_SPARSE`, `_DISPATCH`, so unmodified test suites run under a candidate). `View.hpp`: `DispatchItems` (scheduler or cursor) and the Sparse paths call `SparseItems`. Base and candidates run in one binary.
- Counters: `PARDIST_DUMP=<file> AstraBenchmark --benchmark_filter=...` makes `ReportWorkDistribution` capture the exact plan input (`g_captureCounts`) and dump every policy's plan (entities and ranges per item). `research/pardist/plans-W20.txt` is that dump; `analyze.py` computes the counters and the simulation, `table.py` the table above, `explore.py` / `scan.py` the parameter scans. The Python ports of (a) and factoring were checked item-for-item against the C++ plans on every probed layout.
- Simulation: list scheduling, a free worker takes the next item; item cost = 500 ns + 20 ns per range + c per entity, c in {2, 40, 200} ns; scenarios: all workers equal and starting together; worker i starting at i us; that plus 4 workers at 0.6x speed; that plus lognormal(0.25) cost noise (200 runs). Also run with 2 us per-item overhead and with random claim order.
- Sensitivity (simulation only): with 2 us per item instead of 500 ns, F+C's worst scenario at 100K rises to +0.2 to +4.5 % (largest: Skewed 1.045, Two and HeavyBody 1.035, HalfDisabled 1.031; medians stay 0.91-0.95); at 1M it stays <= 1.03. Other worker counts, synthetic one-archetype layouts (`scan.py`, `SCAN_W`): at W = 8 factoring wins from ~10K up (worst <= 1.02); at W = 32 the threshold is 65 536 and 100K gives median 0.97 with a worst +4.7 % in the scenario where 16 of 32 workers run at 0.6x. The worst-scenario numbers move by several percent with small layout changes (one more or fewer item per worker), so they bound the risk rather than predict it.
- Build: `ide\AstraBenchmark.vcxproj /p:Configuration=Dist /p:Platform=x64 /p:SolutionDir=<worktree>\` with MSBuild 18, through a local lease tool.

### Leased wall-clock timing (interleaved, 12 repetitions): inconclusive

Google Benchmark with `--benchmark_enable_random_interleaving`, 12 repetitions each, ratios of medians with bootstrap 90 % intervals: every interval spans roughly +-30 %. Two built-in controls show the noise: Sparse n = 5000 "grain" and "factor" run the identical plan and measured 1.12 and 0.29; "base+cursor" against base ranged 0.64-1.32. Nothing can be concluded from these at a 2 % gate; the in-process paired A/B below replaces them.

### Tests

- `tests/Registry/ParallelPlanResearchTest.cpp` (new): fuzzed shape invariants for the even and factoring plans (500 random layouts each, W in 1..64: coverage in walk order, 64-aligned in-chunk boundaries, non-empty dense items, size bounds, purity), factoring sizes (sum, 64-blocks, non-increasing, cap), the exact-(a) fallback below the threshold, the probed 1M layout (tail <= 2 floors), tiny totals, and the Sparse split for all three policies.
- WSL Arch, clang TSan Debug (`research/pardist/wsl_tests.sh tsan`), filter `ParallelRange*:ParallelPlan*:ParallelIteration*:*Parallel*` (81 tests): under (a) all pass; under F+C (`ASTRA_PARDIST_PLAN=2 ASTRA_PARDIST_DISPATCH=1 ASTRA_PARDIST_SPARSE=2`) 77 pass, **no ThreadSanitizer report** (the cursor path included), and 4 fail on (a)-specific expectations, as designed: `UnfilteredLargestUnitIsAtMostOneGrain` and `FilteredLargestUnitIsAtMostOneGrain` (an F+C first item exceeds (a)'s grain; with the cursor a recorded call is a lane, not an item), `WithContextReturnValueWithoutScheduler` (W = 1 gives 9 factoring items instead of 6), `StorageViewDriver.ParallelForEachWithContextSparseDrivenDispatchesItems` (expects the fixed 1024 split). Adopting F+C would rewrite those four.
- WSL Arch, clang Release, whole suite: under (a) 1421 passed (3 skipped); under F+C 1416 passed and the same 4 plus `WorkDistributionProbe.CountsEveryEntityOnce` fail, all for the same reason (the probe maps a recorded `ParallelFor` call to items; with the cursor a call is a lane). The parallel filter passes 81/81 under (a) and 77/81 under F+C (the 4 above).
- Found on the way, not fixed here: the base branch's `tests/Registry/ParallelRangeTest.cpp:844-849` (`if (...) EXPECT_TRUE(...);` without braces) fails gcc 16 with `-Werror=dangling-else`, so the Linux gcc lane of `feat/parallel-ranges` does not build. The research lanes use clang.

