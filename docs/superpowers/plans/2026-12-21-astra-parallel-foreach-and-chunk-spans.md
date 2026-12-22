# Astra Parallel Iteration by Entity Ranges, and Chunk Spans: Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** `View::ParallelForEach` and `ParallelForEachWithContext` split work into 64-entity-aligned ranges sized from the entity total and the worker count, instead of whole chunks, so that no work unit holds more than one grain. A new public `View::ForEachChunk` / `ParallelForEachChunk` hands the user contiguous component spans.

**Architecture:** Phase 1 runs on the calling thread. It decides which chunks are visited, stamps them, and builds a range plan with pure code in a new `Registry/ParallelPlan.hpp`. Phase 2 runs on the workers, which walk ranges with chunk-level work already done. The serial loops are not edited. The new range walkers reuse the existing predicates and `InvokeEntityCallbackFiltered`.

**Tech stack:** C++20 header-only. premake5 (pinned in `scripts/premake.lock`). GoogleTest. Google Benchmark. Build with `scripts/build.ps1`, test with `scripts/run-tests.ps1`. CI: Windows, Linux gcc/clang, macOS, no-RTTI, ASan+UBSan, TSan.

**Spec:** `docs/superpowers/specs/2026-12-21-astra-parallel-foreach-and-chunk-spans-design.md`. Read sections 1.4 (the invariants), 4 and 5 before Task 1. Section numbers below refer to it.

**Base:** `feat/astra-entity-32x32` @ `453fcdb`, which contains the storage-policies work. Citations are at that commit; re-read every line before editing.

**Assumed answers to the open questions (spec section 8):** each recommendation is assumed: Q1(a), Q2(a), Q3(a), Q4(d), Q5(a), Q6(a), Q7(a), Q8(a), Q9(a), Q10(b). Before starting a task, check the "Owner gates" table. If the owner chose differently, stop and re-plan that task.

**Delivery: two pull requests** (spec section 10), each with its own review gate.
- **PR A, balance fix:** Tasks 1, 2, 2b, 3, 4, 5, 6, 9A, 10A.
- **PR B, span API:** Tasks 7, 8, 9B, 10B. Branch it from `dev` after PR A is merged.

## Global constraints

- **No new component types in `AstraTest`.** The binary's ComponentID budget is nearly used up (`premake5.lua:119-130`; `tests/TestComponents.hpp:368, 391, 403`). Reuse these:

  | Use | Type |
  |---|---|
  | Table | `Astra::Test::Position`, `Velocity`, `Health`, `Timer` |
  | Enableable Table | `Hierarchy`, used as `EnA` in `tests/Registry/ViewTest.cpp:16` |
  | Tracked | `TrackedPos`; `TrackedVel` is tracked and enableable |
  | Sparse | `PosS`; `SpB`, `SpTag` and `SpE` through `tests/Registry/StorageQueryComponents.hpp` |
  | Enableable tag | `EnTag` |
  | Universal | a Table type declared with `Config::AddUniversal<Health>()` |

  The test that must not register a new type is the type list, not the test name.
- **Serial loops unchanged.** Do not edit `ForEachBody`, `ForEachImpl`, `ForEachWithOptional`, `VisitChunkTable`, `InvokeEntityCallback`, `BeginStorageChunk`, `NextStorageEntity`, `VisitChunkStorage`, `VisitChunkStorageInline`, `Archetype::ForEachBody` or `Archetype::ForEachImpl` (spec I6). Range walkers are new functions.
- **No out-of-line function may take the user's functor** (`Registry/View.hpp:2658-2671`). New per-range setup functions that are `ASTRA_NOINLINE` take only walk state.
- **Chunk-level stamps happen in phase 1 only. Per-entity marks happen in phase 2 only** (spec 4.1, 4.3).
- **A range's per-entity change scan reads only `[begin, end)`** (spec 4.3, first trap).
- **Every range boundary inside a chunk is a multiple of 64**; the last range of a chunk ends at its count.
- **CRLF line endings** in every file you touch. Check with Python (`open(p,'rb').read().count(b'\r\n')`), never with MSYS `sed -i`.
- **Shared PC.** Before any build, test suite or benchmark, read `D:\dev\web\Creasora\.claude\tools\machine-mode\machine-mode.status.json` and stay inside its `budget` (`jobs`, `workspaceRuns`, `startFreeRamMb`). If the file is missing or more than a minute old, use 1 run and 8 jobs.
- **Commits:** stage by explicit path, never `git add -A`. No push, PR or merge without the owner's go-ahead.
- **Comments and docs** state invariants in plain language and never cite tasks, reviews or ledgers.

## Commands

| What | Command (PowerShell, repo root) | Pass means |
|---|---|---|
| Build Debug | `scripts\build.ps1 Debug` | exit 0 |
| One suite | `bin\Debug-windows-x86_64\AstraTest\AstraTest.exe --gtest_filter=ParallelPlan.*` | `[  PASSED  ]`, no `FAILED` |
| Full suite | `scripts\run-tests.ps1 Debug --rng-seed 1` (also Release, Dist at the end) | exit 0 |
| Shuffle check | `scripts\run-tests.ps1 Debug --rng-seed 4242` | exit 0 |
| Benchmarks | `scripts\build.ps1 Dist`, then `bin\Dist-windows-x86_64\AstraBenchmark\AstraBenchmark.exe --benchmark_filter=<regex> --benchmark_repetitions=9 --benchmark_report_aggregates_only=true --benchmark_counters_tabular=true` | rows print; counters present |
| TSan (local, optional) | `wsl -d archlinux -- bash -lc "cd /mnt/d/dev/starworks/Astra-par && CC=clang CXX=clang++ bash scripts/build.sh Debug --sanitize=thread && TSAN_OPTIONS=halt_on_error=1:suppressions=$PWD/ci/tsan-suppressions.txt bash scripts/run-tests.sh Debug --rng-seed 1"` | exit 0. Ask the owner before any `pacman` install. |

## Review focus

1. **A chunk-level write left in phase 2.** This includes `StampColumn`, `StampVisit`, `StampSparseCoarse`, `StampChunkForYields` and `Archetype::StampMutableColumns`. Any one of them makes two workers write the same location, and the change verdict of another range then depends on timing.
2. **A per-entity change scan over the whole chunk** instead of `[begin, end)`. That is a data race with another worker's `Mut<T>` marks.
3. **Word-pointer offsets.** Every word set passed to the cursor (disabled, presence, group, change) is offset by the same `begin / 64`, and the cursor's indices get `begin` added back. A mismatch shifts the filter by 64 entities: wrong visits, not a crash, so only the parity tests catch it.
4. **`BuildChunkFilter` called twice per chunk** (phase 1 verdict, phase 2 words) must give the same answer. Phase 2 asserts it in Debug. Reset the `ChunkFilter` counters before each call.
5. **Serial row regressions** (`Iterate*`, `RangeFor*`, `BM_Storage_*`) from any accidental edit of a serial loop or a new `if` on its path, and `BM_GetComponent` / `BM_GetMultipleComponents` / `BM_Storage_RandomGet_*` from the relaxed Registry stamp.
6. **Registry write calls from a body.** Non-const `GetComponent<T>`, `Modified<T>` and `SetIfNeq` on the visited entity must stamp shared slots with relaxed atomics (Task 2b). Any new Registry write path that stamps a column, a page version or a coarse version with a plain store is a race under ranges.

## Task order and what can run at the same time

| PR | Task | Needs | Can run with | Implementer | Review |
|---|---|---|---|---|---|
| A | 1 Work-distribution probe and baseline | none | 2, 2b | any | standard |
| A | 2 Pure range planner | none | 1, 2b | any | standard |
| A | 2b Registry write calls stamp shared slots with relaxed atomics | owner gate G3 | 1, 2 | **senior** | opus |
| A | 3 Range walk for unfiltered Table views and the parallel Debug guard | 1, 2, 2b | none | **senior** | **opus + TSan** |
| A | 4 Range walk for filtered Table views (enableable, change filters) | 3 | none (same file) | **senior** | **opus + TSan** |
| A | 5 Range walk for storage-path views; retire the chunk-list code | 4 | none (same file) | **senior** | **opus + TSan** |
| A | 6 Contract docs and stale comments | 5 | 9A | any | standard |
| A | 9A Balance benchmark rows and gate-script parameter | 5 | 6 | any | standard |
| A | 10A Verification and review gate for PR A | 1-6, 9A | none | controller | **owner** |
| B | 7 `ForEachChunk` (serial) | PR A merged, owner gate G2 | none | **senior** | opus |
| B | 8 `ParallelForEachChunk` | 7 | none | **senior** | **opus + TSan** |
| B | 9B Span benchmark rows | 8 | none | any | standard |
| B | 10B Verification and review gate for PR B | 7, 8, 9B | none | controller | **owner** |

Tasks 3, 4, 5, 7 and 8 all edit `include/Astra/Registry/View.hpp`, so they run one after another. Task 2b edits `Archetype/ArchetypeChunkPool.hpp`, `Archetype/ArchetypeManager.hpp` and `Registry/Registry.hpp` only, so it does not collide with Tasks 1 and 2. No task needs a security review: nothing here parses untrusted input or crosses a trust boundary. The risk is concurrency, which the opus review and the TSan lane cover.

## Owner gates (steps only the owner can do)

| Gate | Before | What the owner decides or does |
|---|---|---|
| G1 | Task 3 | Q6 (grain policy) and Q9 (keep the Sparse-driven split). |
| G2 | Task 7 | Q1-Q5: the chunk-span API shape and its rules. Q4 is one-way: it fixes `ForEachChunk`'s return type. Q7, Q8. |
| G3 | Task 2b | Q10 (Registry write calls inside parallel bodies: relaxed stamps, or document as owner-thread only). Under Q10(a), Task 2b is dropped and Task 6 documents the calls as owner-thread only. |
| G4 | Tasks 9A, 9B | A quiet benchmark window for the timing runs and the S4 gate (spec 6.4). Claude-session runs land on E-cores. |
| G5 | Tasks 10A, 10B | Permission to push each branch so CI runs the TSan and ASan lanes, or to run TSan in `wsl -d archlinux`; then the merge of each PR. |

