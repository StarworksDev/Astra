# Astra lane step 3 (hot id, no component cap) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Astra stops having a component-type ceiling. `MAX_COMPONENTS` (128 shipped, 192 in the test binaries) is deleted. A constexpr `kHotComponentThreshold` = 256 becomes a fast path: ids below it keep today's O(1) bit, column and edge lookups, and ids at or above it ("cold" ids) work through compact, pay-for-what-you-use structures. Registration refuses only `INVALID_COMPONENT` (65535). Pure-table hot paths stay within 2% of the base.

**Architecture:** This is upstream-first work in the Astra repo, on a branch stacked on step 1 (`feat/astra-entity-32x32`). The work goes in this order:
1. Add the two benchmark rows the gate needs, then change the archive's archetype record so that it no longer depends on the build's mask width (decision Q1).
2. Give `ComponentMask` a hot bitmap of 256 ids plus a spill bitset for cold ids.
3. Add one pointer-stable id-indexed table (`ComponentIdTable<T>`) and move the registry-wide per-id arrays onto it.
4. Size per-archetype storage to what the archetype has: compact column list, hot reverse index, chunk column table, and edges.
5. Move the per-registry stores (`ComponentStorage`, `ResourceStorage`, `Debug::Inspector`) off fixed arrays.
6. Delete the ceiling itself, the guards and the loops that use it, and the premake test define.
7. Add a test binary in which most types are cold, then run the benchmark gate.

Until step 6 every task keeps a temporary `id >= MAX_COMPONENTS` refusal at the registration points, so no id the old arrays cannot hold ever reaches them. The suite stays green after every task.

**Tech Stack:** C++20 header-only. premake5 (pinned in `scripts/premake.lock`). GoogleTest. Google Benchmark (`AstraBenchmark`). GitHub Actions through `scripts/build.{sh,ps1}` and `scripts/run-tests.{sh,ps1}`.

**Spec:** Astra lane spec `docs/superpowers/specs/2026-10-09-astra-1.0-lane-design.md`, section 5 (lines 201-322), section 3.3 (format versions), section 4 items 5 and 6, section 10 (Arcane consumption), section 11 (exclusions) and section 12 (risks 3, 8, 9, 12, 13; rulings 11-14 and 22-23). Read section 5 in full before Task 1. Section 5.3's line numbers were taken at `052a42f` and are stale; the citations in this plan replace them.

**Calls this plan makes (the planner's, each open to the owner's veto):**
- The archive's archetype record drops its mask words. Q1 decides whether that changes v7 in place (b, the default the tasks build, valid while step 1 is neither merged nor vendored) or bumps to v8 (a). One constant switches between them.
- Archives older than the new record are read with a fixed legacy mask width, `ASTRA_LEGACY_ARCHIVE_MASK_WORDS` (default 2, the shipped 128-id build). AstraTestLegacy defines 3, because its checked-in blobs were written by a 192-id build (Q2).
- The gate gets two rows the spec's list misses: typed creates (`BM_CreateEntitiesTyped`) and archetype transitions (`BM_ArchetypeTransition`). The spec's create rows make empty entities and never touch the archetype-map hash and compare that a 4-word mask slows down (Task 1, Task 11).
- `kHotComponentThreshold` is the only place the threshold's value is written (`ComponentIdTable`'s page size is defined from it); tests name ids relative to it, so Q6 (256 or 128) stays a one-line switch.
- The registry-wide id-indexed arrays use one paged table (`ComponentIdTable<T>`: an inline hot page of 256 slots plus lazily allocated pages of 256 behind a fixed directory of atomic pointers), not a sorted vector or a hash map. This differs from the spec's wording "sorted structure or hash" (section 5.1) and "spill maps" (section 5.3 D), for the reason given in Q3.
- The per-archetype compact column table **is** the `columns` vector, already sorted by id. There is no second copy. Spec section 5.2 lists a "compact idToColumn" and the sorted columns as two rows; they hold the same information.
- The chunk's column table is one allocation with the chunk object (trailing storage), the spec's second option (section 5.2 table, "one allocation owned by the chunk"). It is not carved in the chunk arena, so the capacity and layout math in `Archetype::ComputeLayoutBytesForCapacity` does not change (Q4).
- Cold paths are tested end to end in a new variant binary, AstraTestCold, whose global environment mints ids up to 255 before any test runs. In AstraTest itself, cold ids are reached only through raw ids (`InstallOwned`, hand-built masks and metadata), so its coverage does not depend on test order (Q5).

**Citations:** all lines are from `feat/astra-entity-32x32` at `3bda34b`, the tip step 3 starts from (step 1 rebased onto `7bf7fa6`; its `include/`, `tests/`, `benchmark/`, `scripts/` and `premake5.lua` are identical to `453fcdb`, where they were first read). Re-read every line before editing. If Task 1 finds the base has moved, re-grep before each task: the grep commands are given with each task.

## Global Constraints

