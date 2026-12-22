# Astra Parallel Iteration by Entity Ranges, and Chunk Spans (design)

**Status:** DRAFT for the owner's review. Nothing here is implemented. Plan: `docs/superpowers/plans/2026-12-21-astra-parallel-foreach-and-chunk-spans.md`.
**Repo / branch:** Astra. Written on `docs/parallel-foreach-plan` (worktree `D:\dev\starworks\Astra-par`), based on `feat/astra-entity-32x32` @ `453fcdb`, which contains the storage-policies work (PR #14).
**Roadmap step:** 5 (rework parallel iteration; add a public chunk-span API).
**Citations:** every `file:line` below is at `453fcdb`; paths are relative to `include/Astra/` unless they start with `tests/`, `benchmark/`, `docs/` or `vendor/`.

## 0. Summary

`View::ParallelForEach` hands whole chunks to workers. Chunks are no longer a fixed 16 KB: each archetype grows its chunks geometrically from 4 KB to 512 KB, so the last few chunks of an archetype hold most of its entities. The scheduler is also asked to group chunks four at a time. An external review measured one work item holding 62-67 % of the entities at 10K-100K entities, which caps the speedup near 1.5x; the model in section 1.2 reproduces the effect (one unit holds 50-72 % in the benchmark shapes).

The fix is to split work by **entity ranges**, not chunks: a caller-thread planning pass decides which chunks are visited and stamps them, then cuts the visited chunks into 64-entity-aligned ranges of about the same size and groups small ones together. Workers walk ranges. Because two workers can now share a chunk, the Registry write calls a body may make on its visited entity (`GetComponent<T>`, `Modified<T>`, `SetIfNeq`) store the chunk's column version with a relaxed atomic store (Q10). The same range walker powers a new public **`View::ForEachChunk` / `ParallelForEachChunk`**, which hands the user contiguous `std::span`s of each component (plus the entity span) for SIMD-friendly loops.

The work ships as two pull requests, each with its own review gate (section 10): **PR A** fixes the balance, **PR B** adds the span API.

## 1. The problem

### 1.1 How the split works today

`ParallelForEachSince` (`Registry/View.hpp:242-319`):

1. Sums the matching archetypes' entity counts (`:270-274`). Below `MIN_ENTITIES_QUICK_CHECK` (128) it runs the serial walk (`:276-279`); with no scheduler it runs the serial walk (`:282-283`).
2. Builds `chunkWork`, one `(Archetype*, chunkIndex)` per non-empty chunk (`:285-304`). Every non-empty chunk is listed, including chunks a change filter or the enabled filter will reject on the worker.
3. Falls back to serial below `MIN_ENTITIES_FOR_PARALLEL` (1024) or `MIN_CHUNKS_FOR_PARALLEL` (8 chunks) (`:306-309`).
4. Calls `m_scheduler->ParallelFor(chunkWork.size(), MIN_CHUNKS_PER_THREAD, ...)` (`:311`): **count = chunks, minBatch = 4 chunks**. Each sub-range runs `ParallelForEachChunkImpl` per chunk (`:1183-1222`).

`ParallelForEachWithContext` (`Registry/View.hpp:387-479`) builds the same list and dispatches it the same way (`:470`); its inline fallback walks the list in order with one sub-context per chunk (`:458-467`). `SystemContext::ParallelForEach` (`System/SystemContext.hpp:178-205`) is built on it and reserves one `iterationIndex` per chunk.

The thresholds come from the fixed-chunk era (`Registry/View.hpp:124-131`):

```cpp
static constexpr size_t AVG_ENTITIES_PER_CHUNK = 256;   // Typical for 16KB chunks with ~50 byte entities
static constexpr size_t MIN_CHUNKS_PER_THREAD = 4;      // Each thread should process at least 4 chunks (64KB)
```

The Mosaic contract (`vendor/Mosaic/include/Mosaic/Jobs/WorkScheduler.hpp:21-38`) says the scheduler partitions `[0,count)` into sub-ranges "each >= minBatch where possible". The reference pool used by tests and benchmarks hands out fixed batches of `minBatch` items from an atomic counter (`tests/Support/TestWorkerPool.hpp:132-146`); Arcane's enkiTS adapter sets `m_MinRange = minBatch` (Arcane `Source/Runtime/ArcaneCore/src/Arcane/Jobs/JobSystem.cpp:27-47`). Either way the unit a worker takes is **four consecutive chunks**.

### 1.2 Why one unit holds most of the entities

Chunk sizing is grow-as-populate (`Archetype/Archetype.hpp:226-266`, `NextChunkBytes`): each new chunk is `clamp(max(totalCapacityBytes / growDivisor, oneEntityBytes), 4 KB, 512 KB)` with `growDivisor = 2` (`Archetype/ArchetypeChunkPool.hpp:1195-1209`). Each new chunk is half the archetype's current capacity, so the total grows about 1.5x per chunk and the **last few chunks hold most entities** until the 512 KB ceiling is reached.

Model of the benchmark shapes (`benchmark/Benchmark.cpp:647-835`; Position and Velocity are 16 B there), using the capacity math of `ComputeCapacityForBytes` (`Archetype/Archetype.hpp:118-160`) and the reference pool's 4-chunk batches:

| View | N | chunks | largest 4-chunk unit | speedup cap (1 / share) |
|---|---|---|---|---|
| `<Position>` | 10K | 10 | 46.5 % | 2.2x |
| `<Position>` | 100K | 16 | **70.7 %** | 1.4x |
| `<Position>` | 1M | 43 | 13.1 % | 7.6x |
| `<Position, Velocity>` | 10K | 12 | **71.9 %** | 1.4x |
| `<Position, Velocity>` | 100K | 19 | 50.1 % | 2.0x |
| 5 components | 10K | 13 | 59.2 % | 1.7x |
| 5 components | 100K | 24 | 37.4 % | 2.7x |

The `<Position>` archetype at 100K has these chunk counts: `255, 255, 255, 381, 572, 858, 1287, 1930, 2895, 4343, 6514, 9771, 14657, 21985, 32767, 1275`. The batch `[12, 16)` holds 70 684 entities. Even with `minBatch = 1`, the single largest chunk holds 32.8 %, so no scheduler can do better than about 3x.

This model agrees with the external review (62-67 % at 10K-100K). The plan's first task measures it on the real code instead of the model (section 6).

### 1.3 Other defects found while reading

- **No Debug structural guard on the parallel dispatch.** `ForEachBody` captures the structural and sparse counters and asserts after the walk (`Registry/View.hpp:1041-1082`). `ParallelForEachSince` and `ParallelForEachWithContext` have no such check on their dispatch path; only their serial fallbacks are guarded.
- **Rejected chunks are dispatched.** A chunk that a `Changed<T>` filter or a fully disabled required column rejects still takes a slot in `chunkWork`, and the 8-chunk threshold counts it.
- **`iterationIndex` is documented as a chunk index** (`Commands/Command.hpp:66`, `System/SystemContext.hpp:47-56, 125-177`). After this change it is a work-item index.
- **Stale comments** in tests quote `AVG_ENTITIES_PER_CHUNK=256` and `MIN_CHUNKS_FOR_PARALLEL=8` (`tests/System/SystemContextTest.cpp:841-845, 883-885, 959-969, 1135`).

### 1.4 What must not change

These invariants are already in the code. The design keeps every one:

- **I1 Zero cost when unused.** A view with no filter compiles to the plain loop (`HasChunkFilter`, `Registry/View.hpp:110`; `HasEnabledFilter`, `:53-55`).
- **I2 Visit rule (Ruling B).** A chunk rejected wholesale (change version reject, a fully disabled required column, a Sparse/Universal whole-chunk reject) is not visited and **not stamped**; a visited chunk stamps every non-const yielded column once (`VisitChunkTable`, `:1553-1654`; `BeginStorageChunk`, `:2696-2742`).
- **I3 Change verdict before stamp.** A chunk's change reject reads its column version **before** this walk stamps that column. Today one worker owns the whole chunk, so the order holds.
- **I4 Per-entity writes are disjoint.** `Mut<T>` marks only its own entity's tick (`Registry/Query.hpp:496-540`); Sparse and Universal elements are per entity. Shared locations (chunk column versions, the Sparse coarse version, Universal page versions) use relaxed `atomic_ref` under `Par` inside the view walks (`Core/Tick.hpp:36-62`; `Archetype/ArchetypeChunkPool.hpp:845-862`). The Registry's own write calls do **not**: `Registry::GetComponent<T>` (non-const) reaches `ArchetypeManager::GetComponentMut<T, Par = false>` (`Registry/Registry.hpp:739`), which stamps the column with a plain store (`Archetype/ArchetypeManager.hpp:650`), and `Modified<T>` reaches `ArchetypeManager::MarkWritten`, also a plain store (`:669`). Today that is race-free on the visited entity only because one worker owns the whole chunk. Section 4.7 deals with it.
- **I5 Deterministic flush.** Deferred commands sort by `{insertionOrder, iterationIndex, recordSequence}` (`Commands/Command.hpp:63-74`). The flat work index must be unique and must follow entity walk order.
- **I6 MSVC inlining.** No out-of-line function may receive the user's functor (`Registry/View.hpp:2658-2671`, the Task 42 fix-2 note). Serial iteration rows must not regress.
- **I7 Sparse-driven walks** already split by dense ranges of `SPARSE_WORK_ITEM = 1024` (`:2031, 2111-2165`) and are not changed here.

## 2. Goals, non-goals, success criteria

**Goals.**
- G1: no `ParallelForEach` work unit holds more than one grain of entities, whatever the chunk sizes.
- G2: a public chunk-span API with defined semantics for every storage policy, change detection and enableable components.
- G3: no change in what a parallel walk visits or stamps compared with the serial walk.

**Non-goals.**
- Changing chunk sizing.
- Changing the Sparse-driven split.
- `Relations::ParallelForEachDescendant`, which already splits a flat entity list at 64 entities (`Registry/Relations.hpp:280-336`).
- A `SystemContext` chunk-span variant (Q7).
- Work stealing inside Astra.

**Success criteria.**
- **S1 Distribution (primary evidence).** On the benchmark shapes at 10K, 100K and 1M with W workers: the largest work unit holds at most `grain` entities; the largest unit is at most 2.25x the mean (two consecutive items always sum to more than one grain); and there are at least `2W` units whenever `N >= 2 * W * 256`. Measured by the work-distribution probe (section 6.1), deterministic, no timing.
- **S2 Parity.** For every view shape in the parity matrix (plan Tasks 4 and 5), the parallel walk visits exactly the serial walk's entity set, and leaves identical chunk column versions, per-entity ticks, Sparse coarse versions and Universal page versions. Run with an inline fake scheduler (deterministic) and with the real pool.
- **S3 Race-free.** The CI TSan lane is green with the new real-pool tests.
- **S4 No regression.** Serial `Iterate*`, `RangeFor*`, `BM_Storage_*` and the `BM_GetComponent`, `BM_GetMultipleComponents` and `BM_Storage_RandomGet_*` rows stay within 2 % of `453fcdb` by the existing gate (`benchmark/s4_gate.ps1`), judged in a quiet window.
- **S5 Speedup (secondary).** `ParallelIterate*` at 10K and 100K improve. The amount depends on the machine and is reported, not gated (section 6.4).

## 3. Options considered for the split

| | Option | Verdict |
|---|---|---|
| A | Retune the constants (smaller `MIN_CHUNKS_PER_THREAD`, a new average) | **Rejected.** `minBatch = 1` still leaves the largest chunk at 33 % (section 1.2). Chunk size varies per archetype and per population, so no constant is right. |
| B | Weighted chunk list with greedy packing (largest first) | **Rejected.** It balances many medium chunks, but it cannot split one huge chunk. |
| C | Cap chunk size relative to archetype size (more, smaller chunks) | **Rejected.** It changes the storage layout, memory overhead and every structural path to fix an iteration problem. The 512 KB ceiling was chosen for iteration speed (phase 2 study). |
| D | **Entity ranges inside chunks**: split big chunks at 64-entity boundaries and group small chunks, sized from the total and the worker count | **Recommended.** It balances any layout and keeps chunk storage unchanged. Sparse-driven walks (I7) and Relations already work this way. |
| E | Per-entity dynamic scheduling | **Rejected.** The per-item overhead is far above a tight loop body. |

## 4. Recommended design: parallel walks by entity range

### 4.1 Two phases

**Phase 1, on the calling thread, before any worker runs.** For each matching archetype, in the view's archetype order, and each chunk, in index order:

1. Skip empty chunks.
2. Decide the **visit verdict** with the same code the serial walk uses:
   - Table path: `ChangeChunkPasses` and the "required column fully disabled" test from `VisitChunkTable` (`:1565-1596`).
   - Storage path: `ChangeChunkPassesStorage` and `BuildChunkFilter` (`:2706-2714`).
   Phase 1 builds its verdict from these same predicates; the only new one is `AnyRequiredFullyDisabled`, the disabled-count test that `ResolveOneRequired` (`:1395-1404`) already applies. The serial loops are not edited (I6). The serial/parallel parity tests (S2) pin the two walks to the same answers.
3. If the chunk is visited, **stamp it now** with the same stamp the serial walk applies (`StampChunkForYields` for the Table paths, `StampVisit` for the storage path). These are plain stores (`Par = false`): no worker is running yet.
4. Record `{archetype, chunkIndex, count}`.

**Phase 2, on the workers.** Each work item walks its ranges with chunk-level verdict and stamp **already done**. It still applies everything per entity: `Mut<T>` ticks, the deviation-5 optional marks, Universal `MarkWritten<Par>`, and per-entity change and enabled filtering.

This is what keeps I2 and I3 under range splitting. If two workers shared a chunk and each ran "reject, then stamp", one worker could stamp the column before the other read it for its change verdict. The second worker would then visit a chunk the serial walk rejects, and that outcome would depend on timing. Doing the verdict and the stamp once, before dispatch, removes the race, and removes the need for `Par` stamps on chunk versions.

### 4.2 The range plan

A new header, `Registry/ParallelPlan.hpp`, holds pure, independently testable code in `Astra::Detail`:

- `ParallelGrain(total, workers) = clamp(roundUp64(ceil(total / (workers * 4))), 256, 16384)`. That gives about four items per worker, so a dynamic scheduler can balance, while staying coarse enough that per-item overhead does not matter.
- **Split.** A chunk of `n` visited slots with `n > grain` becomes `p = ceil(n / grain)` ranges with step `roundUp64(ceil(n / p))`. Every range is at most `grain` entities, and every boundary inside a chunk is a multiple of 64.
- **Group.** Consecutive ranges are packed into one work item while the item stays at or below `grain`. Each item is a contiguous run of ranges, so many tiny chunks or archetypes become one item. Items may span archetypes.
- The plan is a flat range list plus item start offsets. Range coordinates are `uint32_t`; one chunk holds at most 1 MB / 1 B < 2^32 slots.

Worked example, the 100K `<Position>` chunks of section 1.2:

| W | grain | ranges | items | largest item | largest share | max / mean |
|---|---|---|---|---|---|---|
| 4 | 6272 | 28 | 21 | 5793 | 5.8 % | 1.22 |
| 8 | 3136 | 43 | 38 | 3008 | 3.0 % | 1.14 |
| 16 | 1600 | 72 | 68 | 1600 | 1.6 % | 1.09 |

**Why 64-entity alignment.** It matters for three reasons:
- Every bit-word set (disabled words, Sparse presence words, change-exclude words, group words) splits on whole words, so a range walk only offsets the word pointers by `begin / 64` and runs the existing `MatchingRunCursor` (`Registry/EnabledRuns.hpp:46-132`) on `end - begin` slots, with no change to the cursor.
- With cache-line-aligned columns (`Archetype/Archetype.hpp:327-339`), workers never write the same cache line of a data column.
- Entities 0-63 of any chunk stay in one item, which some existing SystemContext gate tests assume (`tests/System/SystemContextTest.cpp:970-977`).

**Thresholds.** These replace `AVG_ENTITIES_PER_CHUNK`, `MIN_CHUNKS_PER_THREAD`, `MIN_CHUNKS_FOR_PARALLEL` and `MIN_ENTITIES_QUICK_CHECK`. Run serially when any of these holds:
- there is no scheduler;
- `WorkerCount() == 1`;
- the matching entity count is below `kParallelMinEntities = 1024`, checked **before** phase 1 from archetype counts, as `quickCount` is today;
- the plan has fewer than 2 items.

The value 1024 equals today's `MIN_ENTITIES_FOR_PARALLEL`, which the Sparse-driven paths keep using (`:2114, 2139`). `ParallelFor` is called with `minBatch = 1`, since items are already sized.

**Determinism.**
- The plan depends only on the entity layout and `WorkerCount()`.
- The flat item order is the serial walk order: archetypes in view order, chunks in index order, ranges ascending.
- So deferred commands recorded per item sort into the same apply order the serial walk would give (I5). That order does not depend on how the work is cut, because each item's index increases along the walk and `recordSequence` increases inside an item.
- `ParallelForEachWithContext` returns the item count, and `SystemContext` reserves that many `iterationIndex` values, as it reserves chunks today.
- **What depends on the machine.** With the worker-relative grain (Q6 a), item boundaries depend on `WorkerCount()`, so the item index `w` a factory receives and the count `ParallelForEachWithContext` returns differ between a 4-core and a 16-core machine. The order in which deferred commands are applied at the flush does not: it is the walk order on every machine. Code must not store `w` or compare it across machines.

### 4.3 Range walkers, per path

| Path (today's code) | Phase-2 range walk |
|---|---|
| Unfiltered Table, no optionals, untracked (`Archetype::ForEachChunkStamped`, `Archetype/Archetype.hpp:867, 2199-2219`) | New `Archetype::ForEachRange<Cs...>(chunkIndex, begin, end, fn)`: the `ForEachImpl` loop from `begin` to `end`, no stamp. |
| Unfiltered Table with optionals or tracked yields (`ParallelForEachChunkWithOptional`, `:1225-1270`) | The same body over `[begin, end)`, with no `StampChunkForYields` call. It calls the existing `InvokeEntityCallbackFiltered` (`:1452-1480`), which already walks `[begin, end)` and compiles its enableable-optional test away when the view has no enableable optional. The serial `InvokeEntityCallback` (`:1360-1387`) is not changed. |
| Filtered Table (`VisitChunkTable`, `:1553-1654`) | A new `VisitRangeTable`, with no change reject, no Tier-2 reject, no stamp. Chunk word sets (disabled words) are offset by `begin / 64`. The per-entity change tier scans **only** `[begin, end)` into a per-range scratch of `(end - begin + 63) / 64` words indexed from 0 (exact because `begin % 64 == 0`). Tier 1 (no words) is one call over the range. |
| Storage path: Universal member (`VisitChunkStorage`, `:2771-2784`) or Sparse argument with an archetype driver (`VisitChunkStorageInline`, `:2794-2808`) | A range form of `BeginStorageChunk`: `BuildChunkFilter` is re-run for the words (its verdict is asserted true in Debug) and its word pointers are offset by `begin / 64`; the change-exclude words go into a per-range scratch of `(end - begin + 63) / 64` words indexed from 0; the walk state carries `lo` so `Fetch::At(e, lo + i)` keeps absolute indices. The chunk-level `StampVisit` is skipped; `FetchAndStampEntity` still runs its per-entity stamps with `Par = true`. |
| Sparse-driven (`ParallelSparseDriven`, `:2111-2125`) | Unchanged (I7). |

**Trap: the per-entity change tier must scan only its own range.** Another worker's `Mut<T>` writes the ticks of its own entities while this worker builds its exclude mask. Scanning the whole chunk would be a data race, and the verdict for the other range would depend on timing.

**Accepted cost: group words are rebuilt per range.** `BuildChunkFilter` builds the `Any`/`OneOf` group words over the whole chunk, so a chunk split into `p` ranges builds them `p` times (once per range, plus once in phase 1). That is about one word operation per entity of the chunk per range, small next to the walk, and it keeps `BuildChunkFilter` unchanged. A range-limited group builder is a later optimisation if `BM_ParIter_*` shows it.

**Trap: the existing `Stamp` template flag mixes two things.** The design splits it. Chunk-level stamping happens in phase 1 only. Per-entity marks happen in phase 2 only. A range walker must keep per-entity marks on while chunk stamps are off.

**Defensive bounds, as today.** A worker re-reads `chunks[chunkIndex]` and clamps `end` to `GetCount()`; an out-of-range chunk is skipped. A structural change inside a parallel body is a misuse and a data race (section 4.6). The clamp keeps a Release build from walking past the chunk, as the existing `chunkIndex >= chunks.size()` checks do (`:1196, 1217, 1235`).

### 4.4 Change detection

- Chunk verdict and coarse stamp happen in phase 1 (section 4.1), once per chunk, before any body runs. That is the serial rule (I2, I3) applied up front. A visited chunk is stamped even if all of its ranges then turn out to hold no matching entity (Ruling B: the per-entity tier is "visited, not rejected").
- `now = CurrentTick()` is read once on the caller and passed to the workers. Today every chunk reads it, which gives the same value because the tick cannot advance during a walk.
- `Mut<T>` per-entity marks: disjoint, unchanged.
- **Untracked Universal `U` in `Changed<U>` and yielded mutable: walked serially.** Its per-entity change tier reads the page version (`ExcludeNotNewerStorage`, `:2332-2342`), which the walk's own `MarkWritten<Par>` bumps for every visited entity. Pages are indexed by entity id, not by chunk, so neighbouring ranges share pages, and under ranges that read-versus-bump becomes a common timing-dependent answer (today it needs two chunks that share a page). Whether a view has this shape is known after `BuildStoragePlan` (`m_kinds[PlanIndex<U>] == StorageKind::Universal`, `U` untracked, `U` in a change term, `U` a non-const yield). Such a view runs serially: `ParallelForEach` calls `ForEachSince`; `ParallelForEachWithContext` builds one sub-context (`factory(0)`), runs `ForEachSince` with it, and returns 1. The answer is then exactly the serial one. Writing `U` through `Registry::GetComponent<U>` from a body of a view with `Changed<U>` re-creates the race and is documented as unsupported.
- **The no-scheduler `ParallelForEachWithContext` changes order slightly.** It now runs phase 1 for every chunk before any body, then walks the items in order. Today it decides and stamps chunk by chunk, interleaved with the bodies. So an owner-thread `Modified<T>` in a body can no longer make a later chunk pass `Changed<T>` in the same call. `ParallelForEach` below the threshold or without a scheduler still calls the serial `ForEachSince`, unchanged. Documented in the README and in `ParallelForEachWithContext`'s comment.

### 4.5 Enableable components

- Disabled words are read-only during a walk. `SetEnabled` is an owner-thread immediate mutation (`Registry/Registry.hpp:854-857`), so it is not allowed in a parallel body. Offsetting the word pointers by `begin / 64` is exact because boundaries are 64-aligned.
- The Tier-2 skip (a required column fully disabled in the chunk) moves to phase 1, so such chunks are never dispatched and do not count toward the grain.
- Tier 1 (all enabled) is decided from the chunk's disabled counts, as today. That is conservative per range: a range with no disabled bits in a chunk that has some takes the run path and is still correct.
- `IncludeDisabled<T>` is unchanged: no words for that term.

### 4.6 Storage policies

- **Sparse members** are walked through presence words and fetched by entity (`Fetch::At`, `:2376-2392`), so range splitting changes nothing for them except the pointer offset. The untracked-Sparse coarse stamp (`StampSparseCoarse`) belongs to the chunk-level `StampVisit`, so it moves to phase 1 and stops being a shared write during the walk.
- **Universal members:**
  - `MarkWritten<Par>` stays per entity in phase 2.
  - A view that yields a Universal type keeps the storage walk.
  - A Universal type used only as a filter (`With<U>`, `Not<U>`, groups) is decided per walk in `BuildChunkFilter`.
- **Range-for iterator hooks** (`IterChunkMask`, `:2908`) are not involved: range-for has no parallel form.
- **Debug guard.** Both parallel entry points capture the structural and sparse counters after `EnsureArchetypes`/`ResolveStores` and assert after `ParallelFor` returns, with the `ForEachBody` message naming `ParallelForEach`. As in `ParallelExecutor` (`System/SystemExecutor.hpp:125-152`), this is best effort: a structural change from a worker is a data race whether or not the assert fires.

### 4.7 Other touch points

- `ParallelForEachWithContext` and `SystemContext::ParallelForEach`: "one sub-context per chunk" becomes "one sub-context per work item". The banding note keeps working with the returned item count.
- `Commands/Command.hpp:66`: the comment becomes "work-item index under ParallelForEach".
- `Registry/Relations.hpp`: no change. Its `MIN_ENTITIES_FOR_PARALLEL = 1024` (`:32`) stays.
- `System/SystemExecutor.hpp`: no change. A view walked from a system in a parallel group calls `ParallelFor` from a worker. The Mosaic contract allows nested calls, and the reference pool inlines them (`tests/Support/TestWorkerPool.hpp:54-61`), so phase 1 and the walk then run on that worker.
- **Registry write calls from a parallel body (Q10, recommended b).** A body that calls non-const `Registry::GetComponent<T>(e)`, `Modified<T>(e)` or `SetIfNeq` on its **visited** entity stamps that entity's chunk column version. Today the stamp is a plain store and only one worker touches the chunk; with ranges, two workers can stamp the same column at once, which is a data race (TSan reports it, and the C++ model makes it undefined), even though both store the same `now`. The recommended fix is narrow:
  - The Registry-side column stamp (`ArchetypeManager::GetComponentMut` and `ArchetypeManager::MarkWritten`, `Archetype/ArchetypeManager.hpp:650, 669`) stores with `StoreTickRelaxed` (`Core/Tick.hpp:42-45`), with no check-before-store. On x86-64 and ARM64 a relaxed store is the same single `mov`/`str` as the plain store, so the `BM_GetComponent`, `BM_GetMultipleComponents` and `BM_Storage_RandomGet_*` rows should not move; the S4 gate confirms it.
  - The Registry-side column-version reads for an untracked type (`Registry::IsChanged` / `IsAdded`, `Registry/Registry.hpp:808, 828`) use `GetColumnVersion<true>` (a relaxed load, also a plain `mov`), so a body may query its visited entity while another worker stamps.
  - The same plain stores exist today for the Universal page version (`UniversalColumn::MarkWritten<false>`, reached from `Registry::MarkStoreWritten`) and the Sparse coarse version (`StampSparseWrite<false>`). They are already shared across chunks today, so they are a pre-existing race of the same kind; the same one-line change (call the `Par = true` arm from `MarkStoreWritten`) closes them, and the plan does it in the same task.
  - The view-internal stamp templates and the serial loops are not changed (I6).
  - `SetEnabled` stays an owner-thread call: it updates the chunk's `disabledCount`, a read-modify-write shared by every entity of the chunk, which no single relaxed store makes safe.
  - Structural calls stay forbidden (Debug guard, section 4.6).
- **Contract text for the README threading section.** A parallel body may write the components the view yields, through the yielded references, and may call non-const `GetComponent<T>`, `Modified<T>` and `SetIfNeq` **on the entity it is visiting** (and only that entity). `SetEnabled`, structural calls, and Registry writes to any other entity are owner-thread calls: record them into `sub.Commands()` or a `CommandBuffer`. If the owner picks Q10 (a) instead, the README lists `GetComponent<T>` (non-const), `Modified<T>` and `SetIfNeq` explicitly as owner-thread calls, because `GetComponent` is the one most bodies would reach for.

## 5. The chunk-span API

### 5.1 Surface

```cpp
// View<QueryArgs...>, beside ForEach / ParallelForEach:
template<typename Func> void ForEachChunk(Func&& func);
template<TickContext Ctx, typename Func> void ForEachChunk(const Ctx& ctx, Func&& func);
template<typename Func> void ParallelForEachChunk(Func&& func);
template<TickContext Ctx, typename Func> void ParallelForEachChunk(const Ctx& ctx, Func&& func);
// SinceView gains ForEachChunk / ParallelForEachChunk.
// static constexpr bool SupportsChunkSpans: true when every yielded type can be a span (section 5.3).
```

The callback is invocable as `func(std::span<const Entity> entities, std::span<Y>... columns)` or as `func(std::span<Y>... columns)`. The leading entity span is optional, like `ForEach`'s leading `Entity`. The column spans come in the view's yield order: first each required `R` as `std::span<R>`, keeping `const`; then each `Optional<O>` as `std::span<O>`, which is empty when the chunk's archetype lacks `O`. Every non-empty span has the same `size()`.

```cpp
registry.CreateView<Position, const Velocity>().ForEachChunk(
    [](std::span<Position> pos, std::span<const Velocity> vel)
    {
        for (size_t i = 0; i < pos.size(); ++i) { pos[i].x += vel[i].x; pos[i].y += vel[i].y; }
    });
```

A `Changed<T>`/`Added<T>` view refuses the tick-less overloads at compile time, with the same message as `ForEach` (`:189-193`).

### 5.2 The delivery unit is a run

One call covers one **maximal contiguous run of matching entities inside one chunk**.
- With no per-entity filter in force, a visited chunk is one call (serial) or one call per range (parallel).
- When filters leave holes, the chunk is delivered as several calls, one per run: disabled required components, the per-entity tier of a tracked `Changed<T>`/`Added<T>`, Sparse presence for `With<S>`/`Not<S>`/`Any`/`OneOf`, or a Universal membership term.
- A yielded Universal type also cuts runs where its element addresses stop being contiguous (section 5.3).
- So every element of every span is a matching entity, and the user never sees a mask. A badly fragmented chunk degrades to short calls, never to wrong answers.
- Calls come in serial walk order: archetypes in view order, chunks ascending, runs ascending.
- In parallel, each work item delivers its ranges' runs in order, on one worker. Run boundaries then also fall at range boundaries, which are multiples of 64.

### 5.3 Storage policies

| Member | Rule | Why |
|---|---|---|
| Required or `Optional` Table type | span into the chunk column | contiguous per chunk |
| Required or `Optional` **tag** (empty type) | **compile-time error**: "a tag has no data to span; filter with With<T>" | `GetComponentArray<Tag>()` is null |
| Required or `Optional` **Sparse-trait** type | **compile-time error**: "Sparse data is not stored in chunks; use ForEach, or filter with With<S>/Not<S>" | dense order is not chunk order |
| Sparse type in `With`/`Not`/`Any`/`OneOf` | allowed; filters runs through presence words | presence is chunk-aligned |
| Yielded type declared **Universal** by this registry | **runs are cut where its element addresses stop being contiguous** (Q4 d): the span covers entities whose elements sit at consecutive addresses in one page. A non-const Universal yield is marked per entity with `MarkWritten<Par>`, as `ForEach` does. An `Optional<U>` also cuts where `U`'s presence changes, and its span is empty over the absent runs. | Universal is a registry `Config` choice, unknown at compile time. Pages are indexed by entity id, so entities created together usually sit together; after recycling, spans shrink, down to length 1, but stay correct |
| Universal type as a filter only | allowed; decided per walk as in `BuildChunkFilter` | |

A chunk-span view is always walked by archetype, never by a Sparse driver: it yields no Sparse type, and a Sparse filter only removes runs.

### 5.4 Change detection

- Chunk verdict and coarse stamp follow `ForEach` exactly: a rejected chunk is neither delivered nor stamped, and a visited chunk stamps every non-const yielded column (required columns, and present optionals).
- **A non-const change-tracked `T`** cannot be marked per write through a raw span. Recommended (Q3): before the call, mark `changed = now` for **every entity of the delivered run**. That is one store per entity per tracked column, plain because the entities are disjoint. It gives false positives (an entity in the run that was not written reads as changed) but never false negatives, the same trade `Mut<T>`'s implicit `T&` conversion already makes (`Registry/Query.hpp:480-487`). Request `const T` for a read-only pass that marks nothing.
- A non-const tracked `Optional<O>` that is present is marked the same way (the deviation-5 rule).

### 5.5 Enableable components

- A required enableable `T` without `IncludeDisabled`: disabled entities split runs and are never delivered.
- `IncludeDisabled<T>`: delivered regardless, with no split.
- `Optional<O>` with an enableable `O`: **compile-time error in this version** (Q5). The message: "a disabled element would sit inside the span; require O (disabled entities are skipped), use IncludeDisabled<O>, or use ForEach".

### 5.6 How it is built

Per visited chunk or range, one **out-of-line** helper, `BuildRangeMatchWords(archetype, chunk, lo, hi, since, words&) -> bool allMatch`, builds the range's match words from the same word sets the per-entity walks use, through `Detail::WriteMatchWords` (`Registry/EnabledRuns.hpp:190-197`). The helper never sees the user's functor (I6). The inlined part walks the runs with `MatchingRunCursor`, builds the spans and calls the functor. When the view yields a Universal type, the inlined part further cuts each run: it resolves the element pointer of each entity (`UniversalColumn::Get`) and starts a new call where a pointer is not the previous one plus one element. The serial `ForEachChunk` is phase 1 and phase 2 applied chunk by chunk; `ParallelForEachChunk` is the section 4 plan with this per-range body.

### 5.7 Options considered for the API

- **Shape.**
  - (a) Positional spans, as above. **Recommended**: it mirrors `ForEach` and needs no template keyword in generic lambdas.
  - (b) A `ChunkSpan` object with `Get<T>()`.
  - (c) DOTS-style: the whole chunk plus an enabled mask. (c) moves filter handling onto every user loop.
- **Holes.**
  - Runs (recommended).
  - The whole chunk plus a mask.
- **Universal yields:** see Q4.

## 6. Benchmarks and evidence

### 6.1 Work-distribution metrics (primary evidence)

Wall-clock timings on this PC are unreliable right now: Claude-session benchmarks land on E-cores. The primary evidence is therefore how the work is cut, which is deterministic:

- **Units.** A unit is one `ParallelFor` sub-range call. Report the number of units, the entities in the largest unit, `max_share = max / total`, and `max_over_mean`.
- **Lanes.** Report entities per worker id, max over mean. This depends on the run and is reported, never gated.
- **How it is measured.** A test-support `RecordingScheduler` (`tests/Support/WorkDistribution.hpp`) wraps any scheduler, or runs inline with a configurable `WorkerCount()`, and records every `(begin, end, worker)` call. The probe runs `ParallelForEachWithContext` with a factory that returns the item index and a body that counts entities per item. Each recorded sub-range's entity total is the sum of its items. This works on today's code (items are chunks, units are 4-chunk batches) and on the new code, so the same probe gives the before and after numbers.
- **In the benchmarks.** The probe runs once per benchmark, outside the timed loop, on a second registry populated by the same function. It publishes `units`, `max_share` and `max_over_mean` as Google Benchmark counters.

### 6.2 Existing rows that show the imbalance

`BM_ParallelIterateSingleComponent`, `TwoComponents`, `ThreeComponents` and `FiveComponents` at 10K and 100K (`benchmark/Benchmark.cpp:647-835`, registered at `:1342-1347`). `TwoComponentsHalf` shows it at 50K matching. `TwoComponentsOne` is a serial-fallback control. These rows get the distribution counters.

### 6.3 New rows (prefixes `BM_ParIter_` and `BM_ChunkSpan_`)

- `BM_ParIter_Skewed/N`: one archetype grown one entity at a time to N, plus 32 small archetypes of 100 entities. Many tiny chunks next to one huge one.
- `BM_ParIter_HeavyBody/N`: `<Position, Velocity>` with about 200 ns of arithmetic per entity. The existing rows have a one-store body, so they are memory-bound and hide scheduling gains.
- `BM_ParIter_HalfDisabled/N`: a required enableable component with every other entity disabled (filtered Table path, Tier 3).
- `BM_ParIter_ChangedTracked/N`: a `Changed<TrackedType>` view after writing 10 % of the entities (per-entity change tier on ranges).
- `BM_ChunkSpan_TwoComponents/N` against `BM_IterateTwoComponents`: a serial span loop the compiler can vectorize.
- `BM_ChunkSpan_ParallelTwoComponents/N` against `BM_ParallelIterateTwoComponents`.
- Sizes 1K, 4K, 10K, 100K and 1M for `BM_ParIter_*`, to see the serial cutoff.

### 6.4 Measurement protocol

- **Distribution counters (S1).** Gated in tests, not benchmarks: the plan's distribution tests assert S1 on fixed layouts with the inline `RecordingScheduler` at W = 4, 8 and 16.
- **Timings.**
  - Dist build, the existing flags.
  - Run within machine-mode's budget (`D:\dev\web\Creasora\.claude\tools\machine-mode\machine-mode.status.json`).
  - `--benchmark_repetitions=9`, medians reported.
  - Speedup is judged as the ratio of `ParallelIterate*` to the matching serial `Iterate*` row in the same run. A ratio from one run is more stable on a loaded desk than absolute numbers.
- **The regression gate (S4)** runs `benchmark/s4_gate.ps1` against `453fcdb`. It gains a `-BranchOnlyPattern` parameter (default `'^BM_Storage_'`) so the new rows do not fail the "branch-only row" check. Gate verdicts need a quiet window, which the owner schedules.

## 7. Risks

- **R1 Serial regression** (I6). The design leaves the serial loops untouched: the range walkers are new functions (`Archetype::ForEachRange`, `VisitRangeTable`, `BeginStorageRange`) that reuse existing predicates and the existing `InvokeEntityCallbackFiltered`, which already takes `[begin, end)`. Mitigation: the S4 gate on the serial rows. The cost is some duplicated setup code, held together by the parity tests (S2).
- **R2 A missed shared write.** Any chunk-level write left in phase 2 is a race. Mitigation: the `Stamp` split (section 4.3), the parity matrix (S2), the TSan lane (S3) and a review focused on stamps.
- **R3 Phase 1 cost on the caller.** It is O(visited chunks x terms), plus O(words) per chunk for `BuildChunkFilter` on the storage path. That is negligible next to the walk, but it is serial work. Mitigation: the `BM_ParIter_ChangedTracked` row, where most chunks are rejected.
- **R4 Behaviour change for `SystemContext` users** who assumed one sub-context per chunk. No test or Arcane code relies on chunk identity (checked: Arcane uses `ParallelForEach` only in two tests, `Tests/ArcaneTests/src/JobSchedulerTest.cpp:45`, `RuntimeTest.cpp:98`). Documented in section 4.7.
- **R5 Universal page-version read during the walk** (section 4.4). The one view shape that hits it (untracked Universal `U` in `Changed<U>` and yielded mutable) runs serially, pinned by a parity shape. A body writing `U` through the Registry in a `Changed<U>` view stays unsupported.
- **R6 The relaxed Registry stamp costs something** (Q10 b). It should compile to the same instruction, but an atomic store can stop the compiler from merging or moving stores. Mitigation: the S4 gate on `BM_GetComponent`, `BM_GetMultipleComponents` and `BM_Storage_RandomGet_*` rows; if they move, fall back to Q10 (a) for the column stamp.
- **R7 Item boundaries depend on the core count** (section 4.2). Flush order does not. A user who stored `w` would see it differ between machines; documented.

## 8. Open questions for the owner

Each has a recommendation; the plan assumes the recommendation until told otherwise.

- **Q1 Callback shape of `ForEachChunk`.**
  - (a) Positional `std::span`s, optional leading entity span. **Recommended.**
  - (b) A `ChunkSpan` object with `Get<T>()` and `Count()`.
  - (c) The whole chunk plus an enabled mask, DOTS style.
- **Q2 Unit of delivery.**
  - (a) Maximal matching runs, no mask exposed. **Recommended.**
  - (b) The whole chunk plus a match mask.
- **Q3 Non-const change-tracked `T` in a span.**
  - (a) Mark every entity of the delivered run as changed. **Recommended.**
  - (b) Compile-time error; tracked types only as `const T` in spans.
  - (c) Hand out the span plus an explicit `MarkChanged(i)` helper, with no automatic marks.
- **Q4 A yielded type that this registry declares Universal.** **One-way decision:** it fixes the return type of `ForEachChunk` (`void` under d, `Result<void, QueryError>` under a), which cannot change later without breaking callers.
  - (a) Return `Err(QueryError::NoChunkColumn)` and log a warning; visit nothing. Needs a new `QueryError` value and makes every caller handle a result.
  - (b) `ASTRA_ASSERT` in Debug, a silent no-op in Release.
  - (c) Gather each run into a scratch span and scatter it back. Slow, and it breaks pointer identity.
  - (d) Cut runs where the Universal elements' addresses stop being contiguous; mark non-const Universal yields per entity with `MarkWritten<Par>`. `ForEachChunk` returns `void`, needs no new `QueryError` value, and accepts every registry; the worst case is spans of length 1, which is still correct. **Recommended.** I found no flaw: the cut needs one page lookup per entity, the same cost `ForEach` pays for a Universal yield.
- **Q5 `Optional<O>` with an enableable `O` in a span.**
  - (a) Compile-time error in this version. **Recommended.**
  - (b) Split runs where `O`'s enabled state changes, and give an empty span over the disabled runs.
- **Q6 Grain policy.**
  - (a) Worker-relative grain, `clamp(roundUp64(N / 4W), 256, 16384)`. **Recommended.**
  - (b) A fixed grain (for example 2048), the same on every machine.
  - (c) (a) plus a `Registry::Config` override.
- **Q7 `SystemContext::ParallelForEachChunk`**, which would hand each work item a sub-context.
  - (a) Defer to a later step. **Recommended.**
  - (b) Include it now.
- **Q8 Public work-distribution introspection** (for example `View::DescribeParallelWork()` for AstraStudio).
  - (a) No: keep the planner in `Astra::Detail` and the probe in test support. **Recommended.**
  - (b) Add a public read-only API now.
- **Q9 The Sparse-driven parallel split.**
  - (a) Keep the fixed 1024-entry items. **Recommended:** already balanced, and pinned by tests.
  - (b) Move it to the worker-relative grain.
- **Q10 Registry write calls (`GetComponent<T>` non-const, `Modified<T>`, `SetIfNeq`) on the visited entity inside a parallel body.**
  - (a) Document them as unsupported: owner-thread calls only, with `GetComponent<T>` named explicitly.
  - (b) The Registry-side column stamp stores with `StoreTickRelaxed` (no check-before-store), the Registry-side column-version reads load relaxed, and `MarkStoreWritten` uses the `Par` arms for the Sparse coarse and Universal page versions. Safe on the visited entity; `SetEnabled` stays owner-thread only. Confirmed by the S4 gate on `BM_GetComponent`, `BM_GetMultipleComponents` and `BM_Storage_RandomGet_*`. **Recommended:** `GetComponent` in a body is too common to forbid, and the store compiles to the same instruction.

## 9. What this design decides, and why

- **Phase-1 stamping on the caller instead of `Par` stamps in workers.** Workers sharing a chunk would make the change verdict depend on timing (I3). Stamping once before dispatch is both simpler and cheaper.
- **64-entity boundaries.** Word-exact filtering with no new cursor code, no shared data cache lines between workers, and existing SystemContext tests stay true.
- **Items may span chunks and archetypes.** Otherwise a layout with many tiny archetypes produces thousands of near-empty items.
- **`minBatch = 1`.** Items are sized by the planner. Letting the scheduler group them again would bring back the problem this design removes.
- **Sparse-driven and Relations walks unchanged.** They are already range-based.
- **Chunk-span delivery by run.** The guarantee "every element is a match" is what makes a span safe to hand to a SIMD loop.
- **Per-range scratch sized to the range.** `(hi - lo + 63) / 64` words indexed from 0, not a whole-chunk buffer with an offset: less memory to zero per range, and no index that can point into another range's words.
- **The `Changed<U>` Universal shape runs serially** rather than adding a parallel-safe page-version snapshot. It is rare, and serial gives the exact answer.

## 10. Delivery

Two pull requests, each reviewed and merged on its own:

- **PR A, balance fix** (plan Tasks 1-6, including the Q10 stamp change). Review gate: an opus whole-branch review focused on shared writes, the TSan and ASan lanes green, the S4 gate on serial and `Get*` rows in a quiet window, and the owner's go-ahead to merge.
- **PR B, span API** (plan Tasks 7-8, plus the `BM_ChunkSpan_*` rows). Starts after PR A is merged. Its own gate: an opus review of the API and its compile-time messages, the TSan lane on the span tests, and the owner's go-ahead. Q1-Q5 must be answered before it starts; Q4 is one-way.