---

### Task 1: Work-distribution probe and baseline

**Goal:** a deterministic measure of how `ParallelForEach` cuts its work, usable on today's code and after the change, plus baseline numbers.

**Files:**
- Create: `tests/Support/WorkDistribution.hpp`
- Create: `tests/Registry/WorkDistributionProbeTest.cpp`
- Modify: `benchmark/Benchmark.cpp`. The six `BM_ParallelIterate*` functions (`:647-835`) get their population moved into a lambda, and get the counters below.

**Interfaces (provides):**

```cpp
namespace Astra::Testing
{
    struct RecordedCall { size_t begin; size_t end; uint32_t worker; };

    // Wraps `inner`, or with no inner runs every sub-range inline on the calling thread:
    // [0,count) is cut into consecutive [k*minBatch, (k+1)*minBatch) pieces (minBatch 0 => 1),
    // run in order with worker id k % workers. Records every fn call. WorkerCount() returns
    // inner->WorkerCount() when wrapping, else `workers`. Thread-safe recording (mutex).
    class RecordingScheduler final : public IWorkScheduler
    {
    public:
        explicit RecordingScheduler(uint32_t workers, std::shared_ptr<IWorkScheduler> inner = nullptr);
        void ParallelFor(size_t count, size_t minBatch,
                         Mosaic::FunctionRef<void(size_t, size_t, uint32_t)> fn) override;
        uint32_t WorkerCount() const noexcept override;
        std::vector<RecordedCall> TakeCalls();      // returns and clears
        size_t DispatchCount() const;               // ParallelFor calls with count > 0
    };

    struct WorkDistribution
    {
        size_t total = 0;                 // entities visited
        size_t units = 0;                 // ParallelFor sub-range calls (1 when the walk ran inline)
        size_t maxUnit = 0;               // entities in the largest unit
        double maxShare = 0.0;            // maxUnit / total
        double maxOverMean = 0.0;         // maxUnit / (total / units)
        std::vector<size_t> unitEntities; // per recorded call, in call order
        std::vector<size_t> itemEntities; // per flat work item (factory index)
        bool overflow = false;            // an item index reached maxItems; the numbers are incomplete
    };

    // Runs view.ParallelForEachWithContext(since, factory, body) once. The factory returns a
    // pointer to the item's counter; the body increments it. Unit totals are the sums of the
    // items in each recorded call. An item index >= maxItems is not counted and sets
    // `overflow` (the caller checks it). No gtest macro here: the benchmark binary includes
    // this header and does not link gtest.
    template<typename ViewT>
    WorkDistribution MeasureWorkDistribution(ViewT& view, RecordingScheduler& sched,
                                             Astra::Tick since = 0, size_t maxItems = 1u << 16);
}
```

The body is a generic lambda `[](Astra::Entity, auto&&... args)`. It increments the one argument whose decayed type is `std::atomic<uint32_t>*`, which is the sub-context; component arguments, including `Mut<T>`, are never that type.

- [ ] **Step 1: Write the probe tests first** (`tests/Registry/WorkDistributionProbeTest.cpp`). They fail to compile until the header exists.
  - `WorkDistributionProbe.InlineSchedulerCutsByMinBatchInOrder`:
    - `RecordingScheduler s(4)`; call `s.ParallelFor(10, 3, fn)` with an `fn` that records.
    - Expect calls `{0,3,0} {3,6,1} {6,9,2} {9,10,3}`, `WorkerCount() == 4`, `DispatchCount() == 1`.
  - `WorkDistributionProbe.WrapsAnInnerPoolAndCoversTheRangeOnce`:
    - `RecordingScheduler s(0, std::make_shared<TestWorkerPool>(3))`, `ParallelFor(1000, 7, ...)`.
    - Expect the recorded ranges to be disjoint and to cover `[0,1000)` exactly once, and `WorkerCount() == 4`.
  - `WorkDistributionProbe.CountsEveryEntityOnce`:
    - `Registry` with `cfg.workScheduler = rec` (an inline `RecordingScheduler`, 8 workers); create 20 000 `Position` entities one at a time with `CreateEntity<Position>()`.
    - Run `MeasureWorkDistribution(view, *rec)` on `CreateView<Position>()`.
    - Expect `overflow == false`, `total == 20000`, the sum of `unitEntities` equal to `total`, the sum of `itemEntities` equal to `total`, and `units == unitEntities.size()`.
  - `WorkDistributionProbe.FlagsItemOverflow`: the same population with `maxItems = 1`. Expect `overflow == true` and no crash.
  - `WorkDistributionProbe.ReportsBaseline`: for 10K and 100K `Position`, and 10K `Position+Velocity`, each created one at a time, print `units`, `maxShare` and `maxOverMean` with `RecordProperty` and `std::cout`. It asserts only `total == N`, so it passes before and after Task 3. Its printout is the baseline evidence.
- [ ] **Step 2: Run them; they fail** (the header is missing). Build Debug. Expected: a compile error naming `WorkDistribution.hpp`.
- [ ] **Step 3: Write `tests/Support/WorkDistribution.hpp`** to the interface above. Mirror `tests/Support/TestWorkerPool.hpp` for the includes and namespace. It includes no gtest header and uses no gtest macro: `AstraBenchmark` includes it and links only `GoogleBenchmark` (`premake5.lua:270-300`).
- [ ] **Step 4: Run** `AstraTest.exe --gtest_filter=WorkDistributionProbe.*`. Expected: 5 pass. Record the baseline lines in the commit message body. The model in spec section 1.2 predicts that at 100K `Position` the largest unit holds about 70 %; the test type is 12 B, not the benchmark's 16 B, so the measured number differs. Record it as measured.
- [ ] **Step 5: Benchmark counters.**
  - Add `#include <Support/WorkDistribution.hpp>` to `benchmark/Benchmark.cpp`.
  - Add a helper `ReportWorkDistribution(state, populate, makeView)`. It builds a second `Registry` whose scheduler is an inline `RecordingScheduler(BenchPool()->WorkerCount())`, populates it with the same lambda, measures once, and sets `state.counters["units"]`, `["max_share"]` and `["max_over_mean"]`. On `overflow` it calls `state.SkipWithError("work-distribution probe overflowed maxItems; raise maxItems")`.
  - **Run-once guard.** Google Benchmark calls a benchmark function several times (iteration estimate, then each repetition). Cache the result in a function-local `static std::map<std::pair<std::string, int64_t>, WorkDistribution>` keyed by `state.name()` and `state.range(0)`; fill the second registry and measure only on a cache miss, then set the counters from the cache on every call.
  - Call it before the timed loop in each `BM_ParallelIterate*`. The timed loop and its registry are unchanged.
- [ ] **Step 6: Verify the benchmark builds and runs.** Build Dist, then `AstraBenchmark.exe --benchmark_filter=BM_ParallelIterateSingleComponent/100000 --benchmark_min_time=0.01s`. Expected: one row with the three counters, `max_share` well above 0.25. Timing is not judged here.
- [ ] **Step 7: Full Debug suite**, `scripts\run-tests.ps1 Debug --rng-seed 1`. Expected: exit 0.
- [ ] **Step 8: Commit** `tests/Support/WorkDistribution.hpp`, `tests/Registry/WorkDistributionProbeTest.cpp` and `benchmark/Benchmark.cpp`. Message: `test: work-distribution probe for parallel iteration (recording scheduler, per-unit entity counts) + baseline counters on the ParallelIterate rows`.

**Traps:**
- `TestWorkerPool` inlines when `count <= minBatch` (`tests/Support/TestWorkerPool.hpp:54-61`). The recording wrapper must record the one call it sees either way.
- Below today's thresholds, `ParallelForEachWithContext` never calls the scheduler. The probe then reports `units = 1`.

---

### Task 2: Pure range planner

**Goal:** the grain, split and group rules of spec 4.2 as pure functions, fully unit-tested, not yet used.

**Files:**
- Create: `include/Astra/Registry/ParallelPlan.hpp` (included by `View.hpp` in Task 3)
- Create: `tests/Registry/ParallelPlanTest.cpp`

**Interfaces (provides):**

```cpp
namespace Astra::Detail
{
    inline constexpr size_t kParallelAlign          = 64;
    inline constexpr size_t kParallelItemsPerWorker = 4;
    inline constexpr size_t kParallelMinGrain       = 256;
    inline constexpr size_t kParallelMaxGrain       = 16384;
    inline constexpr size_t kParallelMinEntities    = 1024;   // below: run serially

    struct ParallelRange { uint32_t chunkSlot; uint32_t begin; uint32_t end; };

    struct ParallelRangePlan
    {
        size_t grain = 0;
        size_t totalEntities = 0;
        std::vector<ParallelRange> ranges;     // walk order
        std::vector<uint32_t> itemStarts;      // item k = ranges[itemStarts[k], itemStarts[k+1]); size = items + 1, or empty
        ASTRA_NODISCARD size_t ItemCount() const noexcept { return itemStarts.empty() ? 0 : itemStarts.size() - 1; }
        void Clear() noexcept;
    };

    // clamp(roundUp(ceil(total / (workers * 4)), 64), 256, 16384); workers 0 is treated as 1.
    ASTRA_NODISCARD size_t ParallelGrain(size_t totalEntities, uint32_t workers) noexcept;

    // Builds the plan from per-chunk visited slot counts (index = chunkSlot; 0 = skipped).
    void BuildParallelRangePlan(std::span<const uint32_t> chunkCounts, uint32_t workers, ParallelRangePlan& out);
}
```

Rules, from spec 4.2:
- `n <= grain` gives one range `[0,n)`.
- Otherwise `p = ceil(n / grain)` and `step = roundUp(ceil(n / p), 64)`, giving ranges `[k*step, min(n, (k+1)*step))` for `k*step < n`.
- Grouping walks the ranges in order and closes the current item before adding a range that would push it above `grain`. An empty item is never closed.