- `ComponentID` stays `uint16_t`. `INVALID_COMPONENT` (`include/Astra/Component/Component.hpp:15`) is the only refused id. `TypeContext::GetOrAssignComponentID` (`include/Astra/Core/TypeContext.hpp:106-151`) already returns it when the counter would pass 65534 (`:141`). It does not change.
- `inline constexpr ComponentID kHotComponentThreshold = 256;` lives in `Component.hpp`. It is a fast path, not a maximum. An id equal to it is legal. It is not configurable by macro (spec section 8.2: step 3's threshold is compile-time).
- Tests never write the threshold as a literal. With `H = kHotComponentThreshold`, a test id below 1000 and at or above 128 in this plan stands for an expression of `H` with the same role, and is written that way in code: `255` = `H - 1`, `256` = `H`, `300` = `H + 44`, `301` = `H + 45`, `511` = `H * 2 - 1`, `512` = `H * 2`, `700` = `H * 2 + 60` (some id in the third page), `767` = `H * 3 - 1`. Every other hot raw id in a test is below 128; ids of 1000 and above stay literal. Then Q6 (256 or 128) changes one line.
- The name `MAX_COMPONENTS` is deleted, with no alias. A stray `-D ASTRA_MAX_COMPONENTS` is not read by anything. **This is a breaking header change for any consumer that names `MAX_COMPONENTS`, `ComponentMask::WORD_COUNT`, `ComponentMask::Data()`, `ArchetypeColumnMeta::idToColumn` or the old array members.** Arcane names none of them in code (checked at Arcane `main` `a12f33e6`: its only use of the touched API is `ComponentRegistry::ForEachComponent`, whose signature does not change); its `PluginABI.hpp:699-700` comment mentions `trackedColumns[MAX_COMPONENTS]`.
- The mask bit of a hot id equals the id. Cold ids are never bits in the hot bitmap.
- Only table components are bits in an archetype mask (step 2's rule). Step 3 does not put sparse or universal presence into the mask.
- The sparse-slot cap `ASTRA_MAX_SPARSE_COMPONENTS` (32, `Component.hpp:24-26`) is not raised and stays a separate cap.
- A `ComponentDescriptor*` returned by `ComponentRegistry::GetComponentDescriptor` stays valid until that id is unregistered, for every id, hot or cold (spec section 4 item 5, risk 8).
- `ArchetypeColumnMeta` is no longer trivially copyable after Task 6. A byte copy of it is a bug.
- A hot-only archetype allocates no cold storage: no cold edge entries, no spill words in its mask, no cold pages.
- No Arcane files change in this plan. The Arcane sync is the owner's (Task 12 lists what it must do).
- Every CI leg stays green: Windows, Linux gcc and clang, macOS, no-RTTI, ASan+UBSan, TSan. Every test survives `--gtest_shuffle`.
- Heavy commands (builds, test suites, benchmarks) follow the shared-PC rule: read the machine-mode status file named in the owner's global instructions first and stay within its `budget` (`jobs`, `workspaceRuns`, `startFreeRamMb`), or run them through `lease run -- <command>` (`--kind test` or `--kind bench`). If the status is missing or more than a minute old, use 1 run and 8 jobs.
- Upstream PRs, pushes and merges need the owner's explicit go-ahead. Code comments are plain language and never cite tasks, reviews or ledgers.

## Review Focus

1. **A cached descriptor pointer that dangles when a cold id registers** (risk 8). Task 5's `SlotsArePointerStableAcrossInstalls` pins this for hot ids; Task 9's `DescriptorPointerSurvivesColdRegistration` holds `GetComponentDescriptor` pointers for a hot id and a cold id, installs 1000 more raw ids across at least four new pages, and checks both pointers still read the same descriptor. Run both under ASan.
2. **A lock-free reader racing a cold registration.** `RegisterComponent`'s warm path reads the per-id `registered` flag without the lock (`ComponentRegistry.hpp:61-63`). Today that is safe because the array never moves. After Task 5 the cold slot's page may be allocated by another thread at the same time. Task 4's `ConcurrentFindDuringGrowth` must pass under TSan.
3. **An archive misread across the record-format boundary** (risk 13). A record older than `kArchetypeCountRecordVersion` must be read with its mask words and a newer one without, never the reverse (Task 2, `ArchetypeRecord.*` in AstraTest, `LegacyFormat.V6*` and `LegacyGolden.*` in AstraTestLegacy). The archetype record is untrusted input: every count is bounded before allocation.
4. **The pure-table hot path paying for cold support.** In the shipped build the hot mask grows from 2 words to 4, so the archetype-map hash and compare on every typed create and every edge miss do twice the words; `ComponentMask::HasAll`, `ColumnOf` and `GetAddEdge` each gain one predictable branch (`id < H` or `spill.empty()`). The cold side must be out of line (`ASTRA_NOINLINE`), `Bitmap`'s SIMD path must cover all 4 words (Task 3), and `GetComponentPointer` must not gain a load (Task 7). Task 11's gate, with the typed-create and transition rows, is the check.
5. **A hand-built `ArchetypeColumnMeta` in a test that still writes the old fields.** After Task 6 the arrays are vectors. A test that sets `columnCount = 1` and writes `columns[0]` would index an empty vector. Task 6 converts every such site to `ArchetypeColumnMeta::FromDescriptors`, and `InitializeColumns` asserts `columns.size() == columnCount`.
6. **Cold-id determinism in tests.** Under `--gtest_shuffle`, which types are hot in AstraTest depends on order. No AstraTest test may assert that a TypeID-minted type is hot or cold; AstraTest reaches cold ids only through raw ids (decision D6). AstraTestCold fixes the split in its global environment and asserts it (Task 10). Reviewers check each new AstraTest test for this.

## Order, parallel work, reviews and owner steps

| Task | Needs | May run alongside | Review | Owner-only |
|---|---|---|---|---|
| 1 Base, baseline, gate rows, spec amendment | — | 4 | — | Q1 answer before Step 5 |
| 2 Archive record without mask words | 1 | 4 | **security** + senior | Q1, Q2 answers |
| 3 `ComponentMask` | 2 | 4 | senior (hot path) | — |
| 4 `ComponentIdTable` | 1 | 2, 3 | senior (concurrency) | Q3 answer |
| 5 `ComponentRegistry` on the table | 2, 4 | 6, 7, 8 | senior (concurrency, lifetime) | — |
| 6 Column metadata, `ColumnOf` | 3 | 5, 8 | senior (every hot path) | — |
| 7 Chunk column table, edges, scratch | 6 | 5, 8 | senior (memory safety) | Q4 answer |
| 8 Stores off fixed arrays | 4 | 5, 6, 7 | senior | — |
| 9 Delete the ceiling | 2-8 | — | senior | — |
| 10 AstraTestCold | 9 | — | standard | Q5 answer |
| 11 Benchmark gate | 10, and PR #14's View decision landed on the base | — | standard | quiet-machine window |
| 12 Docs, close | 11 | — | whole-branch review | push, PR, merge order, Arcane sync and ABI bump |

Tasks that "may run alongside" touch disjoint files, but each runs in its own worktree off the branch and merges back before the next dependent task starts. Task 6 is large; run it alone if the controller cannot review two senior tasks at once.

---

### Task 1: Base branch, baseline, gate rows and spec amendment

**Files:**
- Modify: `docs/superpowers/specs/2026-10-09-astra-1.0-lane-design.md` (already on the base).
- Modify: `benchmark/Benchmark.cpp`: two new benchmark functions and their registrations (Step 4).

**Interfaces:**
- Produces: branch `feat/astra-component-cap`, worktree `D:\dev\starworks\Astra-cap`, which every later task commits to; the recorded base commit `BASE`; the bench-only commit `GATE_ROWS` that Task 11 also applies to the base build.

- [ ] **Step 1: Confirm the base.** In the Astra repo, run `git rev-parse feat/astra-entity-32x32`. Expected: `3bda34b...`. (`3bda34b` is step 1 rebased onto `7bf7fa6`; `git diff --stat 453fcdb 3bda34b -- include tests benchmark scripts premake5.lua` is empty, so every citation in this plan holds.) If it differs, step 1 has moved on: record the new hash as `BASE`, re-run that `git diff --stat` against `3bda34b`, re-grep the lines each task names before editing, and tell the controller. Run `git status --short` in the base worktree; uncommitted changes there are not part of `BASE`.
- [ ] **Step 2: Branch.** `git worktree add -b feat/astra-component-cap D:\dev\starworks\Astra-cap feat/astra-entity-32x32`.
- [ ] **Step 3: Baseline.** Build Debug and Release (`scripts/build.ps1 Debug`, `scripts/build.ps1 Release`) and run `scripts/run-tests.ps1 <Config>` for both. Expected: all three binaries (AstraTest, AstraTestNarrow, AstraTestLegacy) pass. Record the test counts; later tasks compare against them.
- [ ] **Step 4: Add the two gate rows the spec's list misses.** The spec's create rows (`BM_CreateEntities`, `BM_CreateEntitiesBatch`, `Benchmark.cpp:173-206`) create empty entities, so they never build a `CreationMask` (`Registry.hpp:2877-2888`) or hash and compare it in the archetype map (`ArchetypeManager.hpp:1410-1414`). That is exactly where a 4-word hot mask costs. Add, beside `BM_AddComponents` (`:208`):
  - `BM_CreateEntitiesTyped`: in the timed loop, a fresh `Astra::Registry` and `count` calls of `registry.CreateEntity<Position, Velocity>()` (`Registry.hpp:160-161`, which goes through `PlaceDefault` and `CreationMask`). Registered `->Arg(10'000)->Arg(100'000)`.
  - `BM_ArchetypeTransition`: setup (timing paused) creates `count` entities with `Position` and `Velocity`; the timed part calls `registry.EmplaceComponent<Comp<0>>(e)` then `registry.RemoveComponent<Comp<0>>(e)` for every entity (`Comp<N>` is `Benchmark.cpp:44`). Each call is one edge lookup (`Archetype::GetAddEdge` / `GetRemoveEdge`) after the first. `SetItemsProcessed(iterations * count * 2)`. Registered `->Arg(10'000)->Arg(100'000)`.
  Build AstraBenchmark Release and run `--benchmark_filter=^BM_(CreateEntitiesTyped|ArchetypeTransition)/` once. Expected: both run and report. Commit this file alone: `bench: typed-create and archetype-transition rows for the lane step 3 gate`. Record the commit hash as `GATE_ROWS`.
- [ ] **Step 5: Amend the spec, following the owner's Q1 answer.**
  - Q1 (b), v7 changed in place (the default this plan builds): add to section 3.3, after the v7 body list: "v7's archetype record holds no mask words. Step 3 removed them before any v7 archive left the repo, because their number depended on the build's `MAX_COMPONENTS` and a cold id cannot be written in them (step 3 plan, decision Q1). v7 stays the lane's last bump." Add one line to section 5: "Archive: no format bump; v6 and older are read with `ASTRA_LEGACY_ARCHIVE_MASK_WORDS` mask words."
  - Q1 (a), v8: in section 3.3 and section 4 item 4, "v7, the lane's last format bump" becomes "v7 is the last bump for steps 1 and 2; step 3 bumps to v8 because the archetype record's mask words depended on the build (step 3 plan, decision Q1); steps 4 to 7 do not bump". Ruling A1 and every other "v7" that means "the current format" (step 5's unknown-type skip, ASNP's width triple in section 6.3) are re-read and amended to "v7 or later".
  Either way, add a ruling line in section 12 with the date of the owner's decision.
- [ ] **Step 6: Commit.** `docs(spec): lane step 3 archive decision -- <v7 archetype record holds no mask words | step 3 bumps to v8> (owner decision Q1)`

### Task 2: Archive — the archetype record stops carrying build-dependent mask words

> **Review:** security review (untrusted-input parsing) and senior implementer. Needs the owner's Q1 and Q2 answers.

The archetype record today starts with `ComponentMask::WORD_COUNT` words (`Archetype.hpp:916-919`): 2 in the shipped build and 3 in the test binaries, so archives are already not portable between the two, and a cold id cannot be written at all. The loader reads the same number of words (`:1046-1050`) and uses them only for their popcount (`:1181`); it rebuilds the real mask from the resolved descriptors (`:1158-1172`). The popcount only repeats `descriptorCount`, which the record writes anyway (`:939-940`), so it is no defence against crafted input. The new record drops the field entirely.

**Q1 decides which version carries the new record.** One constant switches it:
- **(b), the default this plan builds** (valid only while step 1 is neither merged nor vendored): `kArchetypeCountRecordVersion = 7`, `BINARY_FORMAT_VERSION` stays 7. The default 64/32 build then never reads a legacy mask record, because step 1's width gate refuses every archive older than v7 before any record is read.
- **(a)**, if step 1 is merged or vendored before step 3 lands: `kArchetypeCountRecordVersion = 8` and `BINARY_FORMAT_VERSION = 8`; also do the steps marked **(a) only**.

This task runs while `ComponentMask` is still `Bitmap<MAX_COMPONENTS>`; Task 3 changes only the legacy word helpers.

**Files:**
- Modify: `include/Astra/Serialization/BinaryArchive.hpp`:
  - Add, next to `BINARY_FORMAT_VERSION` (`:110`):
    ```cpp
    #ifndef ASTRA_LEGACY_ARCHIVE_MASK_WORDS
        #define ASTRA_LEGACY_ARCHIVE_MASK_WORDS 2u   // the shipped 128-id build
    #endif
    // First format whose archetype record carries no mask words.
    inline constexpr uint16_t kArchetypeCountRecordVersion = 7;
    // Mask words an archetype record holds in an archive older than kArchetypeCountRecordVersion.
    inline constexpr std::size_t kLegacyArchiveMaskWords = ASTRA_LEGACY_ARCHIVE_MASK_WORDS;
    static_assert(kLegacyArchiveMaskWords >= 1 && kLegacyArchiveMaskWords <= 4,
                  "ASTRA_LEGACY_ARCHIVE_MASK_WORDS must be 1..4 (ids 0..255)");
    static_assert(kArchetypeCountRecordVersion <= BINARY_FORMAT_VERSION);
    ```
  - The history comment (`:90-109`), on the v7 line: "the archetype record carries no mask words (their number depended on the build)". **(a) only:** `BINARY_FORMAT_VERSION = 8`, the constant above is 8, and the history gets a v8 line instead.
- Modify: `include/Astra/Archetype/Archetype.hpp`:
  - `Serialize` (`:913-919`): when `writer.GetVersion() < kArchetypeCountRecordVersion`, write `kLegacyArchiveMaskWords` words from `Detail::LegacyMaskWord(m_mask, w)`; if `!Detail::MaskFitsLegacyWords(m_mask)`, set the writer's error to `SerializationError::SizeMismatch` (the way `BinaryWriter.hpp:232` does) and return, never truncate. At or above that version write nothing; the record starts with the entity count.
  - Add `Detail::LegacyMaskWord(const ComponentMask&, std::size_t w)` and `Detail::MaskFitsLegacyWords(const ComponentMask&)` beside `MakeComponentMask` (`:45-51`). In this task they read `mask.Data()[w]` (0 past `WORD_COUNT`) and test the bits at or above `64 * kLegacyArchiveMaskWords`.
  - `Deserialize` (`:1046-1050`): only when `reader.GetVersion() < kArchetypeCountRecordVersion`, read `kLegacyArchiveMaskWords` words into a local array and keep their total popcount as `legacyCount`. Delete the local `ComponentMask mask`. The check at `:1181` runs only for those archives: `if (legacyCount != archived.size())`. Reword the CR-4 comment (`:1158-1167`): older records carry the saving run's mask words, used only for this count; the mask is always rebuilt from the resolved descriptors.
- Modify: `include/Astra/Archetype/ArchetypeManager.hpp:1057-1067`: `kMinBytesPerArchetype` stops being `constexpr`; its mask term is `kLegacyArchiveMaskWords * sizeof(uint64_t)` below `kArchetypeCountRecordVersion` and 0 otherwise. Update the comment.
- Create: `tests/Support/ArchiveRecord.hpp`, namespace `Astra::TestSupport`: `void WriteArchetypeMaskField(Astra::BinaryWriter& w, const Astra::ComponentMask& mask)`, which writes exactly what `Archetype::Serialize` writes for `w.GetVersion()` (nothing at the current version). Every hand-built archetype record in the tests calls it.
- Create: `tests/Support/RawDescriptors.hpp`, namespace `Astra::TestSupport`. It is not used by this task's tests; it lives here so that Tasks 5, 6, 7 and 9, which may run in parallel, all find it, and it mints no `TypeID`:
  ```cpp
  // A Position-shaped descriptor at a chosen id, with a hash no real type has.
  inline Astra::ComponentDescriptor RawDescriptor(Astra::ComponentID id, const char* name = "raw")
  {
      Astra::ComponentDescriptor d = Astra::ComponentRegistry::MakeDescriptor<Astra::Test::Position>(id, nullptr);
      d.id = id;
      d.hash = 0xC01D'0000'0000'0000ull + id;
      d.name = name;
      return d;
  }
  // Installs RawDescriptor(id) for each id, the way ComponentModuleTest.cpp:504-518 calls InstallOwned
  // (owner 1, token Astra::Detail::CurrentModuleIdentity().token). Returns how many returned Installed.
  inline std::size_t InstallRaw(Astra::ComponentRegistry& creg, std::initializer_list<Astra::ComponentID> ids);
  inline std::size_t InstallRawRange(Astra::ComponentRegistry& creg, Astra::ComponentID first, Astra::ComponentID lastInclusive);
  ```
  `MakeDescriptor<T>(id, meta)` is at `ComponentRegistry.hpp:318-319`; `TypeID<T>::Hash()` is a compile-time value and mints nothing. Callers set up the type context with the `InstalledContext` helper pattern (`ComponentModuleTest.cpp:27-30`). A fresh `ComponentRegistry` holding only raw descriptors may use any id. A registry that also holds typed components (for example one owned by a `Registry`) uses raw ids of 1000 and above, so they never collide with the ids AstraTest's typed components mint (fewer than 300).
- Modify (switch to the helper): `tests/Serialization/BinarySerializationTests.cpp:938-943`, `tests/Serialization/LoadRobustnessTest.cpp:173-178` and `:245-248`, `tests/Variant/Legacy/LegacyFormatTest.cpp:186-188` and `:330-331`. Re-grep: `grep -rn "WORD_COUNT" tests`.
- Create: `tests/Serialization/ArchetypeRecordTest.cpp`.
- Modify: `premake5.lua:517-518`: `astraTestVariant` (`:494-516`) takes an optional fifth argument, a list of extra defines. AstraTestLegacy passes `{ "ASTRA_LEGACY_ARCHIVE_MASK_WORDS=3" }`, with a comment: its v6 blobs were written by a build whose mask had 3 words.
- **(a) only:** `tests/Serialization/ComponentStorageFormatTest.cpp:165` expects 8; `tests/Variant/Legacy/LegacyGoldenTest.cpp` gets `DISABLED_WriteV7Blobs` and `V7BlobsLoad` (copies of the v6 pair, `:49-84`); generated `tests/Variant/Legacy/data/v7_none.bin` and `v7_lz4.bin`.

**Interfaces:**
- Produces: `Astra::kArchetypeCountRecordVersion`, `Astra::kLegacyArchiveMaskWords`, `ASTRA_LEGACY_ARCHIVE_MASK_WORDS`, `Astra::Detail::LegacyMaskWord`, `Astra::Detail::MaskFitsLegacyWords`, `Astra::TestSupport::WriteArchetypeMaskField`, `Astra::TestSupport::RawDescriptor`, `Astra::TestSupport::InstallRaw`, `Astra::TestSupport::InstallRawRange`. Task 3 re-implements the two `Detail` helpers over the new mask.

- [ ] **Step 1 ((a) only): Generate the v7 golden blobs on the unchanged tree.** Add only `DISABLED_WriteV7Blobs` (assert `HeaderVersion(bytes) == 7u`). Build AstraTestLegacy Debug and run `AstraTestLegacy --gtest_also_run_disabled_tests --gtest_filter=LegacyGolden.DISABLED_WriteV7Blobs`. Expected: two files in `tests/Variant/Legacy/data/`, whose first archetype record holds 3 mask words as `v6_none.bin` does (there, archetype index 1 is at offset `0xa6`, followed by the words `2, 0, 0`). Commit them alone: `test(legacy): v7 golden blobs written by the pre-v8 tree`. Under (b) skip this step: an old-layout v7 blob is exactly what (b) stops reading.
- [ ] **Step 2: Write the failing tests.**
  - `ArchetypeRecord.VersionConstants`: `kArchetypeCountRecordVersion == BINARY_FORMAT_VERSION` (7 under (b), 8 under (a)).
  - `ArchetypeRecord.NoMaskField`: a registry with one entity holding `Position` and `Velocity` (`tests/TestComponents.hpp`). Get the archetype with `reg.GetArchetypeManager()->FindArchetype<Position, Velocity>()` (`ArchetypeManager.hpp:690-694`) and call its public `Serialize` on a headerless `BinaryWriter` (headerless streams use the current version, `BinaryArchive.hpp:261`). Expected: the first 8 bytes are the entity count, `uint64_t{1}`.
  - `ArchetypeRecord.ArchetypeCountBoundedByRemainingBytes`: the hand-built manager stream of `LoadRobustnessTest.cpp:238-252`, with the archetype count set to 1'000'000 and one record present. Expected: `CorruptedData` from the `CountExceedsRemaining` bound (`ArchetypeManager.hpp:1068`), computed with the new minimum record size, before any allocation proportional to the count.
  - `ArchetypeRecord.RoundTripAllStorages`: entities with `Position` (table), `PosS` (sparse), `EnTag` (enableable tag) and `Velocity` declared universal in the `Registry::Config`; save with `CompressionMode::None` and `LZ4`, load, compare values and enable bits.
  - AstraTestLegacy, `LegacyFormat.V6RecordKeepsMaskWords`: the same archetype serialized after `WriteHeader` with `header.version = 6` (compression None). Expected: right after the 32-byte header come `kLegacyArchiveMaskWords` (3 in that binary) words whose total popcount is 2, then the entity count.
  - AstraTestLegacy, `LegacyFormat.V6MaskPopcountMismatchIsCorrupt`: a hand-built v6 record whose mask words hold 2 bits and whose descriptor list holds 1. Expected: the load fails with `CorruptedData`.
  - AstraTestLegacy: `LegacyGolden.V6BlobsLoad` and the existing v5/v3/v2 synthesized-archive cases in `LegacyFormatTest.cpp` still pass (they now write their mask words through the helper). **(a) only:** `LegacyGolden.V7BlobsLoad` passes.
- [ ] **Step 3: Run them.** Expected: FAIL (`kArchetypeCountRecordVersion` does not exist; the record still starts with mask words).
- [ ] **Step 4: Implement it** as listed under Files.
- [ ] **Step 5: Run all three binaries, Debug and Release.** Expected: PASS. Re-grep `grep -rn "WORD_COUNT\|\.Data()" include/Astra/Archetype` returns only the `Detail` helpers.
- [ ] **Step 6: Commit.** (b): `feat(serialization): the v7 archetype record carries no build-dependent mask words; v6 and older read ASTRA_LEGACY_ARCHIVE_MASK_WORDS words (lane step 3)`. (a): the same with "format v8 --" in front and "v7 and older".

**Traps:**
- Under (b), a v7 archive written by a step-1 build (`3bda34b` or earlier) no longer loads: the reader takes its first mask word as the entity count. That is acceptable only because no such archive has left the repo (Arcane vendors `fa5ff85`, format v5). Confirm that before choosing (b): `git -C D:\dev\starworks\Arcane log -1 --format=%H -- ThirdParty/Astra` and its `VENDORED` stamp.
- `Registry.hpp:3192`, `:3210` and `:3568` gate on `>= 6` and `>= 7`. They stay as they are.
- `BinaryWriter`'s version follows the header it stamps (`BinaryWriter.hpp:184`); a test that wants a legacy record must stamp the header before calling `Serialize`.
- `LegacyFormatTest.cpp:175-176` explains why its version stamp is a hardcoded 3. Do not replace it with `BINARY_FORMAT_VERSION - n`.
- `WidthVariantGuard.DefaultBinaryStampsNoPreV7HeaderUnlessMarked` (`tests/Core/WidthVariantGuardTest.cpp:76`) flags pre-v7 stamps in the default binary. Keep every stamped-legacy test of this task in AstraTestLegacy.
- At this point AstraTest still builds with `ASTRA_MAX_COMPONENTS=192` and the legacy default of 2 words. That is consistent: nothing in AstraTest writes or reads a legacy archetype record (checked: the only header stamp outside `tests/Variant` is `WidthGateTest.cpp:182`, a v5 archive refused by the width gate before any record is read).

### Task 3: `ComponentMask` — hot bitmap plus spill

> **Review:** senior implementer (hot-path performance). Can run in parallel with Task 4.

**Files:**
- Modify: `include/Astra/Component/Component.hpp`:
  - After `INVALID_COMPONENT` (`:15`) add `inline constexpr ComponentID kHotComponentThreshold = 256;` with the comment "Fast path, not a maximum: ids below this are a bit in the hot bitmap and an index in every hot table. Any id except INVALID_COMPONENT is legal." Add `static_assert(kHotComponentThreshold % 64 == 0)`.
  - Replace `:46` `using ComponentMask = Bitmap<MAX_COMPONENTS>;` with the struct below.
- Modify: `include/Astra/Container/Bitmap.hpp`: `HasAll` (`:68-100`) and `operator==` (`:102-127`) take the SIMD path for the first 2 words only and finish the rest scalar. In the shipped build the hot mask goes from 2 words (`Bitmap<128>`) to 4 (`Bitmap<256>`), so make both loop the 128-bit compare over every whole pair of words (`for (i = 0; i + SIMD_WORDS <= WORD_COUNT; i += SIMD_WORDS)`), with the scalar tail only for an odd word. `GetHash` (`:188-197`) already loops every word with `HashCombine`; it stays, and costs 2 more combines per hash.
- Modify: `include/Astra/Registry/Query.hpp:611` (`(mask & anyMask).Any()`), `:653` (`(archetypeMask & excluded).Any()`) and `include/Astra/Registry/View.hpp:828` (`(mask & m_matchExcluded).Any()`): use `Intersects`, so archetype matching builds no temporary mask.
- Modify: `include/Astra/Archetype/ArchetypeManager.hpp:1890`: `FlatMap<ComponentMask, Archetype*, ComponentMaskHash>`.
- Modify: `include/Astra/Archetype/Archetype.hpp`: re-implement `Detail::LegacyMaskWord` and `Detail::MaskFitsLegacyWords` (Task 2) over `mask.hot.Data()` and `mask.spill` (word `w` is a hot word below `HOT_WORDS`, else spill word `w - HOT_WORDS`), so they hold for either Q6 threshold.
- No change needed at `include/Astra/Archetype/ArchetypeChunkPool.hpp:328` (`componentsToMove.None()`) or `Archetype.hpp:2057` (`src & dst`): both now call the struct's members.
- Modify: `tests/Support/ArchiveRecord.hpp` to use the same helpers.
- Create: `tests/Component/ComponentMaskTest.cpp`.

```cpp
struct ComponentMask
{
    using Word = std::uint64_t;
    static constexpr std::size_t HOT_WORDS = Bitmap<kHotComponentThreshold>::WORD_COUNT;   // 4

    Bitmap<kHotComponentThreshold> hot{};   // id < kHotComponentThreshold, bit == id
    std::vector<Word> spill;                // word i holds ids [H + 64i, H + 64i + 63], H = kHotComponentThreshold; never ends in a zero word

    ComponentMask& Set(ComponentID id);     // INVALID_COMPONENT: assert, no-op
    ComponentMask& Reset(ComponentID id);   // trims trailing zero words
    bool Test(ComponentID id) const noexcept;         // INVALID_COMPONENT -> false
    bool HasAll(const ComponentMask& o) const noexcept;
    bool Intersects(const ComponentMask& o) const noexcept;   // (*this & o).Any() without building it
    bool Any() const noexcept;
    bool None() const noexcept;
    std::size_t Count() const noexcept;
    bool HasCold() const noexcept { return !spill.empty(); }
    bool operator==(const ComponentMask& o) const noexcept;
    ComponentMask operator&(const ComponentMask& o) const;
    ComponentMask operator|(const ComponentMask& o) const;
    ComponentMask& operator|=(const ComponentMask& o);
    std::size_t GetHash() const noexcept;
    template<typename Fn> void ForEachSetBit(Fn&& fn) const;   // ascending id, hot then spill
    ComponentID FirstSetBit() const noexcept;                   // INVALID_COMPONENT when empty
};
struct ComponentMaskHash { std::size_t operator()(const ComponentMask& m) const noexcept { return m.GetHash(); } };
```

Rules:
- `HasAll`: `hot.HasAll(o.hot)` (the SIMD path, `Bitmap.hpp:68-70`), then, only if `!o.spill.empty()`, `o.spill.size() <= spill.size()` and every `(spill[i] & o.spill[i]) == o.spill[i]`.
- `operator==`: `hot == o.hot && spill == o.spill`. This is correct only because the spill is normalized (no trailing zero word); every mutator keeps that.
- `GetHash`: `hot.GetHash()`, then, if the spill is not empty, each spill word mixed in with the same mixer `Bitmap::GetHash` uses. Equal masks hash equal.
- `Intersects`: any common bit in `hot` (word loop, or the same 128-bit lanes), then, only if both spills are non-empty, any common bit in their overlap.
- The cold side of `Set`, `Reset`, `Test`, `HasAll`, `Intersects`, `operator&` and `operator|` is a separate `ASTRA_NOINLINE` member, called behind `if (id >= kHotComponentThreshold) ASTRA_UNLIKELY` or `if (!o.spill.empty()) ASTRA_UNLIKELY`.
- Query.hpp (`:537-665`), View.hpp (`:824-900`, `:1834-1856`, `:3021-3046`) and SystemScheduler.hpp (`:790-833`, `:1058-1061`) use only `Test`, `HasAll`, `Any`, `Set`, `Reset`, `None`, `&`, `|`, `|=` and `Count`, so they stay source-compatible (the three `& ... .Any()` sites above move to `Intersects` for speed, not to compile). Re-grep: `grep -rn "ComponentMask" include | grep -v "const ComponentMask&"`.

**Interfaces:**
- Produces: `Astra::kHotComponentThreshold`, `Astra::ComponentMask` (above, including `Intersects`), `Astra::ComponentMaskHash`. Removes `ComponentMask::WORD_COUNT`, `Data()` and `BatchHasAll` from the mask (they stay on `Bitmap`).

- [ ] **Step 1: Write the failing tests** in `ComponentMaskTest.cpp` (raw ids only; no `TypeID` is minted):
  - `ComponentMask.HotIdIsBitEqualToId` (ids per the Global Constraints rule: `255` is `H - 1`): `Set(5)`, `Set(255)`. Expected: `hot.Test(5)`, `hot.Test(255)`, `spill.empty()`.
  - `ComponentMask.ThresholdIdIsCold`: `Set(256)`. Expected: `Test(256)`, `!hot.Any()`, `spill.size() == 1`, `spill[0] == 1`.
  - `ComponentMask.HighIdGrowsSpill`: `Set(65534)`. Expected: `Test(65534)`, `Count() == 1`, `spill.size() == (65534 - 256) / 64 + 1`.
  - `ComponentMask.InvalidIdNeverSet`: `Test(INVALID_COMPONENT) == false` on a mask holding ids 0..255 and 1000. `Set(INVALID_COMPONENT)`: under `#ifdef ASTRA_BUILD_DEBUG`, `EXPECT_DEATH({ m.Set(INVALID_COMPONENT); }, "")`; otherwise the mask is unchanged (the pattern of `tests/Container/BitmapFuzzTest.cpp:70-84`).
  - `ComponentMask.ResetTrimsSpill`: `Set(300)`, `Set(1000)`, `Reset(1000)`. Expected: `spill.size() == 1`. `Reset(300)` then `spill.empty()` and `== ComponentMask{}`.
  - `ComponentMask.EqualityAndHashIgnoreHistory`: a mask that once held 1000 and had it reset equals, and hashes equal to, a mask that never did.
  - `ComponentMask.HasAllAcrossHotAndCold`: `{3, 300}` has all of `{3}`, of `{300}`, of `{}`; not of `{3, 301}`; not of `{4}`; a hot-only mask does not have all of `{300}`.
  - `ComponentMask.AndOrNormalize`: `{3, 300} & {300}` == `{300}`; `{3, 1000} & {3}` has an empty spill; `{3} | {1000}` has `Count() == 2`.
  - `ComponentMask.ForEachSetBitAscending`: `{1000, 3, 256, 255}` visits `3, 255, 256, 1000`. `FirstSetBit()` is 3; on an empty mask it is `INVALID_COMPONENT`.
  - `ComponentMask.FlatMapKey`: a `FlatMap<ComponentMask, int, ComponentMaskHash>` with 200 masks, half with cold ids, survives rehash and finds every key.
  - `ComponentMask.LegacyWordsHelpers`: `LegacyMaskWord({3, 130}, 2) == 1ull << 2`; `MaskFitsLegacyWords({200})` is false when `kLegacyArchiveMaskWords == 2` and true when it is 4 (write the expectation from the constant).
  - `ComponentMask.IntersectsMatchesAndAny`: for the pairs `{3}/{4}`, `{3}/{3}`, `{3, 300}/{300}`, `{3, 1000}/{300}`, `{}/{}`, `Intersects` equals `(a & b).Any()` both ways round.
  - `ComponentMaskFuzz.DifferentialVsStdSet` (in `tests/Container/BitmapFuzzTest.cpp` style: `std::mt19937_64 rng(0xC0DE)`, a fixed seed, 20'000 rounds): two masks and two `std::set<ComponentID>` models. Ids come 70% from `[0, H)`, 25% from `[H, H + 512)` and 5% from `[H + 512, 65534]`. Each round applies a random `Set` or `Reset` to one side, and every 16 rounds a random `a &= ...`-style op through `&`, `|` or `|=` into a third mask and its model. After every op check: `Test` for every touched id; `Count` and `Any`/`None`; `ForEachSetBit` order equals the set's order; `HasAll` equals `std::includes`; `Intersects` equals a non-empty set intersection; `==` equals set equality, and equal masks have equal `GetHash`; and the normal-form invariant `spill.empty() || spill.back() != 0` on every mask (the equality and the hash depend on it).
  - `BitmapFuzz.HasAllAndEqualityAt256` (`BitmapFuzzTest.cpp`): the existing differential cases repeated for `Bitmap<256>`, so the widened SIMD loop is covered against `std::bitset<256>`.
- [ ] **Step 2: Run them.** Expected: FAIL (compile: `kHotComponentThreshold`, `spill` do not exist).
- [ ] **Step 3: Implement it.** Keep `#include "../Container/Bitmap.hpp"` and add `<vector>`.
- [ ] **Step 4: Run all three binaries, Debug and Release.** Expected: PASS, including the existing `BitmapTest` and `BitmapFuzzTest` cases.
- [ ] **Step 5: Threshold evidence for Q6 (information, recorded in the plan's Q6 entry).** At this point only the mask depends on `H` (edges and the reverse index change in Tasks 6-7), so this measures exactly the mask-width cost. Build AstraBenchmark Release three times: `BASE` plus `GATE_ROWS` (the base worktree of Task 11 Step 1, created now and reused there), this task with `H = 256`, and this task with `H = 128` (a local, uncommitted one-line change, reverted after the run). Run `--benchmark_filter=^BM_(CreateEntitiesTyped|ArchetypeTransition|IterateTwoComponents|GetComponent|CreateEntities)/100000$ --benchmark_repetitions=5` on each, alternating, in one quiet window. Record the medians in Q6. If `H = 256` costs more than 2% over `BASE` on `BM_CreateEntitiesTyped` or `BM_ArchetypeTransition` and `H = 128` does not, first check the codegen (the widened SIMD loop taken, `GetHash` and `operator==` inlined into the map lookup); if the gap stays, stop and bring both sets of numbers to the owner for Q6 before Task 6. A delta above 3% on the iteration or get rows points at codegen (for example `HasAll` not inlining) and is fixed now, not at Task 11.
- [ ] **Step 6: Commit.** `feat(component): ComponentMask is a hot bitmap of kHotComponentThreshold ids plus a spill bitset for cold ids; Bitmap compares every word pair with SIMD; Intersects replaces and-then-Any in archetype matching (lane step 3)`

**Traps:**
- `Bitmap` is `alignas(CACHE_LINE_SIZE)` (`Bitmap.hpp:17`), so `ComponentMask` grows from 64 to 128 bytes. `View` holds two (`View.hpp:3021-3022`), `SystemMetadata` four (`SystemMetadata.hpp:25-34`). That is accepted; record it in the commit body.
- `ComponentMask` is no longer trivially copyable. `FlatMap` relocates through the allocator (`FlatMap.hpp:764`), so non-trivial keys are fine; nothing `memcpy`s a mask (checked: `grep -rn "memcpy" include | grep -i mask` is empty).
- `SystemScheduler.hpp:935-938` still loops `bit < MAX_COMPONENTS` with `Test(bit)` after this task. That is correct while the ceiling exists; Task 9 replaces it.

### Task 4: `ComponentIdTable<T>` — a pointer-stable id-indexed table

> **Review:** senior implementer (concurrency). Can run in parallel with Tasks 2 and 3.

**Files:**
- Create: `include/Astra/Component/ComponentIdTable.hpp`.
- Create: `tests/Component/ComponentIdTableTest.cpp`.

```cpp
// An id-indexed table with a fast hot page and lazily allocated cold pages.
// Slots never move: a pointer to a slot stays valid until the table is destroyed or cleared.
// Find is safe to call from any thread while another thread calls GetOrCreate under the
// owner's lock; GetOrCreate itself must be serialized by the owner.
template<typename T>
class ComponentIdTable
{
public:
    static constexpr std::size_t kPageSize  = kHotComponentThreshold;                               // 256
    static constexpr std::size_t kPageCount = (std::size_t(INVALID_COMPONENT) + 1) / kPageSize - 1; // 255 cold pages

    ComponentIdTable() = default;
    ~ComponentIdTable();                                   // deletes allocated pages
    ComponentIdTable(ComponentIdTable&&) noexcept;         // single-threaded; moves hot slots, steals pages
    ComponentIdTable& operator=(ComponentIdTable&&) noexcept;
    ComponentIdTable(const ComponentIdTable&) = delete;

    T*       Find(ComponentID id) noexcept;               // nullptr: INVALID_COMPONENT, or cold page not allocated
    const T* Find(ComponentID id) const noexcept;
    T&       GetOrCreate(ComponentID id);                 // id != INVALID_COMPONENT; allocates the page if needed
    template<typename Fn> void ForEachAllocated(Fn&& fn); // fn(ComponentID, T&), ascending id: hot page, then each allocated page
    template<typename Fn> void ForEachAllocated(Fn&& fn) const;
    void Clear();                                          // resets hot slots to T{}, deletes pages; single-threaded
    std::size_t AllocatedColdPages() const noexcept;

private:
    T m_hot[kPageSize]{};
    std::atomic<T*> m_pages[kPageCount]{};   // page p holds ids [256 * (p + 1), 256 * (p + 2))
};
```

Rules:
- `Find`: `id < kPageSize` → `&m_hot[id]` (the hot path, force-inlined). Otherwise `id == INVALID_COMPONENT` → `nullptr`; else `m_pages[id / kPageSize - 1].load(std::memory_order_acquire)` and index `id % kPageSize`. The cold branch is `ASTRA_NOINLINE`.
- `GetOrCreate` allocates with `new T[kPageSize]()` and publishes with `store(..., std::memory_order_release)`. Pages are never freed before `Clear` or destruction.
- `T` must be default-constructible. A table whose empty value is not `T{}` wraps its value (for example `struct ResourceIndex { uint16_t value = INVALID_INDEX; };` in Task 8).
- `T` may be neither copyable nor movable (Task 5's slot holds a `std::atomic<bool>`). `Clear` therefore resets a hot slot with `std::destroy_at` plus `std::construct_at`, not assignment. The move operations move-assign hot slots and are only instantiated when used, so a table of non-movable `T` compiles as long as nothing moves it.
- The id 65535 slot (`INVALID_COMPONENT`) is never reachable: `kPageCount` covers ids up to 65535 and `Find` refuses that one id.

**Interfaces:**
- Produces: `Astra::ComponentIdTable<T>` with the members above. Used by Tasks 5 and 8.

- [ ] **Step 1: Write the failing tests:**
  - `ComponentIdTable.HotFindNeverNull`: `Find(0)` and `Find(255)` are non-null and value-initialized; `AllocatedColdPages() == 0`.
  - `ComponentIdTable.ColdFindIsNullUntilCreated`: `Find(256) == nullptr`; after `GetOrCreate(300) = 7`, `*Find(300) == 7`, `Find(256)` is non-null (same page) and `T{}`, `Find(512) == nullptr`, `AllocatedColdPages() == 1`.
  - `ComponentIdTable.InvalidIdRefused`: `Find(INVALID_COMPONENT) == nullptr`; `GetOrCreate(65534)` works and `AllocatedColdPages() == 1`.
  - `ComponentIdTable.PointersStableAcrossGrowth`: take `&GetOrCreate(10)` and `&GetOrCreate(300)`, then `GetOrCreate` one id in each of 200 other pages. Expected: both addresses unchanged and values intact.
  - `ComponentIdTable.ForEachAllocatedAscending`: values set at 3, 700 and 300 (in that order) make the walk visit ids 0..255, then 256..511, then 512..767, in ascending order; the callback sees 3, 300 and 700 with their values.
  - `ComponentIdTable.MoveStealsPages`: move-construct from a table with a cold value; the source's `Find(300)` is null, the destination's is the value; the destination's pointer equals the source's pre-move cold pointer (pages are stolen, not copied).
  - `ComponentIdTable.NonCopyableSlot`: a table of `struct { std::atomic<bool> a; std::unique_ptr<int> p; }` compiles, creates a cold slot and destroys cleanly (ASan).
  - `ComponentIdTable.ConcurrentFindDuringGrowth`: one writer thread calls `GetOrCreate` for ids 256..20000 under a mutex and stores `id` in each slot; four reader threads loop over the same ids calling `Find` and, when non-null and nonzero, check the value equals the id. Use plain `std::thread`s. Expected: no mismatch; clean under TSan.
- [ ] **Step 2: Run them.** Expected: FAIL (header missing).
- [ ] **Step 3: Implement it.**
- [ ] **Step 4: Run all three binaries, Debug and Release.** Expected: PASS.
- [ ] **Step 5: Commit.** `feat(component): ComponentIdTable -- a pointer-stable id-indexed table with a 256-slot hot page and lazily allocated cold pages (lane step 3)`

**Traps:**
- The reader in `ConcurrentFindDuringGrowth` reads a slot value the writer wrote before publishing the page or after; make the slot value `std::atomic<uint32_t>` in the test so the test itself has no data race.
- 255 atomic pointers are 2 KB inline per table. That is the price of lock-free O(1) cold lookup; Q3 records it.

### Task 5: `ComponentRegistry` on `ComponentIdTable`

> **Review:** senior implementer (concurrency, descriptor lifetime). Needs Tasks 2 (test helper) and 4. Can run in parallel with Task 6.

**Files:**
- Modify: `include/Astra/Component/ComponentRegistry.hpp`:
  - Replace the per-id members `m_components` (`:939`), `m_present` (`:946`), `m_registered` (`:964`), `m_owner` (`:976`) and `m_metaModule` (`:977`) with one `ComponentIdTable<Slot> m_slots;`, where
    ```cpp
    struct Slot
    {
        ComponentDescriptor desc{};
        std::atomic<bool> registered{false};   // "first-registration attempt resolved for this id"
        std::atomic<bool> present{false};      // a registered descriptor lives in desc
        uint32_t owner = 0;
        ModuleToken metaModule = nullptr;
    };
    ```
    plus `std::size_t m_presentCount = 0;` (written under `m_registrationMutex`). Rewrite the member comment (`:928-938`): slots never move, so `GetComponentDescriptor` pointers stay valid for every id; cold slots live in pages allocated on first registration.
  - `RegisterComponent` (`:61-63`): `Slot* s = m_slots.Find(id)`; the warm path is `s && s->registered.load(acquire)`. Under the lock, `Slot& s = m_slots.GetOrCreate(id)`.
  - `present` is written only under `m_registrationMutex`: `store(true, std::memory_order_release)` **after** `desc` is fully written, and `store(false, release)` when the slot is cleared. `GetComponentDescriptor` (`:242`): `const Slot* s = m_slots.Find(id); return (s && s->present.load(std::memory_order_acquire)) ? &s->desc : nullptr;`. It must not read a `ComponentMask` spill, which can reallocate under a concurrent registration. `ForEachComponent` and the other walks load `present` with acquire too.
  - A same-owner replace or an override (`InstallOwned`, `:529-537`) rewrites `desc` while `present` stays true; a lock-free reader can see that write. That is today's behaviour, unchanged by this task; note it in the member comment, do not fix it here.
  - `ForEachComponent` (`:267`), `GetAllDescriptors` (`:294`), `UnregisterModuleRange` (`:192`), `ReleaseModule` (`:579`) and `CollectDeparting` (`:649`): `m_slots.ForEachAllocated` filtered on `present` (ascending id, as today).
  - `Size` (`:280`): `m_presentCount`.
  - `GetOwner` (`:420`), `InstallOwned` (`:500-537`), `RestoreOrClearSlot` (`:700-723`), `RegisterComponentImpl` (`:755-765`): read and write through the slot. Keep `++m_presentCount` / `--m_presentCount` exactly where `m_present.Set` / `Reset` were.
  - `:41` `m_hashToID.Reserve(kHotComponentThreshold * 2)`; reword the comment at `:35`.
  - **Keep, for now,** the refusals `id >= MAX_COMPONENTS` at `:61`, `:476` and `:757-759`, with a comment "removed when the ceiling goes". Task 9 deletes them.
- Modify: `tests/Component/ComponentRegistryTest.cpp`: add the tests below.

**Interfaces:**
- Uses: `ComponentIdTable<T>` (Task 4).
- Produces: no public API change. `GetComponentDescriptor`, `ForEachComponent`, `GetAllDescriptors`, `Size`, `GetOwner`, `InstallOwned` keep their signatures and order.

- [ ] **Step 1: Write the tests** (raw ids through `InstallRaw`; no new `TypeID`):
  - `ComponentRegistry.SlotsArePointerStableAcrossInstalls`: install a descriptor at id 10, keep `GetComponentDescriptor(10)`, install 100 more at ids 11..110. Expected: the pointer is unchanged and its `name` still matches. (While the ceiling exists, ids stay below `MAX_COMPONENTS`; Task 9 extends this test past 256.)
  - `ComponentRegistry.ForEachOrderUnchanged`: install ids 40, 7, 90. Expected: `ForEachComponent` visits 7, 40, 90 and `Size() == 3`; `GetAllDescriptors` returns the same order.
  - `ComponentRegistry.DescriptorReadRacesRegistration` (run under TSan): one writer thread installs raw ids 0..180 one by one (below the temporary ceiling; Task 9 extends the range to cold ids 1000..3000); three reader threads loop over the same ids calling `GetComponentDescriptor` and, whenever it is non-null, check `desc->id == id` and `desc->hash == RawDescriptor(id).hash`. Expected: no mismatch, no TSan report. With a plain `bool present` TSan reports the race; that is how the test fails first.
  - `ComponentRegistry.OverrideAndReleaseKeepCount`: `InstallOwned(7, owner 1, ...)` returns `Installed`; `InstallOwned(7, owner 2, ...)` returns `Overrode`; `Size() == 1`; `ReleaseModule(2)` (`ComponentRegistry.hpp:570`) restores owner 1's descriptor (`GetOwner(7) == 1`) and `Size()` is still 1; `ReleaseModule(1)` leaves `Size() == 0` and `GetComponentDescriptor(7) == nullptr`. The existing module shadow and release tests in `ComponentModuleTest.cpp` pass unchanged.
- [ ] **Step 2: Run them before the change.** Expected: PASS, except `DescriptorReadRacesRegistration` under TSan (today's `m_present` bitmap is read without the lock). The others pin today's behaviour (this task is a refactor); run them all again after Step 3.
- [ ] **Step 3: Implement it.**
- [ ] **Step 4: Run all three binaries, Debug and Release, and the TSan leg locally if available** (`wsl -d archlinux`, `scripts/build.sh Debug --sanitize=thread`). Expected: PASS.
- [ ] **Step 5: Commit.** `refactor(component): ComponentRegistry keeps its per-id state in a ComponentIdTable -- descriptors stay pointer-stable for any id (lane step 3)`

**Traps:**
- `m_registered` was "attempt resolved", set even when `RegisterComponentImpl` refused (`:70-71`); `present` is "a descriptor lives here". Keep them separate.
- `m_shadow` (`:984`) is already a `FlatMap<ComponentID, ...>` written only under the lock; it does not change.
- `ComponentRegistry` is never copied or moved (`:956-958`), so `m_slots` needs no move.

### Task 6: Per-archetype column metadata — compact columns, hot reverse index, `ColumnOf`

> **Review:** senior implementer (layout, every hot path). Needs Task 3. The largest task: about 50 production sites and 40 test sites, found by the compiler once `idToColumn` is removed.

**Files:**
- Modify: `include/Astra/Archetype/ArchetypeChunkPool.hpp:33-64`, `ArchetypeColumnMeta` becomes:
  ```cpp
  struct ArchetypeColumnMeta
  {
      struct ColumnDesc { ComponentID id{0}; uint32_t stride{0}; const ComponentDescriptor* descriptor{nullptr}; };

      uint16_t columnCount{0};
      bool     isComplex{false};
      uint16_t firstColdColumn{0};                       // columns[firstColdColumn..] have id >= kHotComponentThreshold
      std::vector<ColumnDesc> columns;                   // size columnCount, ascending id: the compact id -> column table
      std::vector<uint16_t>   enableableColumns;         // size enableableColumnCount
      uint16_t enableableColumnCount{0};
      std::vector<uint16_t>   trackedColumns;            // size trackedColumnCount
      uint16_t trackedColumnCount{0};
      int16_t  hotIdToColumn[kHotComponentThreshold];    // -1: absent, or a non-enableable tag

      ArchetypeColumnMeta() { std::fill(std::begin(hotIdToColumn), std::end(hotIdToColumn), int16_t{-1}); }

      // Column ordinal of `id`, or -1. One index for a hot id; a binary search of the cold suffix otherwise.
      ASTRA_FORCEINLINE int ColumnOf(ComponentID id) const noexcept
      {
          if (id < kHotComponentThreshold) ASTRA_LIKELY
              return hotIdToColumn[id];
          return ColdColumnOf(id);
      }
      ASTRA_NOINLINE int ColdColumnOf(ComponentID id) const noexcept;

      // Builds the metadata from an archetype's descriptors (the body of today's Archetype::BuildColumnMeta).
      static ArchetypeColumnMeta FromDescriptors(std::span<const ComponentDescriptor> descriptors);
  };
  ```
  The member `idToColumn` is **deleted**, not kept beside `ColumnOf`, so the compiler lists every site. A hot column's ordinal is at most its id (columns are sorted and ids distinct), so `int16_t` with `-1` is safe in a 256-entry table (spec section 5.2). Column ordinals elsewhere stay `uint16_t`.
- Modify: `include/Astra/Archetype/Archetype.hpp:71-111`: `BuildColumnMeta` becomes `m_columnMeta = ArchetypeColumnMeta::FromDescriptors(m_componentDescriptors);` (a move-assign of a temporary). This is the only assignment of the struct in the tree (checked: `grep -rn "ArchetypeColumnMeta" include`).
- Replace every `idToColumn[x]` with `ColumnOf(x)`. Production sites at `3bda34b` (re-grep `grep -rn "idToColumn" include`):
  - `ArchetypeChunkPool.hpp:227, 337, 416, 619, 973`
  - `Archetype.hpp:980, 1722-1723, 1883, 2135` (plus the comments at `:73-91, 530, 1671`)
  - `ArchetypeManager.hpp:645, 666, 1299, 1564, 1830` (7 lines with comments)
  - `Registry.hpp:804, 824, 899, 950`
  - `View.hpp:622, 641, 648, 780, 1017, 1020, 1351, 1353, 1400, 1428, 1445, 1491, 1526, 1936, 1956, 2178, 2277, 2317, 2444, 2469`
  - `ViewIterator.hpp:220`
- Modify: `ArchetypeChunkPool.hpp:968-978` `GetComponentPointer`: delete the `id < MAX_COMPONENTS` assert (`:970`); `const int col = m_meta->ColumnOf(id);`. A missing id is a miss (`nullptr`), not a failed range check.
- Modify: `ArchetypeChunkPool.hpp:1007-1066` `InitializeColumns`: add `ASTRA_ASSERT(m_meta->columns.size() == m_meta->columnCount, ...)`.
- Modify: `ArchetypeChunkPool.hpp:1130-1150` and `Archetype.hpp` comments that describe a `MAX_COMPONENTS`-slot metadata array.
- Tests: replace `idToColumn[...]` with `ColumnOf(...)` (`grep -rn "idToColumn" tests`: ArchetypeTest 12, ChangeDetectionTest 17, ArchetypeManagerTest 3, EnableableTagTest 3, LegacyFormatTest 3, ChunkPoolTest, RegistryTest, MemoryCleanupTest, ResourceExhaustionTest). Convert every hand-built metadata (`ChunkPoolTest.cpp:9-31`, `SparseBlockTest.cpp:29`, `MemoryCleanupTest.cpp:~135-145`, `ResourceExhaustionTest.cpp:145-152`, and any other `grep -rn "ArchetypeColumnMeta meta" tests`) to `ArchetypeColumnMeta::FromDescriptors(...)`.
- Create: tests in `tests/Registry/ArchetypeTest.cpp` (below).

**Interfaces:**
- Produces: `ArchetypeColumnMeta::ColumnOf`, `ColdColumnOf`, `FromDescriptors`, `hotIdToColumn`, `firstColdColumn`. Removes `ArchetypeColumnMeta::idToColumn`.
- Uses: `ComponentMask` (Task 3) only through existing calls.

- [ ] **Step 1: Write the failing tests** (descriptors from `Astra::TestSupport::RawDescriptor`, Task 2; the descriptor vector must outlive the metadata, because `ColumnDesc::descriptor` points into it — the same rule `Archetype` follows with `m_componentDescriptors`):
  - `ArchetypeColumnMeta.HotOnlyHasNoColdSuffix`: ids 3, 7, 100. Expected: `firstColdColumn == columnCount == 3`, `ColumnOf(7) == 1`, `ColumnOf(8) == -1`, `ColumnOf(300) == -1`.
  - `ArchetypeColumnMeta.ColdIdsBinarySearch`: ids 3, 256, 300, 4000, 65534. Expected: `firstColdColumn == 1`, `ColumnOf(256) == 1`, `ColumnOf(4000) == 3`, `ColumnOf(65534) == 4`, `ColumnOf(301) == -1`, `ColumnOf(INVALID_COMPONENT) == -1`.
  - `ArchetypeColumnMeta.UnsortedInputSorted`: the reversed-order test at `ArchetypeTest.cpp:1228-1260`, rewritten for `FromDescriptors`, including one cold id.
  - `ArchetypeColumnMeta.NonEnableableTagHasNoColumn`: a raw descriptor at 300 with `size = 0` and `isEnableable = false` gets no column (`ColumnOf(300) == -1`); one at 301 with `size = 0` and `isEnableable = true` gets a bit-only column (stride 0).
  - `ArchetypeColumnMeta.MoveKeepsLookups`: move-construct a meta with cold columns; the moved-to `ColumnOf` answers match.
- [ ] **Step 2: Run them.** Expected: FAIL (compile).
- [ ] **Step 3: Implement it.** Mechanical: the compiler reports each `idToColumn` site; each becomes `ColumnOf`. Do not cache `columns.data()` anywhere a chunk outlives a rebuild of the metadata (chunks keep `const ArchetypeColumnMeta*`, `ArchetypeChunkPool.hpp:1164`; the struct's address is stable because the archetype is heap-held and `BuildColumnMeta` runs once in `Initialize`).
- [ ] **Step 4: Run all three binaries, Debug and Release.** Expected: PASS, with the same test counts as Task 1 plus the new ones.
- [ ] **Step 5: Commit.** `refactor(archetype): column metadata sized to the archetype -- sorted columns are the compact id->column table, hotIdToColumn[256] is the fast path, ColumnOf replaces idToColumn (lane step 3)`

**Traps:**
- View.hpp resolves columns per chunk with `TypeID<T>::Value()`, a runtime value: `ColumnOf` keeps a branch there. It is per chunk, not per entity; the per-entity loops already use hoisted bases.
- `ArchetypeTest.cpp:32`, `:1144`, `:1193` and `:1244` loop `0..MAX_COMPONENTS` to collect descriptors. Leave them until Task 9 unless they stop compiling.

### Task 7: Chunk column table, edges and scratch sized to what exists

> **Review:** senior implementer (memory safety: custom allocation). Needs Task 6.

**Files:**
- Modify: `include/Astra/Archetype/ArchetypeChunkPool.hpp`:
  - `:1170` `Column m_columns[MAX_COMPONENTS]{}` (4 KB per chunk object) is deleted. The `meta->columnCount` `Column`s live directly after the chunk object in the same allocation, and are reached through an accessor computed from `this`, **not a stored pointer** (a stored `Column*` would add a dependent load to every `GetComponentPointer`, `ArchetypeChunkPool.hpp:968-978`, which today indexes an embedded array):
    ```cpp
    // The class is complete inside member function bodies, so sizeof(ArchetypeChunk) is usable here;
    // it is a multiple of alignof(ArchetypeChunk), a fixed offset the compiler folds into the address.
    ASTRA_FORCEINLINE Column* Columns() noexcept
    { return std::launder(reinterpret_cast<Column*>(reinterpret_cast<std::byte*>(this) + sizeof(ArchetypeChunk))); }
    ASTRA_FORCEINLINE const Column* Columns() const noexcept
    { return std::launder(reinterpret_cast<const Column*>(reinterpret_cast<const std::byte*>(this) + sizeof(ArchetypeChunk))); }
    ```
    Every `m_columns[c]` becomes `Columns()[c]`.
  - `CreateChunk` (`:1297-1311`; `Chunk` is `ArchetypeChunk`, `:1182`): allocate `::operator new(sizeof(Chunk) + n * sizeof(Column), std::align_val_t{alignof(Chunk)})` with `n = meta->columnCount`, construct the `n` trailing `Column`s first (value-initialized, `std::uninitialized_value_construct_n`), then placement-new the chunk. The constructor (`:984-995`) calls `InitializeColumns()`, which reaches the columns through `Columns()`; they already exist, so there is no ordering trap. `static_assert(alignof(Column) <= alignof(ArchetypeChunk))`.
  - `ChunkDeleter` (`:1225-1238`): `chunk->~Chunk();` then the matching `::operator delete(chunk, std::align_val_t{alignof(Chunk)})` instead of `delete chunk`; trailing `Column`s are trivially destructible (add a `static_assert`).
  - The move constructor (`:148-168`) has no caller (checked: `grep -rn "ArchetypeChunk(std::move\|ArchetypeChunk&&" include tests`). Delete it (`= delete`), since a moved chunk could not move its trailing storage.
  - Rewrite the comment at `:1130-1150`: the column table is sized to the archetype's column count and lives in the chunk object's own allocation.
- Modify: `include/Astra/Archetype/Archetype.hpp`:
  - Edges (`:1628-1662`, members `:2310-2313`): hot ids keep a dense `std::unique_ptr<Archetype*[]>` of `kHotComponentThreshold` entries per direction, allocated on the first hot edge. Cold ids use `std::vector<std::pair<ComponentID, Archetype*>>` per direction, kept sorted by id. `GetAddEdge(id)`: `id < kHotComponentThreshold ? (m_addEdges ? m_addEdges[id] : nullptr) : ColdEdge(m_coldAddEdges, id)` with the cold side `ASTRA_NOINLINE`. Delete the `id < MAX_COMPONENTS` asserts (`:1630, 1635, 1640, 1646`). `ClearEdgesTo` scans the hot array if allocated, then the cold vectors, erasing matches. `ClearAllEdges` resets all four.
  - Add `std::size_t EdgeBytes() const noexcept` (bytes the edge storage actually holds).
  - `:514` `uint16_t uncovered[MAX_COMPONENTS]` becomes `SmallVector<uint16_t, 16> uncovered;` (`include/Astra/Container/SmallVector.hpp`), filled with `push_back`; keep `uncoveredCount` or use `size()`.
- Modify: `include/Astra/Archetype/ArchetypeManager.hpp:729`: the estimate becomes `sizeof(Archetype) + archetype->EdgeBytes()`.

**Interfaces:**
- Produces: `Archetype::EdgeBytes()`. Edge accessors keep their signatures.

- [ ] **Step 1: Write the failing tests:**
  - `ChunkPool.ChunkObjectSizedToColumns` (`tests/Registry/ChunkPoolTest.cpp`): a one-column archetype's chunk reads and writes its column; ASan clean on destroy. A 20-column chunk too.
  - `ArchetypeEdges.HotOnlyAllocatesNoColdEdges`: add and remove edges for hot ids. Expected: `EdgeBytes() == 2 * 256 * sizeof(Archetype*)` at most and no cold entries.
  - `ArchetypeEdges.ColdEdgesCompact`: set add edges for ids 300, 5000, 256 (raw `SetAddEdge`). Expected: `GetAddEdge(5000)` returns its target, `GetAddEdge(301) == nullptr`, `EdgeBytes()` counts 3 cold entries, no hot array allocated.
  - `ArchetypeEdges.ClearEdgesToHotAndCold`: edges to target T at ids 3 and 300; `ClearEdgesTo(T)` clears both and leaves an edge to another target.
  - `ArchetypeManager.MemoryUsageCountsEdgeBytes`: `GetArchetypeMemoryUsage()` (`ArchetypeManager.hpp:717-731`) of a manager with one archetype holding no chunks equals `sizeof(Archetype) + archetype->EdgeBytes()` for each archetype, summed. `MemoryCleanupTest` (`tests/Comprehensive/MemoryCleanupTest.cpp:30-45`) compares usage before and after and must still pass.
- [ ] **Step 2: Run them.** Expected: FAIL (compile: `EdgeBytes`).
- [ ] **Step 3: Implement it.**
- [ ] **Step 4: Run all three binaries, Debug and Release, and the ASan leg** (`wsl -d archlinux`, `scripts/build.sh Debug --sanitize=address`, then `scripts/run-tests.sh Debug`). Expected: PASS, no leaks or mismatched new/delete.
- [ ] **Step 5: Commit.** `refactor(archetype): chunk column table, transition edges and the batch scratch are sized to what the archetype has -- no MAX_COMPONENTS-slot arrays left in an archetype (lane step 3)`

**Traps:**
- MSVC's `delete` on a pointer from `::operator new(size, align_val_t)` without the matching aligned delete is undefined; always pair them.
- `InitializeColumns` previously relied on the array being zero-initialized; value-initialize the trailing `Column`s explicitly.
- Check the generated code of `GetComponentPointer` once (`/FAs` or `-S`): the column base must be one load from `this + sizeof(ArchetypeChunk) + col * sizeof(Column)`, as with the embedded array, not a load of a pointer first.

### Task 8: Per-registry stores off fixed arrays — `ComponentStorage`, `ResourceStorage`, `Debug::Inspector`

> **Review:** senior implementer. Needs Task 4. Can run in parallel with Tasks 6 and 7 (no shared files).

**Files:**
- Modify: `include/Astra/Registry/ComponentStorage.hpp`:
  - Members `:388` `m_slotOf`, `:391` `m_universalColumns`, `:392` `m_sparseSets`, `:395` `m_coarseVersion` become one `ComponentIdTable<IdState> m_byId;` with `struct IdState { int16_t slot = -1; std::unique_ptr<UniversalColumn> universal; std::unique_ptr<SparseSet> sparse; Tick coarseVersion = 0; };`.
  - Accessors `:87, 98, 108, 169, 187, 195, 247, 257, 320, 356, 366`: non-creating reads use `Find` (null → "none"), creating paths (`AcquireSparseSlot`, universal column creation in the constructor) use `GetOrCreate`. `StampCoarse` with `Par` (`:364-373`) keeps its `std::atomic_ref` on `IdState::coarseVersion`; its id was created before any parallel stamp (sparse sets are created on the structural path).
  - `:387` `m_universalMask` stays a `ComponentMask`: it is written only in the constructor (`:62-80`). Confirm with `grep -n "m_universalMask" include/Astra/Registry/ComponentStorage.hpp`; if anything writes it after construction, move the flag into `IdState` instead.
  - `:65` the constructor's `spec.id < MAX_COMPONENTS` ENSURE becomes `spec.id != INVALID_COMPONENT`.
  - Keep, until Task 9, a refusal of `id >= MAX_COMPONENTS` wherever a store is **created**.
- Modify: `include/Astra/Registry/ComponentStorageSerialization.hpp:99`: the loop over raw ids `0..MAX_COMPONENTS` becomes `m_byId.ForEachAllocated` (through a `ComponentStorage::ForEachStore` member if the table is private). Output order does not change: entries are sorted by hash at `:141-142`.
- Modify: `include/Astra/Component/ResourceStorage.hpp`: `:768` `std::array<uint16_t, MAX_COMPONENTS> m_sparse` becomes `ComponentIdTable<ResourceIndex> m_sparse;` with `struct ResourceIndex { uint16_t value = INVALID_INDEX; };`. Guards at `:100, 119, 139, 202, 214, 280, 374, 414, 455, 491, 571`: reads use `Find`, writes `GetOrCreate`. `:649` `desc->id >= MAX_COMPONENTS` becomes `desc->id == INVALID_COMPONENT`. Move-assign (`:86-91`) uses the table's move; `fill(INVALID_INDEX)` becomes `other.m_sparse.Clear()`. Keep, until Task 9, the `id >= MAX_COMPONENTS` refusal on the paths that **add** a resource.
- Modify: `include/Astra/Debug/Inspector.hpp`:
  - ChurnTracker `:134-158`: `m_adds` / `m_removes` become `std::vector<uint64_t>` grown to `id + 1` on an event; `Adds(id)` / `Removes(id)` return 0 past the end.
  - Capture `:208-245`: `tablePopulation`, `tableArchetypes`, `tablePaired` become `std::vector<size_t>` sized to one past the highest registered id (from `ForEachComponent`). The bit loop `:226` becomes `mask.ForEachSetBit`.
  - `:355` `d.id >= MAX_COMPONENTS` becomes `d.id == INVALID_COMPONENT`.

**Interfaces:**
- Uses: `ComponentIdTable<T>` (Task 4), `ComponentMask::ForEachSetBit` (Task 3).
- Produces: no public API change. (Optional internal: `ComponentStorage::ForEachStore(fn)`.)

This task is a refactor under the temporary ceiling, so its new tests pin behaviour rather than fail first. The cold paths of these stores are tested in Task 9 (raw ids) and Task 10 (typed, in AstraTestCold: sparse, universal, resources and the Inspector's churn counts).

- [ ] **Step 1: Write the tests:**
  - `ResourceStorage.MoveAssignKeepsIndex`: move-assign a storage holding a `Position` resource; the target finds it, the moved-from storage does not.
  - `ComponentStorage.FindDoesNotCreate`: on a registry with no sparse or universal declarations, `FindSparse(TypeID<Position>::Value())` and `FindUniversal(...)` return null, and return null again on a second call; `KindOf` stays `Table`.
  - `ComponentStorage.SaveLoadSaveIsStable`: a registry with `PosS` (sparse), `ParityHierS` (sparse, enableable, `tests/Storage/StorageParity.hpp`) and `Velocity` declared universal saves, loads, and saves again. Expected: the two saves are byte-identical (entries are sorted by hash, `ComponentStorageSerialization.hpp:141-142`, so the new iteration order must not leak into the bytes).
  - Existing suites `InspectorStorageTest`, `InspectorTest`, `StorageParity*`, `StorageInvariantFuzzTest`, `ComponentStorageFormatTest`, `ResourcePersistenceTest`, `ResourceStorageGuardTest` pass unchanged.
- [ ] **Step 2: Run them before the change.** Expected: PASS (they pin current behaviour).
- [ ] **Step 3: Implement it.**
- [ ] **Step 4: Run all three binaries, Debug and Release.** Expected: PASS.
- [ ] **Step 5: Commit.** `refactor(storage): ComponentStorage, ResourceStorage and the Inspector index per-id state through ComponentIdTable or growable vectors instead of MAX_COMPONENTS arrays (lane step 3)`

**Traps:**
- `StampCoarse<Par>` (`ComponentStorage.hpp:364-373`) is called once per visited chunk from View (`View.hpp:2513`), on parallel workers when `Par` is true. With `Par = true` it calls only `Find`, and a missing `IdState` is a **silent no-op** (no assert, no allocation): that View path returns early unless the chunk holds a sparse block for the id (`View.hpp:2505-2511`), so the state exists whenever there is something to stamp. With `Par = false` it uses `GetOrCreate`, keeping today's behaviour of stamping any id. Both stay `noexcept`; an allocation failure on the serial path terminates, as other `noexcept` allocations in the store do.
- `CoarseVersion(id)` (`:358-361`) returns 0 for an id without state, as today for an id never stamped.

### Task 9: Delete the ceiling

> **Review:** senior implementer. Needs Tasks 2-8. After this task cold ids are reachable.

**Files:**
- Modify: `include/Astra/Component/Component.hpp`: delete `:17-19` (the `ASTRA_MAX_COMPONENTS` macro), `:34` (`MAX_COMPONENTS`), and the comment phrase "Overridable like ASTRA_MAX_COMPONENTS" (`:21-23`, reword to "Overridable"). `:39-40` becomes `static_assert(MAX_SPARSE_COMPONENTS >= 1 && MAX_SPARSE_COMPONENTS <= 0x7FFF, "ASTRA_MAX_SPARSE_COMPONENTS must be in [1, 32767]");`.
- Modify: `include/Astra/Component/ComponentRegistry.hpp`: delete the temporary refusals at `:61`, `:476` and the assert and branch at `:757-765` ("raise ASTRA_MAX_COMPONENTS"). Step 1 of the `InstallOwned` contract comment (`:440`) becomes "id == INVALID_COMPONENT -> Refused." `InstallOwned` refuses `INVALID_COMPONENT` (keep it refused).
- Modify: `include/Astra/Component/ComponentModule.hpp:160`: `if (id == INVALID_COMPONENT)`.
- Modify: `include/Astra/Archetype/ArchetypeManager.hpp`:
  - `:333`, `:360`, `:573`, `:663`: `>= MAX_COMPONENTS` becomes `== INVALID_COMPONENT`. These stay register-only compares (the comment at `:573` calls the guard "load-bearing"; keep the comment, reworded: an unknown id then misses in `ColumnOf`).
  - `CreateArchetype` `:1383`: `mask.ForEachSetBit([&](ComponentID id) { ... })`.
- Modify: `include/Astra/Registry/Registry.hpp`: the `id >= MAX_COMPONENTS` tests at `:803`, `:823`, `:885`, `:930`, `:2296`, `:2477`, `:2509`, `:2898`, `:2985`, `:3091` become `== INVALID_COMPONENT`; the `ASTRA_ENSURE(id < MAX_COMPONENTS, ...)` in `Config::AddUniversal` (`:78`) becomes `id != INVALID_COMPONENT`. `:1725` becomes `id != INVALID_COMPONENT ? storage.KindOf(id) : StorageKind::Table`; `:1769` `if (id == INVALID_COMPONENT) continue;`; `:2443` and `:2869` drop the `id < MAX_COMPONENTS` clause in favour of `id != INVALID_COMPONENT`. `DeriveStoragePresence` `:3406` iterates the component registry's `ForEachComponent` (or `ComponentStorage::ForEachStore`) instead of raw ids.
- Modify: `include/Astra/Component/ResourceStorage.hpp`, `include/Astra/Registry/ComponentStorage.hpp`: delete the temporary refusals from Task 8.
- Modify: `include/Astra/System/SystemScheduler.hpp:921-941`: `outComp = comp.FirstSetBit(); outRes = res.FirstSetBit();` and the comment at `:924` says the "none" value is `INVALID_COMPONENT`. `:1012-1013` compare with `INVALID_COMPONENT`.
- Modify: `include/Astra/Archetype/Archetype.hpp:2310` comment, `include/Astra/Core/TypeContext.hpp:93` comment ("ComponentMask bit index == ComponentID" becomes "a hot id's mask bit equals the id").
- Modify: `premake5.lua:119-130`: delete the `ASTRA_MAX_COMPONENTS=192` define and its comment block.
- Tests (re-grep `grep -rn "MAX_COMPONENTS" tests` — sites at `3bda34b`):
  - `tests/Component/ComponentModuleTest.cpp:517`: `InstallOwned(MAX_COMPONENTS, ...)` refused becomes `InstallOwned(300, ...)` returns `Installed`, `GetComponentDescriptor(300)` non-null, `Size() == 1`. Comments at `:18`, `:218`, `:305` drop the id-budget wording.
  - `tests/Comprehensive/ResourceExhaustionTest.cpp:35-71` `MaxComponentTypes`: rewrite as described in Step 1. Its comment "64 by default" goes.
  - `tests/Registry/ArchetypeManagerTest.cpp:1001-1003`: "an id past the ceiling is refused" becomes "an id that names no column (300, and `INVALID_COMPONENT`) returns nullptr".
  - `tests/Registry/ArchetypeTest.cpp:32`, `:1144`, `:1193`, `:1244`: collect descriptors with `ForEachComponent` (or the descending variant from a vector reversed after collection).
  - Comments: `tests/Component/ComponentRegistryTest.cpp:705-710`, `RegistrationGuardTest.cpp:9`, `ResourceStorageGuardTest.cpp:6`, `tests/Registry/SparseStructureTestComponents.hpp:11`, `StorageQueryComponents.hpp:4`, `tests/Storage/StorageParity.hpp:9-15`, `StorageDeclarationTest.cpp:224`, and the id-budget note in `tests/TestComponents.hpp`. Each says: there is no ceiling; types past id 255 take the cold path. Keep the advice to reuse `tests/TestComponents.hpp` types (it keeps the binary small), but drop "an id >= ASTRA_MAX_COMPONENTS dies".
  - `ResourceStorageGuardTest`: its "over-MAX_COMPONENTS id must not OOB-write m_sparse" case becomes "a resource at a cold raw id is stored and found"; keep an `INVALID_COMPONENT` refusal case.
- Create: `tests/Core/NoCeilingGuardTest.cpp`, one test, `NoCeilingGuard.NoCeilingNamesLeft`, in the style of `tests/Core/WidthVariantGuardTest.cpp` (which reads test sources under `ASTRA_TEST_SOURCE_DIR`, defined at `premake5.lua:92`). It reads every `.hpp`/`.cpp` under `ASTRA_TEST_SOURCE_DIR` and under `std::filesystem::path(ASTRA_TEST_SOURCE_DIR).parent_path() / "include"`, skips its own file, and fails, naming file and line, on any `MAX_COMPONENTS` not preceded by `SPARSE_`, any `ASTRA_MAX_COMPONENTS`, and any `idToColumn`. (Review Focus 6, typed types asserted hot or cold outside AstraTestCold, is a review item, not a grep.)

**Interfaces:**
- Removes: `Astra::MAX_COMPONENTS`, `ASTRA_MAX_COMPONENTS`. Registration now refuses only `INVALID_COMPONENT`.

- [ ] **Step 1: Write the failing tests:**
  - `ResourceExhaustionTest.MaxComponentTypes` (rewritten; raw ids through `InstallRaw`, Task 2; no `TypeID` minted): on a fresh `ComponentRegistry` shared with a `Registry testRegistry(componentRegistry)`, install 300 raw descriptors at ids 1000..1299. Expected: every install returns `Installed`, `componentRegistry->Size()` grew by 300, `GetComponentDescriptor(1000)` and `(1299)` are non-null. Then `Entity e = testRegistry.CreateEntity();`, `testRegistry.AddComponentByID(e, 1299, &pos, sizeof(Position))` (`Registry.hpp:969`) with `Position pos{1, 2, 3}`. Expected: true; `testRegistry.GetComponentByHash(e, RawDescriptor(1299).hash)` (`Registry.hpp:1120`) points at a `Position` equal to `pos`; the entity's archetype has `GetColumnMeta().ColumnOf(1299) >= 0` and `GetMask().HasCold()`; `RemoveComponentByID(e, 1299)` (`:1043`) succeeds and `HasComponentByHash` is then false.
  - Extend Task 5's `ComponentRegistry.DescriptorReadRacesRegistration` to also install and read cold ids 1000..3000 (new pages published while readers run). Run it under TSan.
  - `ComponentRegistry.DescriptorPointerSurvivesColdRegistration` (Review Focus 1): on a fresh `ComponentRegistry`, install ids 10 and 300, keep both `GetComponentDescriptor` pointers, install ids 301..1300 (at least four more pages), and check both pointers still read the same `name` and `hash`.
  - `ComponentRegistry.ColdIdRegistersPastThreshold`: `InstallOwned` at 256 and at 65534 return `Installed`; at `INVALID_COMPONENT` returns `Refused`.
  - `Archetype.HotOnlyAllocatesNoColdStorage`: an archetype built from raw descriptors at hot ids 3, 7, 100, with hot add and remove edges set, has `!GetMask().HasCold()`, `firstColdColumn == columnCount`, and `EdgeBytes()` with no cold entries.
  - `NoCeilingGuard.NoCeilingNamesLeft`.
  The scheduler's conflict report for a cold id needs typed systems, so it is tested in AstraTestCold (Task 10, `ColdPath.ColdIdsInSchedulerMasks`). `SystemSchedulerOrdering.AmbiguityReportedForUnorderedResourceConflict` (`tests/System/SystemSchedulerTest.cpp:681`) covers the new `INVALID_COMPONENT` sentinel on the hot path.
- [ ] **Step 2: Run them.** Expected: FAIL (refusals still in place; guard finds names).
- [ ] **Step 3: Implement it.** Then `grep -rn "MAX_COMPONENTS" include tests premake5.lua scripts benchmark` must print only `MAX_SPARSE_COMPONENTS` and `ASTRA_MAX_SPARSE_COMPONENTS` lines.
- [ ] **Step 4: Regenerate and build.** The premake change needs a fresh project generation: `scripts/build.ps1 Debug` and `Release` do that. Run all three binaries, Debug and Release, each also with `--gtest_shuffle --gtest_repeat=3`. Expected: PASS.
- [ ] **Step 5: Commit.** `feat(component)!: no component-type ceiling -- MAX_COMPONENTS and ASTRA_MAX_COMPONENTS are deleted; registration refuses only INVALID_COMPONENT; ids >= kHotComponentThreshold take the cold path (lane step 3)`
  Commit body: "Breaking: consumers naming MAX_COMPONENTS, ASTRA_MAX_COMPONENTS, ComponentMask::WORD_COUNT/Data() or ArchetypeColumnMeta::idToColumn must move to kHotComponentThreshold, ComponentMask::ForEachSetBit and ColumnOf. Engine-core types must register first to stay hot."

**Traps:**
- AstraTest now registers more than 128 types with no raised ceiling; that is expected. Its count of minted ids at `3bda34b` is under 192, so with `H = 256` all its typed components stay hot unless a test mints more than about 60 new types. (With Q6 (b), `H = 128`, the ids from 128 up go cold in an order that depends on `--gtest_shuffle`; see Q6.)
- `RegisterComponent<T>` still refuses over-aligned types (`ComponentRegistry.hpp:768-772`); `RegistrationGuardTest` keeps that.

### Task 10: AstraTestCold — a binary in which most types are cold

> Needs Task 9.

**Files:**
- Modify: `premake5.lua:517-518`: `astraTestVariant("AstraTestCold", 64, 32, "tests/Variant/Cold")` (default widths, no extra defines).
- Modify: `scripts/run-tests.ps1:37` and `scripts/run-tests.sh` (the `for NAME in ...` list): add `AstraTestCold`. Update their header comments.
- Modify: `scripts/build.sh:67`: add `AstraTestCold` to the `make` target list. (`scripts/build.ps1` builds the whole solution and needs no change; `.github/workflows/ci.yml` calls the scripts and needs no change.)
- Create: `tests/Variant/Cold/ColdEnvironment.cpp`: a `::testing::Environment` registered with a namespace-scope `const auto* kColdEnv = ::testing::AddGlobalTestEnvironment(new ColdEnvironment);`. Its `SetUp`:
  1. touches `TypeID<Position>::Value()` and `TypeID<Velocity>::Value()` first (the "engine roster": hot);
  2. mints filler ids with `template<std::size_t N> struct ColdFiller { int v; };` instantiated through an index sequence of `kHotComponentThreshold`, calling `TypeID<ColdFiller<I>>::Value()` only while the last minted id is below `kHotComponentThreshold - 1`;
  3. asserts the next minted id is at least the threshold (`ASSERT_GE(TypeID<Health>::Value(), kHotComponentThreshold)`).
  Every other `tests/TestComponents.hpp` type is then cold.
- Create: `tests/Variant/Cold/ColdPathTest.cpp`.

**Interfaces:**
- Uses: everything above. Produces no API.

- [ ] **Step 1: Write the tests** (all use `tests/TestComponents.hpp` types: hot `Position`, `Velocity`; cold `Health`, `Transform`, `Name`, `PosS` (sparse), `EnTag` (enableable tag), `TrackedPos` (change-tracked), `Hierarchy` (enableable), `Timer`):
  - `ColdEnv.SplitIsFixed`: `TypeID<Position>::Value() < 256`, `TypeID<Velocity>::Value() < 256`, `TypeID<Health>::Value() >= 256`. Runs under shuffle: the environment runs before any test.
  - `ColdPath.AddGetRemove`: an entity with `Position` + `Health` + `Transform`; values read back; remove `Health` and `Transform`; `Has<Health>` false; the archetype mask `HasCold()` while a cold type is present and `!HasCold()` once only `Position` is left.
  - `ColdPath.ViewsMixHotAndCold`: 1000 entities, half with `Health`; `View<Position, Health>` visits exactly 500 with correct values; `Not<Health>` visits the other 500; `Any`/`OneOf` groups including a cold type behave as with hot types.
  - `ColdPath.SparseAndUniversalCold`: `PosS` (cold sparse) add/remove/view; `Timer` declared universal in `Registry::Config` while cold.
  - `ColdPath.EnableableCold`: `Hierarchy` and `EnTag` enable/disable on cold columns; enabled-only views skip disabled entities.
  - `ColdPath.ChangeDetectionCold`: `Changed<TrackedPos>` and `Added<TrackedPos>` fire on a cold tracked column.
  - `ColdPath.CommandsCold`: deferred add/remove/set-enabled of cold types through a command buffer.
  - `ColdPath.SaveLoadRoundTrip`: save (None and LZ4) and load a registry holding every storage kind with cold types. Expected: values, enable bits and storage kinds match.
  - `ColdArchive.LegacyStampRefusesColdId`: a writer stamped 7 serializing an archetype with a cold table id fails with `SizeMismatch` (Task 2's rule).
  - `ColdPath.ColdIdsInSchedulerMasks`: two systems that both `Writes<Health>`, with no declared order, on a `SystemScheduler` with `SetAmbiguityReporting(true)`. Expected: one warning whose text contains `"component id " + std::to_string(TypeID<Health>::Value())` (capture with `Astra::Testing::ScopedLogSink`, the pattern of `tests/System/SystemSchedulerTest.cpp:681-693`), and the two systems are not in one parallel group.
  - `ColdPath.ColdResource`: `Health` used as a resource (cold id): set, get, replace, remove; `GetResourceByID(TypeID<Health>::Value())` (`Registry.hpp:1517`) finds it.
  - `ColdPath.InspectorCountsColdChurn`: with an `Astra::Debug::ChurnTracker` on the registry (pattern of `tests/Debug/InspectorStorageTest.cpp:204`), add and remove `Health` on 10 entities. Expected: `Adds(TypeID<Health>::Value()) == 10` and `Removes(...) == 10`; an `Inspector` capture lists `Health` with its population.
  - `ColdPath.ManyColdTypes`: register 300 more filler types (a second index sequence, `ColdFiller2<N>`), create one entity with 40 of them, iterate, destroy. Expected: correct, ASan clean.
- [ ] **Step 2: Run them.** Expected: PASS (the code is in place since Task 9). Any failure here is a bug in Tasks 3-9: fix it in the task's file, with a regression test in AstraTest using raw ids where possible.
- [ ] **Step 3: Run all four binaries, Debug and Release, with `--gtest_shuffle --gtest_repeat=3`.** Expected: PASS.
- [ ] **Step 4: Commit.** `test(cold): AstraTestCold -- a variant binary whose global environment makes every type but Position and Velocity cold, covering table, sparse, universal, enableable, change-tracked, commands and save/load on the cold path (lane step 3)`

**Traps:**
- Nothing may mint a `TypeID` at static-initialization time in the Cold binary's sources before the environment runs; `ColdEnv.SplitIsFixed` catches it.
- `astraTestVariant` compiles `tests/TestMain.cpp` and `tests/Support/**.hpp`; do not add a second `main`.

### Task 11: Benchmark gate

> Needs Task 10, **and PR #14's View decision landed on the step-1 base.** The base's RangeFor code may still change with that decision (the open three-way RangeFor result); a gate measured before it would compare against code that will not ship. When it lands, rebase `feat/astra-component-cap` onto the new step-1 tip, set `BASE` to that tip, re-run Task 9's Step 5 and Task 10's Step 3, then gate. **Owner coordination:** the runs need a quiet machine (no games, no other builds). Schedule the window with the owner.

The gate (spec section 5.4): `BASE` (Task 1) versus the branch tip, median of three rounds, on this machine. A regression above 2% on any gate row fails the step. Gate rows (`benchmark/Benchmark.cpp` at `3bda34b`, plus Task 1's `GATE_ROWS`):
- `BM_CreateEntities`, `BM_CreateEntitiesBatch` (`:1317-1318`)
- `BM_IterateSingleComponent`, `BM_IterateTwoComponents`, `BM_IterateTwoComponentsHalf`, `BM_IterateTwoComponentsOne`, `BM_IterateThreeComponents`, `BM_IterateFiveComponents` (`:1327-1332`)
- `BM_RangeForSingleComponent`, `BM_RangeForTwoComponents`, `BM_RangeForTwoComponentsHalf`, `BM_RangeForThreeComponents`, `BM_RangeForFiveComponents` (`:1335-1339`)
- `BM_GetComponent`, `BM_GetMultipleComponents` (`:1350-1351`)
- `BM_CreateEntitiesTyped`, `BM_ArchetypeTransition` at 10k and 100k (Task 1 Step 4). The spec's list has no row that builds and hashes a component mask; these are the rows where the shipped build's 2-to-4-word hot mask shows.

Gate filter: `^BM_(CreateEntities|CreateEntitiesBatch|CreateEntitiesTyped|ArchetypeTransition|Iterate(SingleComponent|TwoComponents|TwoComponentsHalf|TwoComponentsOne|ThreeComponents|FiveComponents)|RangeFor(SingleComponent|TwoComponents|TwoComponentsHalf|ThreeComponents|FiveComponents)|GetComponent|GetMultipleComponents)/` (the `BM_ParallelIterate*` rows at `:1342-1347` do not match). Recorded, not gated: `BM_AddComponents`, `BM_RemoveComponents`, the `*Batch` add/remove rows, `BM_AddRemoveByID`, `BM_CommandBufferAddRemove`, the relation walks (`:1354-1358`) and `BM_Storage_*`.

**Files:**
- Modify: `benchmark/width_compare.ps1`: add parameters `-BaseExe <path>`, `-BranchExe <path>`, `-GateThreshold <double>` (default 10) and `-BaseLabel <string>` (default `32x8`). When both exes are given, skip the build and the staleness warning and use them in place of `$exeBranch` / `$exeBase` (`:108-109`); the s4_gate call (`:187`) passes `-Threshold $GateThreshold -BaseLabel $BaseLabel`. The defaults keep step 1's behaviour. Update the header comment.
- Modify: `bench-compare/RESULTS.md`: a "Lane step 3 (component cap)" section.

- [ ] **Step 1: Build both benchmarks.** `git worktree add --detach D:\dev\starworks\Astra-cap-base <BASE>`, then in that worktree `git cherry-pick <GATE_ROWS>` (a commit on a detached head that nothing else sees; it changes only `benchmark/Benchmark.cpp`). Without it the two new rows exist only on the branch, and `s4_gate.ps1` refuses branch-only rows other than `BM_Storage_*`. Expected: `git -C D:\dev\starworks\Astra-cap-base diff <BASE> --stat` lists only `benchmark/Benchmark.cpp`. In each worktree run `scripts/build.ps1 Release` (it generates the projects with the pinned premake and builds the whole solution, AstraBenchmark included), inside the machine-mode budget or through `lease run -- ...`. Never build while a benchmark round is running.
- [ ] **Step 2: Gate run.** `powershell -NoProfile -File benchmark\width_compare.ps1 -BaseExe <base>\bin\Release-windows-x86_64\AstraBenchmark\AstraBenchmark.exe -BranchExe <branch exe> -Rounds 3 -Reps 5 -Filter '<gate filter>' -GateThreshold 2 -BaseLabel <BASE short hash> -Out test-results\step3-gate`. Expected: exit 0 and `S4 GATE: 49 compared, 49 PASS` (15 spec rows at 3 sizes, plus 2 new rows at 2 sizes). Exit 3 means the desk was loud: nothing was measured; retry later. Exit 4 means a leg stayed loud: the table is not to be trusted; retry.
- [ ] **Step 3: If a row is NOISY or LOUD,** re-run that row with `-Reps 9` in another quiet window. A row whose 9-rep delta is still above 2% with a stable sign is a FAIL.
- [ ] **Step 4: If a row FAILS,** fix the code, not the threshold. Look first at, in order: `ComponentMask::HasAll` / `Test` not inlining (check with `/FAs` or `-S`), `ColumnOf` cold branch inlined into View's per-chunk setup, `GetComponentPointer` loading a pointer before the column (Task 7's `Columns()` must fold to a fixed offset), `Bitmap`'s 4-word compare not taking the SIMD loop (Task 3), and `GetAddEdge`'s branch. If only `BM_CreateEntitiesTyped` or `BM_ArchetypeTransition` fail and the build uses `H = 256`, the 4-word mask is the likely cause: re-run those rows at `H = 128` and bring both results to the owner as the Q6 decision; do not change the threshold without the owner.
- [ ] **Step 5: Record-only run.** Same command with the recorded rows' filter and `-GateThreshold 1000` (the verdicts are information). Expected: completes; deltas recorded.
- [ ] **Step 6: Write `bench-compare/RESULTS.md`:** machine, date, `BASE` and branch hashes, the gate table (`-Markdown` output; s4_gate's median is taken over every repetition of the three rounds), the record-only table, and the AstraTest binary size before and after (information).
- [ ] **Step 7: Commit.** `bench: lane step 3 gate -- pure-table rows within 2% of <BASE> (median of 3); width_compare takes explicit base and branch executables`
- [ ] **Step 8: Remove the base worktree** (`git worktree remove D:\dev\starworks\Astra-cap-base`).

### Task 12: Docs, Arcane sync notes and branch close

**Files:**
- Modify: `README.md`: near the storage section (the sparse-slot line at `:145`), add: "There is no limit on component types. Ids below `kHotComponentThreshold` (256, or the value the owner chose for Q6) take the fast path; register engine-core types first so they stay there. Registration refuses only `INVALID_COMPONENT`." Add a migration note for the removed names (the commit body of Task 9).
- Modify: `include/Astra/Serialization/BinaryArchive.hpp` history comment if Q1's final answer differs from what Task 2 built.

- [ ] **Step 1: Write the docs.**
- [ ] **Step 2: Final check.** Fresh Debug, Release and Dist builds; all four binaries pass with `--gtest_shuffle`. `grep -rn "MAX_COMPONENTS" include tests premake5.lua` shows only the sparse cap. `git diff --stat <BASE>..HEAD` lists no file under `bench-compare/` other than `RESULTS.md`.
- [ ] **Step 3: Request a whole-branch review** (superpowers:requesting-code-review) with the Review Focus list above.
- [ ] **Step 4: Commit.** `docs: no component-type limit; kHotComponentThreshold and the registration-order contract (lane step 3)`
- [ ] **Step 5: Hand to the owner** (owner-only steps): push, PR and merge order relative to step 1 and PR #14; then the Arcane sync, which must:
  - re-vendor Astra and bump the plugin ABI (`Source/Runtime/ArcaneCore/src/Arcane/Core/AbiVersion.hpp:10`, `kGamePluginABIVersion`, 61 at Arcane `a12f33e6`; read the current value at sync time). Plugins compile Astra headers, and `ComponentMask`, `ArchetypeColumnMeta`, `ArchetypeChunk` and `ComponentRegistry` all change layout;
  - rewrite the comment at `Source/Runtime/ArcaneEngine/src/Arcane/Plugin/PluginABI.hpp:699-700` to the new layout (`trackedColumns` is a vector sized to the archetype's tracked columns; there is no `MAX_COMPONENTS`);
  - add no `#define ASTRA_MAX_COMPONENTS` anywhere;
  - keep the registration order: the engine roster (`Source/Runtime/ArcaneEngine/src/Arcane/Scene/EngineRoster.hpp:34`), then the resources the host wants hot, then plugin and game types; and add a host-side check after roster registration that every roster type's id is below `Astra::kHotComponentThreshold` (a log warning, not a failure — Q7);
  - accept that binary archives written before the sync are format v5 at 32/8 and are already refused by step 1's width gate; step 3's record change changes nothing for them.

---

## Compatibility impact

| Surface | Change | Who acts |
|---|---|---|
| On-disk format | The archetype record holds no mask words. Q1 (b), the default: `BINARY_FORMAT_VERSION` stays 7 and v7 changes in place; v6 and older load with `ASTRA_LEGACY_ARCHIVE_MASK_WORDS` words (default 2 = the shipped 128-id build), and a 64/32 build already refuses them through step 1's width gate, so the default build never reads a legacy record. A v7 archive written by a step-1 build no longer loads; none exists outside the repo (Arcane vendors `fa5ff85`, format v5). Q1 (a): 7 → 8, and v7 joins the legacy path. | Nobody, unless a consumer built Astra with a non-default `ASTRA_MAX_COMPONENTS`: it must define `ASTRA_LEGACY_ARCHIVE_MASK_WORDS` to that build's word count to read its old (non-64/32) archives in a width variant. |
| Public headers | `MAX_COMPONENTS`, `ASTRA_MAX_COMPONENTS`, `ComponentMask::WORD_COUNT`, `ComponentMask::Data()`, `ArchetypeColumnMeta::idToColumn` and the fixed array members are removed. `ComponentMask` is a struct, 128 bytes, not trivially copyable. | Consumers naming those. Arcane names none in code. |
| Arcane plugin ABI | Layout of `ComponentMask`, `ArchetypeColumnMeta`, `ArchetypeChunk`, `ComponentRegistry`, `ComponentStorage`, `ResourceStorage` changes. Bump `kGamePluginABIVersion` at the sync. | Owner, at the Arcane sync. |
| Registration order | Types registered after 256 others are cold: correct, slower. | Hosts register engine-core types first (spec section 5). |
| Memory | Shipped 128-id build compared with `H = 256` (the `H = 128` figures in brackets). Per chunk object: about 4 KB less (`Column[128]` → `Column[n]`). Per archetype: metadata shrinks from about 2.8 KB (16-byte `ColumnDesc` and three 2-byte arrays, 128 entries each) to the `hotIdToColumn` index of 512 B [256 B, today's `idToColumn` size], three vector headers, 16 bytes per column and 2 bytes per enableable or tracked column. Hot edges: today two embedded arrays of 128 pointers, 1 KB per direction; after, 256 pointers, **2 KB per direction** [1 KB], allocated on an archetype's first edge in that direction (`Archetype.hpp:1641/1647` today); cold edges 16 bytes each. `ComponentMask`: 64 → 128 bytes either way (the cache-line alignment plus the spill vector). Per registry: `ComponentRegistry` hot page grows from 128 to 256 slots [unchanged], plus 2 KB of page pointers in each `ComponentIdTable`. | Information. |

## Benchmark impact (expected, to be measured in Task 11)

The main cost is the mask width. The shipped build's mask is `Bitmap<128>`, 2 words; the hot mask at `H = 256` is 4 words. Today `Bitmap::HasAll` and `operator==` compare the first 2 words with one SIMD op and the rest scalar (`Bitmap.hpp:68-127`), and `GetHash` combines every word (`:188-197`). Task 3 widens the SIMD loop to every word pair, so a compare is two 128-bit ops instead of one, and a hash is 4 chained combines instead of 2.

- **Typed create (`BM_CreateEntitiesTyped`, new gate row).** Every `CreateEntity<Ts...>` and `CreateEntityWith` builds a `CreationMask` (`Registry.hpp:2877-2888`) and looks it up in the archetype map, a hash plus at least one compare (`ArchetypeManager.hpp:1410-1414`). At `H = 256` that is about 2 more dependent combines and one more SIMD compare per entity: a few cycles on a path of tens of nanoseconds, so close to the 2% line. This is the row most at risk. At `H = 128` it is today's code.
- **Archetype transition (`BM_ArchetypeTransition`, new gate row).** Each add or remove is one hot edge load after `id < H`; the edge array is bigger (2 KB per direction at `H = 256`) but one entry is read. An edge miss builds and hashes a mask as above. Expected within noise.
- **Iteration (`BM_Iterate*`, `BM_RangeFor*`).** Archetype matching goes through `HasAll` and `Intersects` (no temporary mask any more, Task 3); per-chunk setup gains a `columns.data()` load and a `ColumnOf` branch; per-entity loops are unchanged. Expected within noise.
- **`BM_GetComponent`, `BM_GetMultipleComponents`.** One predictable `id < H` branch in `ColumnOf`; the column table address is a fixed offset from the chunk (Task 7), so no extra load. Expected within noise.
- **`BM_CreateEntities*` (empty entities).** Archetype creation walks `ForEachSetBit` instead of 128 ids, and the chunk object is smaller; expected neutral or faster.
- **Add/remove (recorded only).** One branch in `GetAddEdge` / `GetRemoveEdge`.
- **If the typed-create row fails at `H = 256` and codegen is not the cause:** the options are Q6 (b), or a one-entry cache on the typed create path (last creation mask and its archetype, compared before the map lookup). The cache is not planned; it would need the owner's go-ahead as a separate change.

## Test strategy (summary)

- **Unit, raw ids (AstraTest):** `ComponentMask` (Task 3), `ComponentIdTable` (Task 4), column metadata and edges (Tasks 6-7), and registry, archetype and storage behaviour past the threshold (Task 9) use raw ids and `tests/Support/RawDescriptors.hpp`. They mint no `TypeID`, so AstraTest's own types keep their ids and the suite's results do not depend on test order.
- **Characterization (AstraTest):** Tasks 5 and 8 are refactors; their tests pin today's behaviour and run before and after the change.
- **Differential (AstraTest):** `ComponentMaskFuzz.DifferentialVsStdSet` checks every `ComponentMask` operation against `std::set<ComponentID>` and the no-trailing-zero-word invariant that `==` and the hash depend on; `BitmapFuzz.HasAllAndEqualityAt256` covers the widened SIMD compare (Task 3).
- **Format (AstraTest and AstraTestLegacy):** the new record layout, bounds and round trips in AstraTest; v6 golden blobs (and v7 ones under Q1 (a)), legacy records and synthesized v5/v3/v2 archives in AstraTestLegacy (Task 2).
- **End to end, typed (AstraTestCold):** every storage kind, enableable, change-tracked, commands, views, resources, scheduler, Inspector and save/load with cold types (Task 10). Its environment fixes which types are hot.
- **Shared types:** typed tests use `tests/TestComponents.hpp` (`Position`, `Velocity`, `Health`, `Transform`, `Name`, `Timer`, `Hierarchy`, `PosS`, `EnTag`, `TrackedPos`) and `ParityHierS` from `tests/Storage/StorageParity.hpp`. The only new types are the Cold binary's fillers.
- **Sanitizers:** Tasks 4 and 5 under TSan (including `ComponentRegistry.DescriptorReadRacesRegistration`), Task 7 under ASan, everything in CI's ASan+UBSan and TSan legs through `scripts/run-tests.sh`.
- **Guard:** `NoCeilingGuard.NoCeilingNamesLeft` keeps the removed names out (Task 9).

## Decisions this plan made (and why)

- **D1. The sorted `columns` vector is the compact table.** It is already sorted by id for the merge-join (`Archetype.hpp:86-90`); a second sorted table would hold the same pairs.
- **D2. `ArchetypeColumnMeta::idToColumn` is deleted, not kept as an alias.** Deleting it makes the compiler list every site, including tests that index it with a raw id.
- **D3. The new record drops the mask field instead of replacing it with a count.** A count would repeat `descriptorCount`, which the record already writes (`Archetype.hpp:939-940`); a crafted archive can make both agree, so the check it would feed (`:1174-1183`) defends nothing. The real bounds stay: the descriptor count is bounded by the remaining bytes, and every descriptor must resolve. Legacy records keep their popcount check, because their mask words are on disk anyway.
- **D4. Legacy writers write real mask bits, not a synthetic code.** A synthesized v5 archive then matches what an old build wrote; an id that does not fit fails with `SizeMismatch`.
- **D5. Temporary `id >= MAX_COMPONENTS` refusals stay in place through Task 8.** Each task stays green; no id can reach a fixed array that has not been converted yet.
- **D6. AstraTest reaches cold ids only through raw ids.** A typed test that mints hundreds of types would push other suites' types cold in a shuffle-dependent way.
- **D9. `ComponentRegistry`'s slot flag is `std::atomic<bool>`.** `GetComponentDescriptor` reads it without the lock while a registration writes it; release after the descriptor is written and acquire on read make the descriptor visible before the flag.
- **D10. The chunk's column table is reached by a fixed offset from `this`, not a stored pointer.** A stored `Column*` costs a dependent load on every `GetComponent` and must be set before the constructor's `InitializeColumns` runs.
- **D11. The gate's two new rows are measured on the base too.** `GATE_ROWS` is one bench-only commit, cherry-picked onto the base worktree, so `s4_gate.ps1` sees the same rows on both sides.
- **D7. `ResourceStorage` uses `ComponentIdTable` too** (spec says "dense array plus a spill map"): one structure, one set of tests, and a resource's index stays reachable lock-free.
- **D8. The chunk move constructor is deleted.** It has no caller and cannot move trailing storage.

## Open decisions for the owner

- **Q1. Archive format for the archetype record.** One constant, `kArchetypeCountRecordVersion`, switches the tasks between (a) and (b).
  (a) Bump to v8 and amend the spec's "v7 is the last bump" wording — **recommended only if step 1 is merged or vendored before step 3 lands**: then v7 archives with mask words may exist outside the repo, and a new number keeps the two layouts apart.
  (b) Change v7 in place — **recommended, and the default the tasks build, while step 1 is neither merged nor vendored** (true today: Arcane vendors `fa5ff85`, format v5). The spec says v7 is the last bump three times (section 3.3, section 4 item 4, ruling A1); step 5's unknown-type skip and ASNP's width triple (section 6.3) are framed on v7; and with (b) the default 64/32 build never reads a legacy mask record, because the width gate refuses every pre-v7 archive first.
  (c) No format change: keep writing 2 words and refuse to save an archetype holding an id at or above 128 — not recommended: it reintroduces a ceiling on save.
- **Q2. How v7-and-older archives are read.**
  (a) A fixed legacy word count, `ASTRA_LEGACY_ARCHIVE_MASK_WORDS`, default 2; AstraTestLegacy defines 3 for its blobs — **recommended**.
  (b) Regenerate the checked-in v6 blobs from a 128-id historical tree so every binary uses 2.
  (c) Stop loading archives older than the new record at all.
- **Q3. Registry-wide cold storage structure.**
  (a) `ComponentIdTable`: a 256-slot hot page plus lazily allocated 256-slot pages behind 255 atomic pointers; O(1), pointer-stable, safe for lock-free readers — **recommended**, because `RegisterComponent`'s warm path and `GetComponentDescriptor` read without the lock today, and a hash map or sorted vector that grows under a reader is a use-after-free.
  (b) The spec's wording literally: hot arrays plus a `FlatMap<ComponentID, std::unique_ptr<Slot>>` for cold ids, with cold reads taking the registration mutex.
  (c) `std::deque<Slot>` indexed by `id - 256`, growing to the highest id ever registered.
- **Q4. Where the chunk's column table lives.**
  (a) Trailing storage in the chunk object's own allocation — **recommended**: no change to the arena layout math, no extra allocation, the chunk object shrinks.
  (b) Carved in the chunk arena like the disabled words: needs `ComputeLayoutBytesForCapacity` (`Archetype.hpp:174-198`) and its mirror changed and re-validated.
- **Q5. Cold-path test strategy.**
  (a) A fourth variant binary, AstraTestCold, plus raw-id unit tests in AstraTest — **recommended**.
  (b) Raw-id tests only (no end-to-end typed cold coverage).
  (c) Mint fillers in AstraTest's own `main` (makes every AstraTest type cold; loses hot-path coverage in the main suite).
- **Q6. The threshold value.** One constant; tests are written relative to it.
  (a) 256, as the spec decides — **recommended, and the default the tasks build.** Evidence: Arcane's own roadmap says the engine roster is approaching 128 and asks for the cap to rise above it (Arcane `docs/superpowers/specs/2026-10-05-arcane-1.0-roadmap.md:93`, item D25: physics, animation, net, AI, UI, building and inventory), and resources draw ids from the same counter. At 128, Arcane's later engine types and every game type would sit on the cold path, which is the case the threshold exists to avoid. The cost, in the shipped build: the hot mask goes from 2 words to 4 (two SIMD compares instead of one and 4 hash combines instead of 2 on every typed create and edge miss), hot edges 1 KB → 2 KB per direction per archetype, `hotIdToColumn` 256 B → 512 B. The new gate rows measure the first; Task 3 Step 5 measures both thresholds early.
  (b) 128: the shipped mask, edges and reverse index stay at today's sizes and the typed-create path is today's code, and AstraTest's ids from 128 up (about 60 types) get real typed cold coverage for free. Against: Arcane's roster tail goes cold as it grows; which AstraTest types are cold then depends on `--gtest_shuffle` (D6 and Review Focus 6 would be relaxed to "no test asserts hotness"; a cold-path failure reproduces with the printed `--gtest_random_seed`); needs a spec amendment. Choose this if Task 3 Step 5 or Task 11 shows `H = 256` failing the typed-create row by more than codegen fixes can recover.
  (c) 192 or another non-power-of-two multiple of 64: not recommended; it saves only one mask word and makes the reverse index an odd size.
- **Q7. Arcane's hot-roster check at sync.**
  (a) Log a warning when a roster type is cold — **recommended**: wrong order is slower, not incorrect.
  (b) Fail host start-up.
  (c) No check.

## Biggest risks

1. **The 2% gate on a noisy machine.** E-core placement and background load have produced spreads above 2% before. Mitigation: alternating rounds in one quiet window, `width_compare.ps1`'s desk check and LOUD/NOISY verdicts, 9-rep reruns.
2. **The 4-word hot mask on the typed-create path.** Every typed create hashes and compares a mask that is twice as wide in the shipped build. The spec's own create rows never measured it; the new `BM_CreateEntitiesTyped` row does, and it is the row most likely to fail the 2% gate. Task 3 Step 5 measures both thresholds before the rest of the work builds on one; Q6 is the fallback.
3. **`ComponentMask` no longer inlines as well as `Bitmap`.** The struct gains a vector and a branch; if `HasAll`, `Intersects` or `Test` stops inlining into View's archetype matching, iteration rows move. Task 3 Step 5 catches it early.
4. **Lock-free reads racing cold registration** (Review Focus 1-2). Mitigated by `ComponentIdTable`'s release/acquire publishing, the atomic slot flag and the two TSan tests.
5. **Legacy archive word count.** A consumer that built with a non-default `ASTRA_MAX_COMPONENTS` cannot read its old archives without defining the legacy macro. Only test builds did so in this repo.
6. **Test-order dependence of hot versus cold.** Mitigated by D6, the Cold binary's fixed split and its `ColdEnv.SplitIsFixed` check, and review (Review Focus 6).
7. **Q1 (b) silently stops reading step-1 v7 archives.** Safe only while none exists outside the repo; Task 2's first trap says how to check before choosing it. If step 1 is vendored first, use (a).
8. **The gate's base moves.** PR #14's View decision may change the base's RangeFor code; Task 11 waits for it and re-bases, or the gate compares against code that will not ship.
9. **Arcane ABI bump timing.** If step 3 is vendored separately from step 1, Arcane bumps twice; if together, once. The owner chooses the sync order.

---

## Appendix: step 4 typed-relations memo (not planned here)

The request for this plan called step 4 "relations". The lane spec's step 4 (section 6) is the registry visitor, `RemapEntities`, the per-entity partial snapshot and `Removed<T>`. It carries the two existing relationship kinds (`Parent`, `Link`) through those features. **Typed relationship edges are excluded from the lane** (section 11, "Typed relationship edges: not in the approved order"; ruling 20, 2026-10-09), and relationships as components are excluded by the 2026-10-05 storage ruling. Before anyone plans typed relations, the owner decides:

- **R1. Whether typed relations enter 1.0 at all.**
  (a) No: step 4 stays as the spec defines it; typed relations are a post-1.0 spec — **recommended**: the spec's order and exclusions stand, and step 4 is already large.
  (b) Yes, as a step 4b after step 4 lands, through a spec amendment.
  (c) Yes, folded into step 4.
- **R2. Storage model, if typed relations come.**
  (a) Extend `RelationshipGraph` with a kind id per edge (keeps the four stores separate, per the 2026-10-05 ruling) — **recommended**.
  (b) Pairs as components (flecs style) — excluded by section 11 and ruling 20; would reopen archetype explosion.
- **R3. Exclusivity.**
  (a) Per kind: each kind declares exclusive (one target, like `Parent`) or not — **recommended**.
  (b) All non-exclusive.
- **R4. Edge payload.**
  (a) No payload in the first version — **recommended**.
  (b) A fixed-size trivially copyable payload per kind.
- **R5. Query integration.**
  (a) None: graph walks only, as today — **recommended** (the unified View is excluded by section 11).
  (b) Relationship filters in `View`.
- **R6. `RelationshipKind` in step 4's visitor (`RelationshipDelta`, spec section 6.1).**
  (a) Keep the enum at `Parent = 0, Link = 1` but reserve the values above 1 for user kinds, and write it as `uint8_t` on the wire in ASNP so a later step can add kinds without a format break — **recommended**, because step 4 fixes the wire layout.
  (b) Make it an open id now.
- **R7. Cleanup when a target dies.**
  (a) Per kind: remove the edge (default) or destroy the source (like a cascading `Parent`) — **recommended**.
  (b) Always remove the edge.
- **R8. Serialization and remap.** Whichever model is chosen, typed edges go through the same binary block, `RemapEntities` and ASNP paths as `Parent` and `Link` (spec sections 6.2-6.3); no separate path — **recommended**.