- [ ] **Step 1: Write the tests first** (`tests/Registry/ParallelPlanTest.cpp`). The expected values come from the reference model in the spec.
  - `ParallelPlan.GrainFormula`: `ParallelGrain(100000, 16) == 1600`, `(100000, 8) == 3136`, `(100000, 4) == 6272`, `(10000, 16) == 256`, `(1000000, 16) == 15680`, `(1000000, 4) == 16384`, `(2000, 8) == 256`, `(5000, 4) == 320`, `(0, 4) == 256`, `(5000, 0) == ParallelGrain(5000, 1)`.
  - `ParallelPlan.SplitsAHugeChunkAt64AlignedSteps`: counts `{32767}`, 16 workers. The grain is 512: `ceil(32767 / 64) = 512`, already a multiple of 64 and inside `[256, 16384]`. Expect:
    - 64 ranges, each of 512 entities except the last, which holds 511;
    - every `begin % 64 == 0`;
    - the ranges contiguous from 0 to 32767;
    - 64 items, since no two ranges fit in one grain.
  - `ParallelPlan.HundredKPositionLayout`: counts `{255,255,255,381,572,858,1287,1930,2895,4343,6514,9771,14657,21985,32767,1275}`. Expect:

    | workers | grain | ranges | items | largest item | max / mean |
    |---|---|---|---|---|---|
    | 16 | 1600 | 72 | 68 | 1600 | <= 1.09 |
    | 8 | 3136 | 43 | 38 | 3008 | |
    | 4 | 6272 | 28 | 21 | 5793 | |

    Item sums total 100000.
  - `ParallelPlan.GroupsTinyChunks`: counts `{100,100,100}`, 8 workers. Expect grain 256, 3 ranges, items `{200, 100}`.
  - `ParallelPlan.SkipsZeroCounts`: counts `{0, 500, 0, 300}`, 2 workers. No range has `chunkSlot` 0 or 2, and the sum is 800.
  - `ParallelPlan.EmptyInputHasNoItems`: counts `{}` and `{0,0}`. Expect `ItemCount() == 0` and `ranges.empty()`.
  - `ParallelPlan.ItemNeverExceedsGrain`: a seeded sweep over 200 random layouts (`std::mt19937(7)`, 1-40 chunks, counts 0-40000, workers 1-32). Every item total is `<= grain`, every range is inside its chunk, coverage is exact, and boundaries inside a chunk are 64-aligned.
- [ ] **Step 2: Run them; they fail** (missing header). Build Debug. Expected: a compile error.
- [ ] **Step 3: Implement `ParallelPlan.hpp`.** Header-only, `inline` functions, `#pragma once`, includes `<span>`, `<vector>`, `<cstdint>` and `../Core/Base.hpp`. Add a file comment stating the three invariants: items at most one grain, 64-aligned in-chunk boundaries, ranges in walk order.
- [ ] **Step 4: Run** `AstraTest.exe --gtest_filter=ParallelPlan.*`. Expected: 7 pass.
- [ ] **Step 5: Full Debug suite.** Expected: exit 0.
- [ ] **Step 6: Commit** both files. Message: `feat(view): pure range planner for parallel iteration (grain from total and workers, 64-aligned chunk splits, grouped small ranges)`.

**Traps:**
- The worked numbers above assume `ParallelGrain(total)` sees the **sum of visited counts**, not archetype totals.
- Use `uint32_t` for range fields, and keep the arithmetic in `size_t` before narrowing.

---

### Task 2b: Registry write calls stamp shared slots with relaxed atomics

**Owner gate G3 first.** **Senior implementer.** **Opus review.** It can run at the same time as Tasks 1 and 2, and must be in the branch before Task 3.

**Goal:** a parallel body may call non-const `Registry::GetComponent<T>(e)`, `Modified<T>(e)` and `SetIfNeq` on the entity it is visiting, even when another worker walks a different range of the same chunk (spec 4.7, Q10 b).

**Files:**
- Modify: `include/Astra/Archetype/ArchetypeChunkPool.hpp`: a new `StampColumnRelaxed(int column, Tick tick)` beside `StampColumn` (`:855-862`), calling `StoreTickRelaxed` (`Core/Tick.hpp:42-45`) with no check-before-store. `StampColumn` itself is not changed.
- Modify: `include/Astra/Archetype/ArchetypeManager.hpp`: the `Par = false` arm of the stamp in `GetComponentMutWithID` (`:650`) and the stamp in `MarkWritten` (`:669`) call `StampColumnRelaxed`. The `Par = true` arm keeps `StampColumn<true>`.
- Modify: `include/Astra/Registry/Registry.hpp`: `IsChanged` / `IsAdded` read `GetColumnVersion<true>` (`:808, 828`); `MarkStoreWritten` (`:2449-2470`) calls `UniversalColumn::MarkWritten<true>` and `Detail::StampSparseWrite<true>`.
- Create: `tests/Registry/ParallelRegistryWriteTest.cpp`

**Steps:**
- [ ] **Step 1: Write the tests first.**
  - `ParallelRegistryWrite.GetComponentStampsTheColumn`: serial, one `Position` entity; `t = reg.AdvanceTick()`; `reg.GetComponent<Position>(e)->x = 1`. Expect `reg.IsChanged<Position>(e, t - 1)`. It passes before and after: it pins behaviour.
  - `ParallelRegistryWrite.ModifiedFromWorkersOnOneChunkIsRaceFree` (TSan target): `TestWorkerPool(4)`; 4 096 `Position` entities created one at a time; collect them in a vector; `pool->ParallelFor(4096, 64, ...)` over that vector, calling `reg.GetComponent<Position>(e)->x = 1` and `reg.Modified<Position>(e)`. Several workers hit the same chunks, since 64-entity batches are much smaller than the large chunks. Expect every value 1 and `IsChanged` true. Under TSan this reports a race before Step 2 and none after.
  - `ParallelRegistryWrite.UniversalAndSparseFromWorkersAreRaceFree` (TSan target): the same with a Universal `Health` (`Config::AddUniversal<Health>()`) and a Sparse `PosS` on every entity.
- [ ] **Step 2: Implement** the edits under Files.
- [ ] **Step 3: Run** `AstraTest.exe --gtest_filter=ParallelRegistryWrite.*:ChangeDetection*:Storage*`. Expected: pass. Then the full Debug suite: exit 0.
- [ ] **Step 4: Benchmark smoke** (timing is judged only in gate G4): build Dist, `AstraBenchmark.exe --benchmark_filter="BM_GetComponent|BM_GetMultipleComponents|BM_Storage_RandomGet_" --benchmark_min_time=0.05s`. Expected: the rows run.
- [ ] **Step 5: Commit** the four files. Message: `fix(registry): Registry write calls stamp shared tick slots with relaxed atomics, so a parallel body may write its visited entity while another worker walks the same chunk`.

**Traps:**
- Do not change `StampColumn<false>`: the serial view loops use it (spec I6).
- No check-before-store here: `GetComponent` is a hot single-entity path, and a load-compare-store costs more than a plain store. The view walks keep their own check-before-store (`StampTickShared`).
- `SetEnabled` is not made safe: it updates the chunk's `disabledCount`. It stays owner-thread only.

---

### Task 3: Range walk for unfiltered Table views, and the parallel Debug guard

**Owner gate G1 first.** **Senior implementer.** **Opus review and TSan before merge.**

**Goal:** views with no chunk filter (`!HasChunkFilter`) and no Universal member in this registry (`!m_anyUniversal`) dispatch through the range plan. Every other view keeps today's chunk-list dispatch until Tasks 4 and 5. Both parallel entry points get the Debug structural guard.

**Files:**
- Modify: `include/Astra/Registry/View.hpp`:
  - `#include "ParallelPlan.hpp"`;
  - `ParallelForEachSince` (`:241-319`) and `ParallelForEachWithContext(Tick, ...)` (`:386-479`);
  - new private members next to `ParallelForEachChunkImpl` (`:1183`).
- Modify: `include/Astra/Archetype/Archetype.hpp`: a new `ForEachRange` beside `ForEachChunkStamped` (`:866-867`) and a new private `ForEachRangeImpl` beside `ForEachImpl` (`:2114-2125`).
- Create: `tests/Registry/ParallelRangeTest.cpp`

**Interfaces:**
- Provides (`Archetype`):

  ```cpp
  // Unstamped walk of slots [begin, end) of one chunk; end is clamped to the chunk's count.
  template<Component... Components, std::invocable<Entity, Components&...> Func>
  ASTRA_FORCEINLINE void ForEachRange(size_t chunkIndex, size_t begin, size_t end, Func&& func);
  ```

- Provides (`View`, private):

  ```cpp
  struct ParallelChunkRef { Archetype* archetype; uint32_t chunkIndex; };
  struct ParallelWork { std::vector<ParallelChunkRef> chunks; std::vector<uint32_t> counts; Detail::ParallelRangePlan plan; };
  // The one per-chunk visit decision: skip empty chunks and every whole-chunk reject, and stamp a visited
  // chunk exactly as the serial walk would. True when the chunk is visited. `scratch` is used only on the
  // storage path (Task 5). Task 3 writes the unfiltered branch; Tasks 4 and 5 add the others; Task 7 reuses it.
  template<size_t NOpt>
  bool ChunkVerdictAndStamp(Archetype* archetype, ArchetypeChunk* chunk, const std::array<bool, NOpt>& hasOptional,
                            Tick now, Tick since, ChunkFilter& scratch);
  // Phase 1 (calling thread): ChunkVerdictAndStamp per chunk + plan. Archetypes in m_archetypes order, chunks ascending.
  void PlanParallelWork(Tick now, Tick since, uint32_t workers, ParallelWork& out);
  // Phase 2: one item's ranges, chunk-level stamps already applied.
  template<bool Par, typename Func> void RunParallelItem(const ParallelWork& work, size_t item, Func& func, Tick now, Tick since);
  ```

- Uses: `Detail::BuildParallelRangePlan` (Task 2), `StampChunkForYields` (`:1008`), `InvokeEntityCallbackFiltered` (`:1452`), `ResolveTrackedTicks`, and `MakeEntityOptionalAdapter`.

**Steps:**

- [ ] **Step 1: Write the failing tests** in `tests/Registry/ParallelRangeTest.cpp`. Use the Task 1 probe.

  Helper (file-local): `MakeOneByOne<Ts...>(Registry&, n)` creates `n` entities with `CreateEntity<Ts...>()` one at a time. That gives the geometric chunk ramp; batch creation may size chunks differently.

  - `ParallelRange.UnfilteredLargestUnitIsAtMostOneGrain`:
    - Parameters: W in {4, 8, 16} x N in {10 000, 100 000}.
    - An inline `RecordingScheduler(W)` as the registry scheduler, `Position` one at a time.
    - `d = MeasureWorkDistribution(view, *rec)`.
    - Expect `d.maxUnit <= Detail::ParallelGrain(N, W)`, `d.maxOverMean <= 2.25`, `d.units >= 2 * W`, and `d.total == N`.
    - Why these bounds hold: every item is at most one grain; two consecutive items always sum to more than one grain (otherwise they would have been grouped), so the mean is above about half a grain; and `N >= 512 * W` for every pair above, so there are at least `2W` items.
    - **Red today:** `maxUnit` is several chunks.
  - `ParallelRange.UnfilteredWithOptionalAndTrackedYieldVisitsEachEntityOnce`:
    - Inline W = 8; 30 000 `TrackedPos` (one at a time), with `Velocity` added on every 3rd.
    - `CreateView<TrackedPos, Astra::Optional<Velocity>>().ParallelForEach(...)`: count visits per entity in a `std::vector<uint8_t>` indexed by creation order (look up via a map from `Entity` to index); write through the `Mut`.
    - Expect every count to be 1, and `IsChanged<TrackedPos>(e, t0)` true for all entities, where `t0 = reg.AdvanceTick()` before the walk, then use `t0 - 1` as the `since`, exactly like `tests/Registry/ParallelIterationTest.cpp:108-128`.
  - `ParallelRange.WithContextItemIndicesAreDenseAndOrderedByWalk`:
    - Inline W = 8, 50 000 `Position` one at a time.
    - The factory records `w`; the body records `(w, entity)` into a mutex-guarded vector.
    - Expect: the returned `n == items.size()`, the indices are exactly `0..n-1`, and sorting the records by `w` (stable) reproduces the serial `ForEach` entity order.
    - **Red today** only in its `n` relation to the grain: also assert `n >= 2 * 8`.
  - `ParallelRange.ParallelForEachTripsTheGuardOnAStructuralChange`:
    - Inline W = 4, 5 000 `Position`, plus one bystander `CreateEntity<Velocity>()`.
    - With `ScopedAssertHandler` capturing (copy `CaptureAndContinue` from `tests/Registry/IterationSafetyTest.cpp:229-236`), the body does `reg.AddComponent(bystander, PosS{})` once (guard flag).
    - Debug only (`#ifdef ASTRA_BUILD_DEBUG`): expect `cap.count >= 1` and a message containing `"ParallelForEach"`.
    - **Red today:** the dispatch path has no guard.
  - `ParallelRange.RealPoolUnfilteredTrackedWritesAreRaceFree`:
    - `TestWorkerPool` (real threads), 100 000 `TrackedPos`; `ParallelForEach` writes `p.x = 1`.
    - Expect all values 1 and all `IsChanged` true.
    - This is the TSan target; it passes today too.
  - `ParallelRange.SmallViewRunsSeriallyWithoutDispatch`: 1 000 `Position`, inline W = 8. Expect `rec->DispatchCount() == 0` after `ParallelForEach`, and all visited.
  - `ParallelRange.OneWorkerSchedulerDoesNotDispatch`: 50 000 `Position`, inline `RecordingScheduler(1)` as the registry scheduler. Expect `DispatchCount() == 0` after both `ParallelForEach` and `ParallelForEachWithContext`, and every entity visited once.
  - `ParallelRange.WithContextReturnValueWithoutScheduler`: 50 000 `Position`, **no** scheduler. `n = ParallelForEachWithContext(0, factory, body)`. Expect the factory indices seen to be exactly `0..n-1` in increasing order, `n` equal to `ItemCount()` of `Detail::BuildParallelRangePlan` run with 1 worker on the archetype's chunk counts (computed in the test from `GetChunks()`), and every entity visited once. This is the count `SystemContext::ParallelForEach` adds to its band base (`System/SystemContext.hpp:190-202`).
  - `ParallelRange.BodyMayGetComponentOnItsEntity` (TSan target): `TestWorkerPool`, 100 000 `Position`; `ParallelForEach` on `<const Position>` whose body calls `reg.GetComponent<Position>(e)->x = 2`. Expect every value 2 and `IsChanged<Position>` true for all. It relies on Task 2b.
- [ ] **Step 2: Run them.** `AstraTest.exe --gtest_filter=ParallelRange.*`. Expected: `UnfilteredLargestUnitIsAtMostOneGrain`, `WithContextItemIndicesAreDenseAndOrderedByWalk` (the `n >= 16` part) and the guard test (Debug) fail; the others pass.
- [ ] **Step 3: `Archetype::ForEachRange`.** Clamp `end` to `GetCount()`; return if `begin >= end` or the chunk index is out of range. Loop `i` from `begin` to `end` exactly like `ForEachImpl` (`:2114-2125`), using `GetComponentValue`. No stamp, no prefetch.
- [ ] **Step 4: `ChunkVerdictAndStamp` and `PlanParallelWork` for the unfiltered case.**
  - `ChunkVerdictAndStamp`: return false when `count == 0`; otherwise `StampChunkForYields(chunk, cm, hasOptional, now, ...)` (a no-op for all-const views) and return true. Write only the `if constexpr (!HasChunkFilter)` branch now. Put `static_assert(!HasChunkFilter, "...filled in by the filtered range walk")` in its `else` branch: in this task the function is only called from the `!HasChunkFilter` dispatch branch, so the assert never fires; Task 4 replaces it.
  - `PlanParallelWork`: clear `out`; one `ChunkFilter scratch` for the call; for each archetype compute `hasOptional` once; for each chunk, when `ChunkVerdictAndStamp(...)` is true, push `{archetype, i}` and its count; then call `Detail::BuildParallelRangePlan(counts, workers, out.plan)`.
- [ ] **Step 5: `RunParallelItem` for the unfiltered case.** For each range of the item:
  - re-read `chunks[chunkIndex]`, skip it if out of range, clamp `end` to `GetCount()`;
  - with no optionals and `!HasTrackedYield`: `archetype->ForEachRange<Required...>(chunkIndex, begin, end, func)`;
  - otherwise: build `requiredPtrs`, `optionalPtrs` and `ResolveTrackedTicks` exactly as `ParallelForEachChunkWithOptional` does (`:1225-1270`), **without** `StampChunkForYields`, then call `InvokeEntityCallbackFiltered<true>(entities, reqPtrs, optPtrs, begin, end, chunk, cm, func, ...)`.
- [ ] **Step 6: Dispatch.** In both entry points, after the Sparse-driver branch and `quickCount`:

  ```cpp
  if constexpr (!HasChunkFilter)
  {
      if (!m_anyUniversal)
      {
          // serial when: no scheduler, WorkerCount()==1, quickCount < kParallelMinEntities  -> ForEachSince (ParallelForEach)
          //                                                                                 or inline items (WithContext, see below)
          // else: PlanParallelWork(now, since, W, work); items < 2 -> walk items inline; else
          // m_scheduler->ParallelFor(items, 1, [&](b, e, w){ for (i in [b,e)) RunParallelItem<true>(work, i, adapted, now, since); });
      }
  }
  ```

  - `ParallelForEachWithContext` keeps its contract: it always builds the plan (W = `WorkerCount()` or 1 without a scheduler), walks the items inline in order when it does not dispatch, and returns `ItemCount()` on both paths. Its `runItem(w)` builds `sub = factory(w)` once per item and wraps `body` exactly as `runChunk` does today (`:443-452`).
  - Because the plan is built first, the inline path now decides and stamps every chunk before any body runs (spec 4.4). Say so in `ParallelForEachWithContext`'s comment.
  - `now` is read once (`m_archetypeManager->CurrentTick()`) before phase 1.
  - `ParallelWork` is a local.
- [ ] **Step 7: Debug guard.**
  - Rename the bodies to `ParallelForEachSinceImpl` / `ParallelForEachWithContextImpl`.
  - In the public functions, after `EnsureArchetypes()` and `ResolveStores()`, capture `m_structuralChangeCounter` and `GetSparseStructuralCounter()` under `#ifdef ASTRA_BUILD_DEBUG`, call the impl, then `ASTRA_ASSERT` that both are unchanged. Message: `"Structural mutation (create/destroy entity, add/remove component) detected during View::ParallelForEach. A parallel body must not change structure: record the change into sub.Commands() or a CommandBuffer and apply it after the walk."`
  - The serial fallback inside the impl still has its own guard; a double report is acceptable.
- [ ] **Step 8: Run** `ParallelRange.*`. Expected: all 9 pass.
- [ ] **Step 9: Run the neighbours.** `AstraTest.exe --gtest_filter=ParallelIteration.*:SystemContext.*:ChangeDetection*:View*:StorageViewDriver.*:StorageParity*:RegistryLoadConfig*`. Expected: all pass.
- [ ] **Step 10: Full Debug and Release suites, both seeds** (`1`, `4242`). Expected: exit 0.
- [ ] **Step 11: Commit** `View.hpp`, `Archetype.hpp` and `tests/Registry/ParallelRangeTest.cpp`. Message: `feat(view): ParallelForEach walks 64-aligned entity ranges for unfiltered Table views (chunk verdict + stamp on the caller, items of at most one grain) + Debug structural guard on parallel dispatch`.

**Traps:**
- `ForEachChunkStamped` stamped inside the worker. The range path must not call it.
- The single-call `ParallelForEach` fallback (`quickCount < kParallelMinEntities`) must go to `ForEachSince` **before** phase 1; otherwise chunks are stamped twice. That is harmless but wasted work, and it would hide a verdict bug.
- `InvokeEntityCallbackFiltered` needs `chunk` and `cm` arguments even when they are unused.
- Today's `MIN_*` constants stay until Task 5, because the not-yet-migrated paths still use them.

---

### Task 4: Range walk for filtered Table views (enableable and change filters)

**Senior implementer. Opus review and TSan before merge.**

**Goal:** views with `HasChunkFilter && !HasSparseArg` and `!m_anyUniversal` (enableable required or optional, `Changed<T>`/`Added<T>`, tracked or untracked) dispatch through the range plan.

**Files:**
- Modify: `include/Astra/Registry/View.hpp`:
  - `PlanParallelWork` gains the filtered verdict;
  - new `AnyRequiredFullyDisabled` and `VisitRangeTable`;
  - the dispatch condition is widened.
- Modify: `tests/Registry/ParallelRangeTest.cpp`.

**Interfaces:**
- Provides:

  ```cpp
  // true when some required enableable column (IncludeDisabled excluded) is disabled for every entity of the chunk
  ASTRA_FORCEINLINE bool AnyRequiredFullyDisabled(ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm, size_t count) const;
  // Phase-2 filtered walk of [lo, hi): no chunk reject, no chunk stamp.
  template<typename Func, size_t... ReqIs, size_t... OptIs>
  ASTRA_FORCEINLINE void VisitRangeTable(Archetype*, ArchetypeChunk*, size_t lo, size_t hi, Func& func, Tick now, Tick since,
                                         std::index_sequence<ReqIs...>, std::index_sequence<OptIs...>);
  ```

- Uses: `ChangeChunkPasses` (`:1493`), `ResolveRequiredFilter`'s word collection (`:1395-1418`), `BuildExcluded` and `ExcludeNotNewer` (`:1505-1527`, called on a sub-range, see Step 4), `Detail::ForEachEnabledRun` (`Registry/EnabledRuns.hpp:171-176`), and `InvokeEntityCallbackFiltered`.

**Steps:**

- [ ] **Step 1: Write the parity harness and failing tests.**
  - Harness, file-local in `ParallelRangeTest.cpp`:

    ```cpp
    // Builds two registries with the same Config (plus, for B, an inline RecordingScheduler(workers)).
    // populate(Registry&) -> Astra::Tick fills one and returns the `since` tick for the walk; it ends with
    // AdvanceTick(), so the walk's stamps are newer than anything populate wrote.
    // serial(Registry&, Tick since, std::vector<Entity>& visited) and parallel(...) run the walk
    // (the parallel one collects under a mutex). Then it compares:
    //   - the sorted visited lists (equal, no duplicates);
    //   - for every archetype, chunk and column: GetColumnVersion(col);
    //   - for every entity and every probed type T in Ts: IsChanged<T>(e, walkTick - 1) and
    //     IsAdded<T>(e, walkTick - 1), where walkTick is CurrentTick() at the walk. That covers
    //     tracked ticks, Sparse coarse versions and Universal page versions through the public API.
    template<typename... Ts, typename Populate, typename Serial, typename Parallel>
    void ExpectSerialParallelParity(Populate populate, Serial serial, Parallel parallel, uint32_t workers,
                                    const Astra::Registry::Config& base = {});
    ```

    The parallel registry uses an inline `RecordingScheduler(workers)`, and the harness asserts `DispatchCount() >= 1`, so it really dispatched. Entities are matched by creation index: both registries create in the same order, so the handles are equal.
  - Shapes, each a `TEST(ParallelRangeParity, ...)` at 20 000 entities created one at a time, with `AdvanceTick()` between populate and walk:
    1. `EnabledRequiredHalfDisabled`: `<Position, Hierarchy>`, every other entity `SetEnabled<Hierarchy>(e, false)`, and every entity of chunks 0 and 3 disabled, so those two chunks are rejected whole (find their entities through `GetChunks()[i]->GetEntities()`).
    2. `IncludeDisabled`: `<Position, Astra::IncludeDisabled<Hierarchy>>`, the same population.
    3. `EnabledOptional`: `<Position, Astra::Optional<Hierarchy>>`.
    4. `ChangedUntracked`: `<const Velocity, Position, Astra::Changed<Velocity>>`. Before the walk, write `Velocity` through `Registry::Modified<Velocity>` on the entities of two chunks only; run `.Since(t)` on both.
    5. `ChangedTrackedWritingSameType`: `<TrackedPos, Astra::Changed<TrackedPos>>`. Before the walk, mark 10 % of entities with `Modified<TrackedPos>`. The body writes through `Mut`, which is the race shape of spec 4.3's first trap.
    6. `AddedTracked`: `<const TrackedPos, Astra::Added<TrackedPos>>`, with half the entities created after `t`.
    7. `EnabledTrackedUnion`: `<TrackedVel, Astra::Changed<TrackedVel>>`, with every 3rd disabled and every 5th modified.
  - `ParallelRange.FilteredLargestUnitIsAtMostOneGrain`: shape 1 at 100 000 with W = 8. Measure with the probe (since = 0) and expect `maxUnit <= ParallelGrain(visitedSlots, 8)`, where `visitedSlots` is the sum of the counts of chunks not fully disabled. **Red today.**
  - `ParallelRange.RejectedChunksAreNotDispatched`: shape 4, with the writes made only on the two largest chunks of the `<Position, Velocity>` archetype (their sum is above 1024, so the walk dispatches). Expect the probe's `total` to equal the entities of those 2 chunks, every recorded unit to hold at least one visited entity, and `units <= 2 * ceil(total / grain) + 1`. **Red today:** rejected chunks are dispatched, so some 4-chunk units visit nothing.
  - `ParallelRange.RealPoolChangedTrackedIsRaceFree`: shape 5 at 100 000 on `TestWorkerPool`, a TSan target. Expect the visited set to equal the serial set (computed on a twin registry).
- [ ] **Step 2: Run them.** Expected: the two "Red today" tests fail; the parity tests pass, because today's chunk walk already matches serial. They are the regression net for Step 4.
- [ ] **Step 3: Phase-1 filtered verdict.** In `ChunkVerdictAndStamp`, replace the `static_assert` branch with the Table branch, for `HasChunkFilter && !HasSparseArg` and `!m_anyUniversal`:
  - skip `count == 0`;
  - `if constexpr (HasChangeFilter)`: skip when `!ChangeChunkPasses(chunk, cm, since)`;
  - skip when `AnyRequiredFullyDisabled(chunk, cm, count)`;
  - otherwise `StampChunkForYields(...)` and record the chunk.

  This is the order `VisitChunkTable` uses (`:1565-1633`): change reject, Tier 2, stamp.
- [ ] **Step 4: `VisitRangeTable`.** Mirror `VisitChunkTable` from the `hasOptional` line on, with these differences:
  - no change reject, no `anyReqFull` return, no `StampChunkForYields`;
  - word pointers: collect `reqWords` as `ResolveRequiredFilter` does, then offset each non-null pointer by `lo / 64`;
  - change tier (`HasTrackedChangeTerm`): `excluded.assign((hi - lo + 63) >> 6, 0)`, a per-range scratch indexed from 0, then run `ExcludeNotNewer` on the range only, passing `ticks + lo`, count `hi - lo`, and `excluded.data()`. Because `lo % 64 == 0`, local bit `i` is entity `lo + i`. Write a small `BuildExcludedRange` beside `BuildExcluded` so the serial one is untouched, and put `excluded.data()` (no offset) into `wordSets`;
  - Tier 1 (`allZero`) calls `InvokeEntityCallbackFiltered<true>(..., lo, hi, ...)`. Do not use `InvokeEntityCallback`: it starts at 0;
  - Tier 3: `Detail::ForEachEnabledRun(wordSets, setCount, hi - lo, [&](b, e){ InvokeEntityCallbackFiltered<true>(..., lo + b, lo + e, ...); })`.
- [ ] **Step 5: Dispatch.** Widen Task 3's condition to `!HasSparseArg && !m_anyUniversal`, and have `RunParallelItem` call `VisitRangeTable` when `HasChunkFilter`.
- [ ] **Step 6: Run** `ParallelRange*`. Expected: all pass, including the two that were red.
- [ ] **Step 7: Run the neighbours and the full Debug and Release suites, both seeds.** Same filters as Task 3 Step 9, plus `Enableable*:SparseEnable*`. Expected: exit 0.
- [ ] **Step 8: Commit** `View.hpp` and `ParallelRangeTest.cpp`. Message: `feat(view): filtered Table views (enableable, Changed/Added) walk entity ranges in parallel; chunk verdict and stamp move to the calling thread, per-entity change scan limited to the worker's range`.

**Traps:**
- `ForEachEnabledRun`'s `count` is the **range** length, and every word set must be offset identically (Review focus 3).
- The `excluded` scratch is per range, sized `(hi - lo + 63) / 64` words, indexed from 0, and local to the worker. It must not be shared, and it is the one word set that is **not** offset (the chunk word sets are).
- `ChangeChunkPasses` reads the column version **before** phase 1 stamps that same chunk. Keep verdict, then stamp, per chunk; never all stamps first.

---

### Task 5: Range walk for storage-path views; retire the chunk-list code

**Senior implementer. Opus review and TSan before merge.**

**Goal:** views on the storage path (a Sparse argument with an archetype driver, or any Universal member in this registry) dispatch through the range plan. The old chunk-list dispatch and its constants are deleted.

**Files:**
- Modify: `include/Astra/Registry/View.hpp`:
  - `PlanParallelWork` gains the storage verdict;
  - new `BeginStorageRange` (`ASTRA_NOINLINE`) and `VisitRangeStorage`;
  - delete `ParallelForEachChunkImpl`, `ParallelForEachChunkWithOptional`, the `chunkWork` code, and `AVG_ENTITIES_PER_CHUNK` / `MIN_CHUNKS_PER_THREAD` / `MIN_CHUNKS_FOR_PARALLEL` / `MIN_ENTITIES_QUICK_CHECK`;
  - `MIN_ENTITIES_FOR_PARALLEL` becomes `Detail::kParallelMinEntities` at its two Sparse-driven uses (`:2114, 2139`).
- Modify: `tests/Registry/ParallelRangeTest.cpp`.

**Interfaces:**
- Provides:

  ```cpp
  // Like BeginStorageChunk but for [lo, hi): no change reject, no StampVisit; BuildChunkFilter re-run for the words
  // (ASTRA_ASSERT that it passes), change-exclude words scanned over [lo, hi) only, every word pointer offset by lo/64,
  // cursor over hi-lo slots; the walk records lo so NextStorageEntity-style stepping yields absolute indices.
  template<bool Par, size_t... ReqIs, size_t... OptIs>
  ASTRA_NOINLINE bool BeginStorageRange(Archetype*, ArchetypeChunk*, size_t lo, size_t hi, Tick now, Tick since,
                                        StorageRangeWalk& w, std::index_sequence<ReqIs...>, std::index_sequence<OptIs...>);
  ```

  `StorageRangeWalk` is `StorageChunkWalk` plus `size_t lo`, two offset pointer arrays `const uint64_t* excludeAt[MaxWordSets]` and `requireAt[MaxWordSets]`, and its own change-exclude scratch of `(hi - lo + 63) / 64` words indexed from 0. The cursor points into them, so the walk must not move after `BeginStorageRange`.
- Uses: `ChangeChunkPassesStorage<false>` (`:2297-2302`), `BuildChunkFilter` (`:2218-2263`), `BuildChangeExcludedStorage` (`:2346-2351`, on a range: write a range variant as in Task 4), `FetchAndStampEntity<true, true>` (`:2624-2640`), `MakeStorageYield`, and `StampVisit<false>` (phase 1).

**Steps:**

- [ ] **Step 1: Write the failing and parity tests.**
  - Parity shapes, using `ExpectSerialParallelParity` from Task 4. The populate function copies the loop of `StorageViewDriverTest`'s `World` (`tests/Registry/StorageViewDriverTest.cpp:27-44`), run to 20 000 entities. For shapes 12 and 13, pass a base `Config` with `AddUniversal<Health>()`:
    8. `SparseArgArchetypeDriven`: `<Position, PosS>`.
    9. `SparseNotFilter`: `<Position, Astra::Not<PosS>>`.
    10. `SparseAnyGroup`: `<Position, Astra::Any<PosS, SpB>>`.
    11. `SparseChangedUntracked`: `<Position, PosS, Astra::Changed<PosS>>`, after writing PosS on some entities.
    12. `UniversalMemberYielded`: Universal `Health`; view `<Position, Health>`; the body writes Health.
    13. `UniversalFilterOnly`: `<Position, Astra::With<Health>>` in a Universal-Health registry.
    14. `SparseEnableable`: `<Position, SpE>`, with half of SpE disabled.
    15. `UniversalChangedAndYieldedMutable`: Universal untracked `Health`; populate writes `Health` on every 3rd entity through `Modified<Health>` after `t`; view `<Position, Health, Astra::Changed<Health>>` through `.Since(t - 1)`; the body writes Health. This shape runs serially (Step 5), so parity is exact.
  - `ParallelRange.StorageLargestUnitIsAtMostOneGrain`: shape 8 at 100 000 with W = 8. Expect `maxUnit <= grain`. **Red today.**
  - `ParallelRange.RealPoolUniversalWritesAreRaceFree` (TSan target): shape 12 at 100 000 on `TestWorkerPool`.
  - `ParallelRange.UniversalChangedMutableShapeRunsSerially`: shape 15 at 100 000 with an inline `RecordingScheduler(8)`. Expect `DispatchCount() == 0` after `ParallelForEach`, and `ParallelForEachWithContext` to return 1 after one factory call (index 0). **Red today:** the chunk list dispatches it.
- [ ] **Step 2: Run them.** Expected: the two "Red today" tests fail; the parity tests pass (shape 15 passes with the inline scheduler; under a real pool it could differ from serial today).
- [ ] **Step 3: Phase-1 storage verdict.** In `ChunkVerdictAndStamp`, add the storage branch, taken when `UsesStoragePath()` and checked first, as `VisitChunkFiltered` does:
  - skip `count == 0`;
  - `if constexpr (HasChangeFilter)`: skip when `!ChangeChunkPassesStorage<false>(chunk, cm, since)`;
  - reset `scratch.nExclude = scratch.nRequire = 0`; skip when `!BuildChunkFilter(archetype, chunk, count, scratch)`;
  - `StampVisit<false>(chunk, cm, now, ...)`; record the chunk.
- [ ] **Step 4: `BeginStorageRange` and `VisitRangeStorage`.**
  - `VisitRangeStorage` is the inlined loop of `VisitChunkStorage` (`:2771-2784`) over a `StorageRangeWalk`, with absolute index `w.lo + local`.
  - For `HasSparseArg` views, use the inline per-entity form as `VisitChunkStorageInline` does (`:2794-2808`); for Table views with a Universal member, use the split form.
  - Per-entity stamps go through `FetchAndStampEntity<true, true>`.
  - The chunk-level `StampVisit` is **not** called here.
- [ ] **Step 5: Unify dispatch.** Every non-Sparse-driven view takes the range plan; delete the old chunk-list code and constants listed under Files. `RunParallelItem` picks:
  - `VisitRangeStorage` when `UsesStoragePath()`;
  - else `VisitRangeTable` when `HasChunkFilter`;
  - else the Task 3 unfiltered walk.

  This mirrors `VisitChunkFiltered`'s dispatch (`:1536-1545`).

  Before planning, after `ResolveStores()`, test for the serial-only shape (spec 4.4): some `U` with `m_kinds[PlanIndex<U>] == StorageKind::Universal`, `U` not change-tracked, `U` in a `Changed<>`/`Added<>` term, and `U` a non-const yield. Write it as a `constexpr` list of candidate types (change-term types that are also non-const yields) checked against `m_kinds` at run time, so views with no candidate compile it away. When it holds, `ParallelForEach` calls `ForEachSince(since, func)`, and `ParallelForEachWithContext` calls `factory(0)` once, runs `ForEachSince` with the wrapped body, and returns 1.
- [ ] **Step 6: Run** `ParallelRange*:StorageParity*:StorageView*:IterationSafety*`. Expected: all pass.
- [ ] **Step 7: Full Debug, Release and Dist suites, seeds `1` and `4242`.** Expected: exit 0. Then request the TSan run (owner gate G5) or run it locally in WSL Arch with the owner's go-ahead.
- [ ] **Step 8: Commit** `View.hpp` and `ParallelRangeTest.cpp`. Message: `feat(view): storage-path views (Sparse argument, Universal member) walk entity ranges in parallel; the chunk-list dispatch and its fixed-chunk thresholds are retired`.

**Traps:**
- `BuildChunkFilter` **appends** to `nExclude` and `nRequire`. Reset them before each phase-1 call, or the second chunk inherits the first chunk's word sets.
- `ChunkFilter` group words (Any/OneOf) are built over the whole chunk, once per range. That costs about one word operation per chunk entity per range, which is accepted (spec 4.3). Offset those pointers by `lo / 64`.
- The change-exclude words for a range do **not** use the whole-chunk `f.changeExcluded`: they go in the walk's own scratch of `(hi - lo + 63) / 64` words, indexed from 0, not offset.
- No `SparseBlock*` may be held across a callback (`:1714-1720`). The walk keeps only word pointers, as today.
- After deleting `ParallelForEachChunkImpl`, grep `tests/` for comments naming it and fix them in Task 6, not here.

---

### Task 6: Contract docs and stale comments

**Owner gate G3 first.** It can run at the same time as Task 7: they edit disjoint files.

**Goal:** the documentation describes work items, not chunks. The parallel-body write contract (Q10), the inline-path ordering change and the core-count dependence are stated.

**Files:**
- Modify: `include/Astra/System/SystemContext.hpp` (`:26-35, 47-56, 120-177`): "per chunk" becomes "per work item". A work item is a run of 64-aligned entity ranges, possibly spanning chunks; the band reserves one index per item; the number of items depends on the core count, the flush order does not.
- Modify: `include/Astra/Commands/Command.hpp:66`: "work-item index under ParallelForEach".
- Modify: `README.md`, "Threading Model" (`:362-380`). Add:
  - parallel walks split by entity ranges, so two workers can share a chunk;
  - a parallel body may write the components the view yields, through the yielded references, and may call non-const `GetComponent<T>`, `Modified<T>` and `SetIfNeq` **on the entity it is visiting only**;
  - `SetEnabled`, structural calls and Registry writes to any other entity are owner-thread only: defer them through `sub.Commands()` or a `CommandBuffer`;
  - in a view with `Changed<U>` for a Universal `U`, writing `U` through the Registry from the body is not supported;
  - the work-item index `w` and the count `ParallelForEachWithContext` returns depend on the number of cores; the order deferred commands are applied in does not;
  - `ParallelForEachWithContext` decides and stamps every chunk before any body runs, even with no scheduler, so a body's owner-thread `Modified<T>` does not make a later chunk pass `Changed<T>` in the same call.

  If the owner picked Q10(a), the second and third bullets instead name non-const `GetComponent<T>`, `Modified<T>` and `SetIfNeq` explicitly as owner-thread calls.
- Modify these test comments that quote retired constants, with comments only and no logic change:
  - `tests/System/SystemContextTest.cpp:841-845, 883-885, 959-969, 1135`;
  - `tests/Registry/StorageViewDriverTest.cpp:219-221`: it names `MIN_ENTITIES_FOR_PARALLEL`, which Task 5 renamed to `Detail::kParallelMinEntities` (same value, 1024).

  The precondition at `SystemContextTest.cpp:961-969` (`totalChunks >= 8`) still holds, because chunk sizing is unchanged. Re-word its message to say it guarantees dispatch (`N >= 1024`, more than one item).

**Steps:**
- [ ] **Step 1:** Make the edits.
- [ ] **Step 2:** Run `AstraTest.exe --gtest_filter=SystemContext.*:StorageViewDriver.*`. Expected: pass, with no logic changed.
- [ ] **Step 3:** Commit the edited files by name. Message: `docs: parallel iteration works in entity-range work items; parallel-body write contract`.

---

### Task 7: `View::ForEachChunk` (serial)

**Owner gate G2 first.** **Senior implementer.** **Opus review.**

**Goal:** the public span API of spec section 5, serial.

**Files:**
- Modify: `include/Astra/Registry/View.hpp`:
  - the public `ForEachChunk` overloads, returning `void` (`QueryError` is not changed);
  - `SinceView::ForEachChunk`;
  - `SupportsChunkSpans`;
  - private `BuildRangeMatchWords` and `ForEachChunkSince`.
- Create: `tests/Registry/ChunkSpanTest.cpp`

**Interfaces (provides):**

```cpp
// True when every yielded type can be a chunk span: no tag, no Sparse-trait type, no Optional of an enableable type.
static constexpr bool SupportsChunkSpans = /* fold over RequiredTypes / OptionalTypes */;
template<typename Func> void ForEachChunk(Func&& func);
template<TickContext Ctx, typename Func> void ForEachChunk(const Ctx& ctx, Func&& func);
// SinceView: void ForEachChunk(Func&&);
```

Callback: `func(std::span<const Entity>, std::span<Y>...)` or `func(std::span<Y>...)`. `Y` is each required `R` (const kept), then each `Optional<O>` as `O`, giving an empty span when the archetype lacks `O`.

**Compile-time messages.** Each one says what happened, why, and what to do:
- **Tag:** `"ForEachChunk: T is a tag (empty type) and has no data to span. Filter on it with With<T> instead of naming it."`
- **Sparse:** `"ForEachChunk: T uses Sparse storage, which is not stored in chunks, so it has no chunk span. Use ForEach, or filter with With<T>/Not<T>."`
- **Enableable optional:** `"ForEachChunk: Optional<T> of an enableable T would put disabled elements inside the span. Require T (disabled entities are skipped), use IncludeDisabled<T>, or use ForEach."`
- **Change filter without a tick:** reuse `ForEach`'s message (`:189-193`), with `ForEachChunk` in place of `ForEach`.

**Universal yields (Q4 d).** When a yielded type is Universal in this registry (`m_kinds[PlanIndex<T>] == StorageKind::Universal`, after `BuildStoragePlan`), its span points into the Universal page, and runs are cut further:
- for each entity of a run, resolve the element pointer with the view's existing per-entity fetch (`Fetch::At`, which the storage walk already uses);
- start a new call where any Universal yield's pointer is not the previous entity's pointer plus one element;
- an `Optional<U>` also starts a new call where `U`'s presence changes; its span is empty over the absent entities;
- for a non-const Universal yield, call `MarkWritten<Par>` per delivered entity (`Par = false` serially, `true` in Task 8), as the storage walk's `FetchAndStampEntity` does.

Views with no Universal yield, and registries with no Universal type (`m_anyUniversal` false), skip this.

**Steps:**

- [ ] **Step 1: Write the failing tests** (`tests/Registry/ChunkSpanTest.cpp`). They fail to compile until the API exists.
  - `ChunkSpan.UnfilteredOneCallPerChunkCoversEveryEntity`:
    - 20 000 `Position+Velocity` created one at a time.
    - Collect `(entities.size(), pos.size(), vel.size())` per call: all equal per call.
    - The number of calls equals the number of non-empty chunks (sum `GetChunkCount` over matching archetypes, skipping empty ones).
    - The concatenated entity spans equal the serial `ForEach` order.
    - Writing `pos[i].x = vel[i].x + 1` is visible afterwards.
  - `ChunkSpan.EntitySpanIsOptional`: `[](std::span<Position> p)` compiles and visits the same total.
  - `ChunkSpan.ConstSpansAndOptional`: `<const Position, Astra::Optional<Velocity>>` over two archetypes (with and without Velocity). The `Optional` span is empty exactly for the Position-only archetype's calls; the `const Position` span type is `std::span<const Position>` (`static_assert` on the parameter type through a typed lambda).
  - `ChunkSpan.DisabledEntitiesSplitRuns`:
    - `<Position, Hierarchy>`, disabling entities 10..19 and 100 in chunk 0.
    - Calls on that chunk are `[0,10) [20,100) [101, count)`. Check via the first entity of each span against the chunk's entity order.
    - No disabled entity is ever delivered.
  - `ChunkSpan.IncludeDisabledDoesNotSplit`: the same population, `<Position, Astra::IncludeDisabled<Hierarchy>>`. One call per chunk.
  - `ChunkSpan.ChangedTrackedPerEntityTierSplitsRuns`: 1 000 `TrackedPos`; `t = reg.AdvanceTick()`; `Modified<TrackedPos>` on the entities created 5th and 6th; then `CreateView<const TrackedPos, Astra::Changed<TrackedPos>>().Since(t - 1).ForEachChunk(...)`. Exactly one call, of those 2 entities.
  - `ChunkSpan.RejectedChunkIsNotStamped`: `<Position, Velocity>` population of 5 000 one at a time; `t = reg.AdvanceTick()`; `Modified<Velocity>` on one entity of chunk 1; then `CreateView<Position, Astra::Changed<Velocity>, const Velocity>().Since(t - 1).ForEachChunk(...)`. Chunk 0's Position column version is still below `t` after the call; chunk 1's equals `t`.
  - `ChunkSpan.MutableTrackedSpanMarksEveryDeliveredEntity`: 5 000 `TrackedPos`; `t = reg.AdvanceTick()`; `ForEachChunk` on `<TrackedPos>` (non-const) with an empty body, then every entity has `IsChanged<TrackedPos>(e, t - 1)` true. On a twin registry with `<const TrackedPos>`, none do. This is Q3(a).
  - `ChunkSpan.SparseFilterSplitsRuns`: `<Position, Astra::With<PosS>>`. Calls deliver exactly the PosS holders (compare sets with `ForEach`).
  - `ChunkSpan.UniversalYieldSpansFollowPageContiguity`:
    - `MakeRegistry<Health>()` (Universal `Health`), 5 000 `Position` entities created one at a time, so their ids and Universal slots are consecutive.
    - `<Position, Health>`: in every call, each `&health[i]` equals `reg.GetComponent<Health>(entities[i])` (same address), and every entity is delivered once.
    - Call count: at most one call per (chunk, Universal page) pair. Compute the bound in the test from `ASTRA_UNIVERSAL_PAGE_SLOTS`.
  - `ChunkSpan.UniversalYieldAfterRecyclingCutsRuns`: the same registry; destroy every 2nd entity, then create the same number again (recycled ids land in old slots, so chunk order and slot order disagree). Expect every entity delivered once, each span element at the address `GetComponent<Health>` returns, and more calls than before the recycling.
  - `ChunkSpan.UniversalMutableYieldMarksEachEntity`: Universal `Health`; `t = reg.AdvanceTick()`; `ForEachChunk` on `<Health>` with an empty body; every entity has `IsChanged<Health>(e, t - 1)` true. On a twin registry with `<const Health>`, none do.
  - `ChunkSpan.UniversalFilterOnlyIsAllowed`: `<Position, Astra::With<Health>>` in the same registry. `Ok`, and every Position holder is visited.
  - `ChunkSpan.SupportsChunkSpansTrait`: `static_assert(!View<Position, EnTag>::SupportsChunkSpans)`, `!View<PosS>::...`, `!View<Position, Astra::Optional<Hierarchy>>::...`, `View<Position, Astra::With<EnTag>>::...`, `View<Position, Astra::Optional<Velocity>>::...`.
  - `ChunkSpan.StructuralChangeTripsTheGuard`: Debug only; the same pattern as Task 3's guard test, with the message naming `ForEachChunk`.
- [ ] **Step 2: Run them; they fail to compile.** Expected: errors naming `ForEachChunk` and `SupportsChunkSpans`.
- [ ] **Step 3: Implement.**
  - `ForEachChunkSince(since, func)`:
    - `EnsureArchetypes`, then `ResolveStores` when `UsesStoragePath()`, then the Universal refusal, then the Debug counter capture;
    - per archetype and chunk: `ChunkVerdictAndStamp` (Tasks 3-5); skip the chunk when it returns false;
    - then the delivery for `[0, count)`;
    - then the Debug assert.
  - Delivery for a range `[lo, hi)`:
    - a view with `!HasChunkFilter` and `!m_anyUniversal`: one call for the whole range;
    - otherwise `bool all = BuildRangeMatchWords(archetype, chunk, lo, hi, since, words)`. It is `ASTRA_NOINLINE` and takes no functor. It gathers the same word sets the per-entity range walks use (Table: required disabled words and the range-only change exclusions; storage path: `BuildChunkFilter` plus the range-only change exclusions), offset by `lo / 64`, and writes them with `Detail::WriteMatchWords` (`Registry/EnabledRuns.hpp:190-197`). It returns true when no word set applies;
    - `all == true`: one call for the whole range. Otherwise `Detail::ForEachMatchingRun(nullptr, 0, &wordsPtr, 1, hi - lo, ...)`, one call per run, with `lo` added to the run's bounds.
  - Spans: `std::span<R>(chunk->GetComponentArray<R>() + b, e - b)` for required `R`; `Optional<O>` is the same when present, else `{}`; `std::span<const Entity>(chunk->GetEntities().data() + b, e - b)`.
  - Tracked non-const yields: before the call, set `ticks[i].changed = now` for `i` in `[b, e)` per tracked column. Present tracked non-const optionals likewise.
  - Entity-optional adapter: `std::is_invocable_v<Func&, std::span<const Entity>, Spans...>`, else `std::is_invocable_v<Func&, Spans...>`, else a `static_assert` with a message listing the expected parameter types.
- [ ] **Step 4: Run** `ChunkSpan.*`. Expected: all pass.
- [ ] **Step 5: Full Debug and Release suites, both seeds.** Expected: exit 0.
- [ ] **Step 6: Commit** `View.hpp` and `tests/Registry/ChunkSpanTest.cpp`. Message: `feat(view): ForEachChunk -- contiguous component spans per matching run (Sparse/tag/enableable-optional yields refused at compile time; Universal yields cut runs where their pages stop being contiguous)`.

**Traps:**
- A tag in `With<>` is fine; only *yielded* tags are refused.
- A view whose only required type is Sparse is refused at compile time, so a chunk-span view is never Sparse-driven. Do not call `PickSparseDriver` here.
- Under Q4(d), `ForEachChunk` returns `void`. If the owner picks Q4(a) instead, the return type is `Result<void, QueryError>` and `QueryError` gains `NoChunkColumn`; that choice cannot be undone later without breaking callers.

---

### Task 8: `View::ParallelForEachChunk`

**Senior implementer. Opus review and TSan before merge.**

**Goal:** the span API on the range plan.

**Files:**
- Modify: `include/Astra/Registry/View.hpp`: public `ParallelForEachChunk` overloads and `SinceView::ParallelForEachChunk`.
- Modify: `tests/Registry/ChunkSpanTest.cpp`.

**Interfaces (provides):** the same signatures as Task 7, named `ParallelForEachChunk`. The same compile-time refusals and the same Universal run cutting, with `MarkWritten<true>`. The serial-only shape of Task 5 (Universal `U` in `Changed<U>` and yielded mutable) runs through the serial `ForEachChunk`.

**Steps:**
- [ ] **Step 1: Write the failing tests.**
  - `ChunkSpan.ParallelMatchesSerialRuns`: for shapes 1, 4, 5 and 8 of the parity matrix (only the ones `SupportsChunkSpans` admits: replace Sparse yields with `With<PosS>`), with an inline `RecordingScheduler(8)`.
    - Collect `(firstEntity, size)` per call from `ParallelForEachChunk` and from `ForEachChunk` on a twin registry.
    - Expect the parallel calls to be the serial runs cut further at range boundaries only: merging adjacent parallel calls whose spans are contiguous in the same chunk reproduces the serial list exactly.
    - Expect the stamp fingerprints to be equal (reuse `ExpectSerialParallelParity`).
  - `ChunkSpan.ParallelRangeStartsAre64Aligned`: unfiltered `<Position>`, 100 000 one at a time, W = 8. The offset of every call's first entity inside its chunk is a multiple of 64 (look it up through the entity record's location).
  - `ChunkSpan.ParallelRealPoolTrackedSpansAreRaceFree`: `<TrackedPos>` at 100 000 on `TestWorkerPool`; the body writes `p[i].x = 1`. Every value is 1 and every entity is changed. TSan target.
- [ ] **Step 2: Run them; they fail to compile.**
- [ ] **Step 3: Implement.**
  - The same preamble as Task 7, then `PlanParallelWork`.
  - Below the threshold or with fewer than 2 items, walk the items inline.
  - Otherwise `ParallelFor(items, 1, ...)` with a per-item body that calls the Task 7 delivery for each range.
  - The Debug guard wraps the whole call.
- [ ] **Step 4: Run** `ChunkSpan.*:ParallelRange*`. Expected: all pass.
- [ ] **Step 5: Full Debug, Release and Dist suites, both seeds.** Then TSan (gate G5).
- [ ] **Step 6: Commit** `View.hpp` and `ChunkSpanTest.cpp`. Message: `feat(view): ParallelForEachChunk -- span delivery over the entity-range plan`.

---

### Task 9A (PR A) and Task 9B (PR B): Benchmarks and the gate-script parameter

**Owner gate G4 for the timing runs.** The code changes do not need the gate.

**Goal:** the rows of spec 6.3, with distribution counters; the regression gate accepts the new branch-only rows. **Task 9A** adds the four `BM_ParIter_*` rows, the two bench types and the script parameter, in PR A. **Task 9B** adds the two `BM_ChunkSpan_*` rows, in PR B.

**Files:**
- Modify: `benchmark/Benchmark.cpp`:
  - add a bench-local enableable type `struct EnPos { std::uint64_t x, y; static constexpr bool AstraEnableable = true; };`; the bench binary keeps the shipped 128 TypeID ceiling, and this is one new id;
  - add a tracked type `struct TrackedBenchPos { std::uint64_t x, y; static constexpr bool AstraChangeTracked = true; };`, unless the bench already has one (grep `AstraChangeTracked` in `benchmark/`).
- Modify: `benchmark/s4_gate.ps1`: add `[string]$BranchOnlyPattern = '^BM_Storage_'` and use it at `:108-109` in place of the literal. Update the header comment at `:13`.

**Rows** (register them next to `:1342-1347`, each with the distribution counters from Task 1):
- `BM_ParIter_Skewed`: one `Position` archetype filled one at a time to N, plus 32 archetypes of 100 entities each (`Position` + one of `Comp2<0..31>`, created through a fold over `std::make_index_sequence<32>`; the bench binary uses few types today, so 32 more stay far below its 128 ceiling). Args 10K, 100K, 1M.
- `BM_ParIter_HeavyBody`: `<Position, Velocity>`, where the body runs 64 iterations of an integer hash on `pos.x` (`benchmark::DoNotOptimize` the result). Args 1K, 4K, 10K, 100K, 1M.
- `BM_ParIter_HalfDisabled`: `<Position, EnPos>`, every other entity disabled. Args 10K, 100K, 1M.
- `BM_ParIter_ChangedTracked`: `<const TrackedBenchPos, Astra::Changed<TrackedBenchPos>>` through `.Since(t)`; before each iteration (outside timing, `state.PauseTiming()`), `Modified` on 10 % of entities and `AdvanceTick()`. Args 10K, 100K, 1M.
- `BM_ChunkSpan_TwoComponents` (serial `ForEachChunk`, body `for i: pos[i].x += vel[i].x; pos[i].y += vel[i].y;`) and `BM_ChunkSpan_ParallelTwoComponents`. Args 10K, 100K, 1M.

**Steps:**
- [ ] **Step 1 (9A):** Add the `BM_ParIter_*` rows, the two types and the script parameter.
- [ ] **Step 2 (9A): Smoke run.** Build Dist, then `AstraBenchmark.exe --benchmark_filter="BM_ParIter_|BM_ParallelIterate" --benchmark_min_time=0.01s --benchmark_counters_tabular=true`. Expected: every row runs; every `BM_ParIter_*` and `BM_ParallelIterate*` row at 10K or more reports `max_share <= grain / N` (with `grain = Detail::ParallelGrain(N, W)`, `W = BenchPool()->WorkerCount()`, and `N` the visited count) and `max_over_mean <= 2.25`. A bound of `1 / (2W)` would fail at high W, because the grain never drops below 256. Paste the counter table into the commit message body.
- [ ] **Step 3 (9A):** Commit `benchmark/Benchmark.cpp` and `benchmark/s4_gate.ps1`. Message: `bench: entity-range parallel rows (skewed, heavy body, half disabled, changed tracked); s4_gate -BranchOnlyPattern`.
- [ ] **Step 4 (9B, PR B):** Add the two `BM_ChunkSpan_*` rows, smoke-run them with `--benchmark_filter=BM_ChunkSpan_`, and commit `benchmark/Benchmark.cpp`. Message: `bench: chunk-span rows (serial and parallel two-component span loops)`.
- [ ] **Step 5 (owner window, G4): timings,** once per PR.
  - 9 repetitions of the `ParallelIterate*`, `Iterate*`, `RangeFor*`, `BM_Storage_*`, `BM_GetComponent`, `BM_GetMultipleComponents` and `BM_ParIter_*` rows (PR B adds `BM_ChunkSpan_*`), on base `453fcdb` and on the branch, inside machine-mode's budget.
  - `benchmark/s4_gate.ps1 -Dir <rounds> -BranchOnlyPattern '^(BM_Storage_|BM_ParIter_|BM_ChunkSpan_)' -BaseLabel 453fcdb`.
  - Report: the gate verdict for the serial and `Get*` rows (S4), and the `ParallelIterate*` / `Iterate*` time ratio per size, before and after (S5, reported only). If `BM_GetComponent` or `BM_Storage_RandomGet_*` regresses, report it to the owner (spec R6) before PR A merges.

---

### Task 10A (PR A) and Task 10B (PR B): Verification and review gate

Run this once at the end of each PR.

- [ ] **Step 1:** `scripts\build.ps1` and `scripts\run-tests.ps1` for Debug, Release and Dist, seeds `1` and `4242`. Expected: exit 0 for all six runs. Record the counts.
- [ ] **Step 2:** TSan and ASan lanes, through CI after the owner's push go-ahead, or locally in WSL Arch (gate G5). Expected: green, and `ci/tsan-suppressions.txt` unchanged.
- [ ] **Step 3: Whole-branch review** (opus), against the Review focus list above. PR A: items 1-6. PR B: the span API, its compile-time messages, Universal run cutting, and item 1 for the span walk.
- [ ] **Step 4: Report to the owner,** who decides the merge:
  - PR A: the Task 1 baseline against the Task 9A counter table, and the S4 gate verdict (serial and `Get*` rows) or "pending quiet window";
  - PR B: the span rows' timings or "pending quiet window";
  - any open question answered differently from the assumption.

---

## Decisions this plan makes (not left to the implementer)

- **Task 2b adds a separate `StampColumnRelaxed`** instead of changing `StampColumn<false>`, so the serial view loops keep their plain stores (I6) and only the Registry's single-entity write paths change.
- **The serial-only Universal shape returns 1 from `ParallelForEachWithContext`**: one sub-context over a serial `ForEachSince`. That keeps the answer exactly serial without a second chunk-by-chunk inline walker.

- **Grain constants** 64 / 4 / 256 / 16384 and the serial cutoff of 1024 (spec 4.2). They are tuned only with Task 9A's counters and an owner decision, never silently.
- **The serial loops are not edited.** The range walkers duplicate setup code instead, and the parity tests hold the two together (spec R1).
- **`ParallelWork` is a local per call, not a View member.** A member scratch would break when a body re-enters the same view, and views are not thread-safe anyway. Revisit only if a benchmark shows the allocation matters.
- **The probe and the recording scheduler live in `tests/Support/`**, shared by tests and benchmarks (`premake5.lua:286-293` puts `tests` on the benchmark include path). No public introspection API (Q8).
- **The Sparse-driven paths are unchanged**, apart from the renamed threshold constant (Q9).
- **`SupportsChunkSpans` is public**, so callers and tests can check eligibility at compile time instead of hitting the `static_assert`.

## Biggest risks

1. **A missed shared write during the walk**, from the walk itself (Review focus 1) or from a Registry call in a body (Review focus 6), which only TSan or the parity fingerprints would catch. Tasks 2b, 3-5 and 8 have TSan targets.
2. **Word-offset bugs** in the filtered and storage range walks, silently wrong visits. The parity matrix of 15 shapes is the net; do not drop shapes to save time.
3. **Serial and `Get*` regressions** in the 2 % gate, which can only be judged in a quiet window (G4).
4. **Q4 is one-way.** If PR B ships with the wrong answer, changing `ForEachChunk`'s return type later breaks every caller.
