# Astra lane step 3 (hot id, no component cap) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Astra stops having a component-type ceiling. `MAX_COMPONENTS` (128 shipped, 192 in the test binaries) is deleted. A constexpr `kHotComponentThreshold` = 256 becomes a fast path: ids below it keep today's O(1) bit, column and edge lookups, and ids at or above it ("cold" ids) work through compact, pay-for-what-you-use structures. Registration refuses only `INVALID_COMPONENT` (65535). Pure-table hot paths stay within 2% of the base.

**Architecture:** This is upstream-first work in the Astra repo, on a branch stacked on step 1 (`feat/astra-entity-32x32`). The work goes in this order:
1. Change the archetype record in the archive so that it no longer depends on the build's mask width (format v8, see decision Q1).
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
- The archive's archetype record changes to a component count (format v8). This needs an owner decision because spec section 3.3 says v7 is the lane's last bump (Q1). The tasks build the recommended answer.
- Archives at v7 and older are read with a fixed legacy mask width, `ASTRA_LEGACY_ARCHIVE_MASK_WORDS` (default 2, the shipped 128-id build). AstraTestLegacy defines 3, because its checked-in blobs were written by a 192-id build (Q2).
- The registry-wide id-indexed arrays use one paged table (`ComponentIdTable<T>`: an inline hot page of 256 slots plus lazily allocated pages of 256 behind a fixed directory of atomic pointers), not a sorted vector or a hash map. This differs from the spec's wording "sorted structure or hash" (section 5.1) and "spill maps" (section 5.3 D), for the reason given in Q3.
- The per-archetype compact column table **is** the `columns` vector, already sorted by id. There is no second copy. Spec section 5.2 lists a "compact idToColumn" and the sorted columns as two rows; they hold the same information.
- The chunk's column table is one allocation with the chunk object (trailing storage), the spec's second option (section 5.2 table, "one allocation owned by the chunk"). It is not carved in the chunk arena, so the capacity and layout math in `Archetype::ComputeLayoutBytesForCapacity` does not change (Q4).
- Cold paths are tested end to end in a new variant binary, AstraTestCold, whose global environment mints ids up to 255 before any test runs. In AstraTest itself, cold ids are reached only through raw ids (`InstallOwned`, hand-built masks and metadata), so its coverage does not depend on test order (Q5).

**Citations:** all lines are from `feat/astra-entity-32x32` at `453fcdb`, the tip step 3 starts from. Re-read every line before editing. If Task 1 finds the base has moved, re-grep before each task: the grep commands are given with each task.

## Global Constraints

- `ComponentID` stays `uint16_t`. `INVALID_COMPONENT` (`include/Astra/Component/Component.hpp:15`) is the only refused id. `TypeContext::GetOrAssignComponentID` (`include/Astra/Core/TypeContext.hpp:106-151`) already returns it when the counter would pass 65534 (`:141`). It does not change.
- `inline constexpr ComponentID kHotComponentThreshold = 256;` lives in `Component.hpp`. It is a fast path, not a maximum. An id equal to it is legal. It is not configurable by macro (spec section 8.2: step 3's threshold is compile-time).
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

1. **A cached descriptor pointer that dangles when a cold id registers** (risk 8). Task 5's `SlotsArePointerStableAcrossInstalls` pins this for hot ids; Task 9's `DescriptorPointerSurvivesColdRegistration` holds `GetComponentDescriptor` pointers for a hot id and a cold id, installs 1000 more raw ids across four new pages, and checks both pointers still read the same descriptor. Run both under ASan.
2. **A lock-free reader racing a cold registration.** `RegisterComponent`'s warm path reads the per-id `registered` flag without the lock (`ComponentRegistry.hpp:61-63`). Today that is safe because the array never moves. After Task 5 the cold slot's page may be allocated by another thread at the same time. Task 4's `ConcurrentFindDuringGrowth` must pass under TSan.
3. **An archive misread across the v7/v8 boundary** (risk 13). A v7 archive must load through the legacy mask-word path and never be parsed as a count, and the reverse (Task 2, `LegacyGolden.V7BlobsLoad` in AstraTestLegacy, `FormatV8.*` in AstraTest). The archetype record is untrusted input: every count is bounded before allocation.
4. **The pure-table hot path paying for cold support.** `ComponentMask::HasAll`, `ColumnOf`, `GetComponentPointer` and `GetAddEdge` each gain one predictable branch (`id < 256` or `spill.empty()`). The cold side must be out of line (`ASTRA_NOINLINE`) so it does not bloat the inlined hot path. Task 11's gate is the check.
5. **A hand-built `ArchetypeColumnMeta` in a test that still writes the old fields.** After Task 6 the arrays are vectors. A test that sets `columnCount = 1` and writes `columns[0]` would index an empty vector. Task 6 converts every such site to `ArchetypeColumnMeta::FromDescriptors`, and `InitializeColumns` asserts `columns.size() == columnCount`.
6. **Cold-id determinism in tests.** Under `--gtest_shuffle`, which types are hot in AstraTest depends on order. No AstraTest test may assert that a TypeID-minted type is hot or cold; AstraTest reaches cold ids only through raw ids (decision D6). AstraTestCold fixes the split in its global environment and asserts it (Task 10). Reviewers check each new AstraTest test for this.

## Order, parallel work, reviews and owner steps

| Task | Needs | May run alongside | Review | Owner-only |
|---|---|---|---|---|
| 1 Base, baseline, spec amendment | — | 4 | — | Q1 answer before Step 4 |
| 2 Archive format v8 | 1 | 4 | **security** + senior | Q1, Q2 answers |
| 3 `ComponentMask` | 2 | 4 | senior (hot path) | — |
| 4 `ComponentIdTable` | 1 | 2, 3 | senior (concurrency) | Q3 answer |
| 5 `ComponentRegistry` on the table | 2, 4 | 6, 7, 8 | senior (concurrency, lifetime) | — |
| 6 Column metadata, `ColumnOf` | 3 | 5, 8 | senior (every hot path) | — |
| 7 Chunk column table, edges, scratch | 6 | 5, 8 | senior (memory safety) | Q4 answer |
| 8 Stores off fixed arrays | 4 | 5, 6, 7 | senior | — |
| 9 Delete the ceiling | 2-8 | — | senior | — |
| 10 AstraTestCold | 9 | — | standard | Q5 answer |
| 11 Benchmark gate | 10 | — | standard | quiet-machine window |
| 12 Docs, close | 11 | — | whole-branch review | push, PR, merge order, Arcane sync and ABI bump |

Tasks that "may run alongside" touch disjoint files, but each runs in its own worktree off the branch and merges back before the next dependent task starts. Task 6 is large; run it alone if the controller cannot review two senior tasks at once.

---

### Task 1: Base branch, baseline and spec amendment (docs only)

**Files:**
- Modify: `docs/superpowers/specs/2026-10-09-astra-1.0-lane-design.md`. Bring it over with `git checkout 88d06c2 -- docs/superpowers/specs/2026-10-09-astra-1.0-lane-design.md` if the base does not already carry it (it does at `453fcdb`).

**Interfaces:**
- Produces: branch `feat/astra-component-cap`, worktree `D:\dev\starworks\Astra-cap`, which every later task commits to; the recorded base commit `BASE` used by Task 11.

- [ ] **Step 1: Confirm the base.** In the Astra repo, run `git rev-parse feat/astra-entity-32x32`. Expected: `453fcdb...`. If it differs, step 1 has moved on: record the new hash as `BASE`, re-run the greps listed in each task before editing, and tell the controller. Run `git status --short` in the base worktree; uncommitted changes there are not part of `BASE`.
- [ ] **Step 2: Branch.** `git worktree add -b feat/astra-component-cap D:\dev\starworks\Astra-cap feat/astra-entity-32x32`.
- [ ] **Step 3: Baseline.** Build Debug and Release (`scripts/build.ps1 Debug`, `scripts/build.ps1 Release`) and run `scripts/run-tests.ps1 <Config>` for both. Expected: all three binaries (AstraTest, AstraTestNarrow, AstraTestLegacy) pass. Record the test counts; later tasks compare against them.
- [ ] **Step 4: Amend the spec (only if the owner chose Q1 (a)).** In section 3.3, the sentence that calls v7 "the lane's last format bump" and the same phrase in section 4 item 4 become: "v7 is the last bump for steps 1 and 2. Step 3 bumps to v8, because the archetype record's mask words depended on the build's `MAX_COMPONENTS` and cannot hold a cold id (step 3 plan, decision Q1). Steps 4 to 7 do not bump." Add one line to section 5: "Archive: format v8 replaces the archetype record's mask words with a `u32` component count; v7 and older are read with `ASTRA_LEGACY_ARCHIVE_MASK_WORDS` words." Add a ruling line in section 12 with the date of the owner's decision.
- [ ] **Step 5: Commit.** `docs(spec): lane step 3 bumps the archive to v8 for the archetype record (owner decision Q1)`

### Task 2: Archive format v8 — the archetype record stores a count, not mask words

> **Review:** security review (untrusted-input parsing) and senior implementer.

The archetype record today writes `ComponentMask::WORD_COUNT` words (`Archetype.hpp:916-919`), which is 2 in the shipped build and 3 in the test binaries, so archives are already not portable between the two. The loader reads the same number of words (`:1046-1050`) and uses them only for their popcount (`:1181`); it rebuilds the real mask from the resolved descriptors (`:1158-1172`). A cold id cannot be written as a fixed set of words at all. v8 writes the popcount directly.

This task runs while `ComponentMask` is still `Bitmap<MAX_COMPONENTS>`; Task 3 changes only the legacy word helper.

**Files:**
- Modify: `include/Astra/Serialization/BinaryArchive.hpp`:
  - `:110` `BINARY_FORMAT_VERSION = 8`; add a v8 line to the history comment (`:90-109`): "v8: an archetype record stores a u32 component count in place of the mask words, whose number depended on the build."
  - Add, next to it:
    ```cpp
    #ifndef ASTRA_LEGACY_ARCHIVE_MASK_WORDS
        #define ASTRA_LEGACY_ARCHIVE_MASK_WORDS 2u   // the shipped 128-id build
    #endif
    // First format whose archetype record holds a component count instead of mask words.
    inline constexpr uint16_t kArchetypeCountRecordVersion = 8;
    // Mask words an archetype record holds in an archive older than kArchetypeCountRecordVersion.
    inline constexpr std::size_t kLegacyArchiveMaskWords = ASTRA_LEGACY_ARCHIVE_MASK_WORDS;
    static_assert(kLegacyArchiveMaskWords >= 1 && kLegacyArchiveMaskWords <= 4,
                  "ASTRA_LEGACY_ARCHIVE_MASK_WORDS must be 1..4 (ids 0..255)");
    ```
    If the owner chooses Q1 (b), set `kArchetypeCountRecordVersion = 7` and leave `BINARY_FORMAT_VERSION` at 7; then skip Step 1 and `V7BlobsLoad` (an old-layout v7 blob is exactly what (b) stops reading) and make `FormatV8.VersionIsEight` check 7. Nothing else in this task changes.
- Modify: `include/Astra/Archetype/Archetype.hpp`:
  - `Serialize` (`:913-919`): when `writer.GetVersion() >= kArchetypeCountRecordVersion`, write `writer.WriteCount32(m_mask.Count())`. Otherwise write `kLegacyArchiveMaskWords` words from `Detail::LegacyMaskWord(m_mask, w)`. If the mask has any id at or above `64 * kLegacyArchiveMaskWords`, set the writer's error to `SerializationError::SizeMismatch` (the way `BinaryWriter.hpp:232` does) and return; never truncate.
  - Add `Detail::LegacyMaskWord(const ComponentMask&, std::size_t w)` and `Detail::MaskFitsLegacyWords(const ComponentMask&)` beside `MakeComponentMask` (`:45-51`). In this task they read `mask.Data()[w]` (0 past `WORD_COUNT`) and test the bits above `64 * kLegacyArchiveMaskWords`.
  - `Deserialize` (`:1046-1050`): for `reader.GetVersion() >= kArchetypeCountRecordVersion` read a `uint32_t diskCount`; otherwise read `kLegacyArchiveMaskWords` words into a local array and set `diskCount` to their total popcount. Delete the local `ComponentMask mask`. `:1181` becomes `if (diskCount != archived.size())`. Keep the CR-4 comment (`:1158-1167`), reworded to say the record carries a count (v8) or the saving run's mask words (older).
- Modify: `include/Astra/Archetype/ArchetypeManager.hpp:1057-1067`: `kMinBytesPerArchetype` stops being `constexpr`. Its mask term becomes `sizeof(uint32_t)` when `reader.GetVersion() >= kArchetypeCountRecordVersion`, else `kLegacyArchiveMaskWords * sizeof(uint64_t)`. Update the comment.
- Create: `tests/Support/ArchiveRecord.hpp`, namespace `Astra::TestSupport`: `void WriteArchetypeMaskField(Astra::BinaryWriter& w, const Astra::ComponentMask& mask)`, which writes exactly what `Archetype::Serialize` writes for `w.GetVersion()`. Every hand-built archetype record in the tests calls it.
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
  `MakeDescriptor<T>(id, meta)` is at `ComponentRegistry.hpp:318-319`; `TypeID<T>::Hash()` is a compile-time value and mints nothing. Callers set up the type context with the `InstalledContext` helper pattern (`ComponentModuleTest.cpp:27-30`) and take the module token from `Astra::Detail::CurrentModuleIdentity().token`. A fresh `ComponentRegistry` holding only raw descriptors may use any id. A registry that also holds typed components (for example one owned by a `Registry`) uses raw ids of 1000 and above, so they never collide with the ids AstraTest's typed components mint (fewer than 300).

- Modify (switch to the helper): `tests/Serialization/BinarySerializationTests.cpp:938-943`, `tests/Serialization/LoadRobustnessTest.cpp:173-178` and `:245-248`, `tests/Variant/Legacy/LegacyFormatTest.cpp:186-188` and `:330-331`. Re-grep: `grep -rn "WORD_COUNT" tests`.
- Modify: `tests/Serialization/ComponentStorageFormatTest.cpp:165` (`EXPECT_EQ(Astra::BINARY_FORMAT_VERSION, 7u)`) to `8u`.
- Create: `tests/Serialization/FormatV8Test.cpp`.
- Modify: `tests/Variant/Legacy/LegacyGoldenTest.cpp`: add `DISABLED_WriteV7Blobs` and `V7BlobsLoad`, copies of the v6 pair (`:49-84`) with the names and the expected version changed.
- Create (generated, Step 1): `tests/Variant/Legacy/data/v7_none.bin`, `tests/Variant/Legacy/data/v7_lz4.bin`.
- Modify: `premake5.lua:517-518`: `astraTestVariant` (`:494-516`) takes an optional fifth argument, a list of extra defines. AstraTestLegacy passes `{ "ASTRA_LEGACY_ARCHIVE_MASK_WORDS=3" }`, with a comment: its v6 and v7 blobs were written by a build whose mask had 3 words.

**Interfaces:**
- Produces: `Astra::kArchetypeCountRecordVersion`, `Astra::kLegacyArchiveMaskWords`, `ASTRA_LEGACY_ARCHIVE_MASK_WORDS`, `Astra::Detail::LegacyMaskWord`, `Astra::Detail::MaskFitsLegacyWords`, `Astra::TestSupport::WriteArchetypeMaskField`, `Astra::TestSupport::RawDescriptor`, `Astra::TestSupport::InstallRaw`, `Astra::TestSupport::InstallRawRange`. Task 3 re-implements the two `Detail` helpers over the new mask.

- [ ] **Step 1: Generate the v7 golden blobs on the unchanged tree.** Add only `DISABLED_WriteV7Blobs` (assert `HeaderVersion(bytes) == 7u`, "only regenerate on a tree that writes format v7"). Build AstraTestLegacy Debug and run `AstraTestLegacy --gtest_also_run_disabled_tests --gtest_filter=LegacyGolden.DISABLED_WriteV7Blobs`. Expected: two files in `tests/Variant/Legacy/data/`. Check with a hex dump that the first archetype record holds 3 mask words, as `v6_none.bin` does (in `v6_none.bin`, archetype index 1 is at offset `0xa6`, followed by three words `2, 0, 0`). Commit them alone: `test(legacy): v7 golden blobs written by the pre-v8 tree`
- [ ] **Step 2: Write the failing tests.**
  - `FormatV8.VersionIsEight`: `BINARY_FORMAT_VERSION == 8` and `kArchetypeCountRecordVersion == 8`.
  - `FormatV8.ArchetypeRecordStartsWithCount`: build a registry with one entity holding `Position` and `Velocity` (`tests/TestComponents.hpp`). Get its archetype with `reg.GetArchetypeManager()->FindArchetype<Position, Velocity>()` (`ArchetypeManager.hpp:690-694`) and call its public `Serialize` on a headerless `BinaryWriter` (headerless streams use the current version, `BinaryArchive.hpp:261`). Expected: the first 4 bytes are `uint32_t{2}` and the next 8 bytes are the archetype's entity count, `uint64_t{1}`.
  - AstraTestLegacy, `LegacyFormat.V7RecordKeepsMaskWords`: the same archetype serialized after `WriteHeader` with `header.version = 7` (compression None). Expected: right after the 32-byte header come `kLegacyArchiveMaskWords` (3 in that binary) words whose total popcount is 2, then the entity count.
  - `FormatV8.CountDisagreeingWithDescriptorsIsCorrupt`: the hand-built record of `BinarySerializationTests.cpp:938`, with the count field written as 2 and one descriptor. Expected: the load fails with `CorruptedData`.
  - `FormatV8.ArchetypeCountBoundedByRemainingBytes`: the hand-built manager stream of `LoadRobustnessTest.cpp:238-252`, with the archetype count set to 1'000'000 and one record present. Expected: `CorruptedData` from the `CountExceedsRemaining` bound (`ArchetypeManager.hpp:1068`), now computed with the v8 minimum record size, before any allocation proportional to the count.
  - `FormatV8.RoundTripAllStorages`: entities with `Position` (table), `PosS` (sparse), `EnTag` (enableable tag) and `Velocity` declared universal in the `Registry::Config`; save with `CompressionMode::None` and `LZ4`, load, compare values and enable bits.
  - AstraTestLegacy, `LegacyGolden.V7BlobsLoad`: both v7 blobs load and `LegacyFixture::Expect` passes. `LegacyGolden.V6BlobsLoad` still passes.
  - AstraTestLegacy, the existing v5/v3/v2 synthesized-archive cases in `LegacyFormatTest.cpp` still pass (they now write their mask words through the helper).
- [ ] **Step 3: Run them.** Expected: FAIL (`kArchetypeCountRecordVersion` does not exist; version is 7).
- [ ] **Step 4: Implement it** as listed under Files.
- [ ] **Step 5: Run all three binaries, Debug and Release.** Expected: PASS. Re-grep `grep -rn "WORD_COUNT\|\.Data()" include/Astra/Archetype` returns only the `Detail` helpers.
- [ ] **Step 6: Commit.** `feat(serialization): format v8 -- the archetype record stores a u32 component count instead of build-dependent mask words; v7 and older read ASTRA_LEGACY_ARCHIVE_MASK_WORDS words (lane step 3)`

**Traps:**
- `Registry.hpp:3192`, `:3210` and `:3568` gate on `>= 6` and `>= 7`. They stay as they are; v8 is a superset.
- `BinaryWriter`'s version follows the header it stamps (`BinaryWriter.hpp:184`); a test that wants a legacy record must stamp the header before calling `Serialize`.
- `LegacyFormatTest.cpp:175-176` explains why its version stamp is a hardcoded 3. Do not replace it with `BINARY_FORMAT_VERSION - n`.
- `WidthVariantGuard.DefaultBinaryStampsNoPreV7HeaderUnlessMarked` (`tests/Core/WidthVariantGuardTest.cpp:76`) flags pre-v7 stamps in the default binary. A v7 stamp is allowed there, but keep every stamped-legacy test of this task in AstraTestLegacy anyway: the default AstraTest binary still has ids up to about 190 until Task 9, which do not fit 2 legacy words.
- At this point AstraTest still builds with `ASTRA_MAX_COMPONENTS=192` and the legacy default of 2 words. That is consistent: nothing in AstraTest writes or reads a v7-or-older archetype record (checked: the only header stamp outside `tests/Variant` is `WidthGateTest.cpp:182`, a v5 archive refused by the width gate before any record is read).

### Task 3: `ComponentMask` — hot bitmap plus spill

> **Review:** senior implementer (hot-path performance). Can run in parallel with Task 4.

**Files:**
- Modify: `include/Astra/Component/Component.hpp`:
  - After `INVALID_COMPONENT` (`:15`) add `inline constexpr ComponentID kHotComponentThreshold = 256;` with the comment "Fast path, not a maximum: ids below this are a bit in the hot bitmap and an index in every hot table. Any id except INVALID_COMPONENT is legal." Add `static_assert(kHotComponentThreshold % 64 == 0)`.
  - Replace `:46` `using ComponentMask = Bitmap<MAX_COMPONENTS>;` with the struct below. `Bitmap` (`include/Astra/Container/Bitmap.hpp`) does not change.
- Modify: `include/Astra/Archetype/ArchetypeManager.hpp:1890`: `FlatMap<ComponentMask, Archetype*, ComponentMaskHash>`.
- Modify: `include/Astra/Archetype/Archetype.hpp`: re-implement `Detail::LegacyMaskWord` and `Detail::MaskFitsLegacyWords` (Task 2) over `mask.hot.Data()` and `mask.HasCold()`.
- No change needed at `include/Astra/Archetype/ArchetypeChunkPool.hpp:328` (`componentsToMove.None()`) or `Archetype.hpp:2057` (`src & dst`): both now call the struct's members.
- Modify: `tests/Support/ArchiveRecord.hpp` to use the same helpers.
- Create: `tests/Component/ComponentMaskTest.cpp`.

```cpp
struct ComponentMask
{
    using Word = std::uint64_t;
    static constexpr std::size_t HOT_WORDS = Bitmap<kHotComponentThreshold>::WORD_COUNT;   // 4

    Bitmap<kHotComponentThreshold> hot{};   // id < kHotComponentThreshold, bit == id
    std::vector<Word> spill;                // word i holds ids [256 + 64i, 256 + 64i + 63]; never ends in a zero word

    ComponentMask& Set(ComponentID id);     // INVALID_COMPONENT: assert, no-op
    ComponentMask& Reset(ComponentID id);   // trims trailing zero words
    bool Test(ComponentID id) const noexcept;         // INVALID_COMPONENT -> false
    bool HasAll(const ComponentMask& o) const noexcept;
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
- The cold side of `Set`, `Reset`, `Test`, `HasAll`, `operator&` and `operator|` is a separate `ASTRA_NOINLINE` member, called behind `if (id >= kHotComponentThreshold) ASTRA_UNLIKELY` or `if (!o.spill.empty()) ASTRA_UNLIKELY`.
- Query.hpp (`:537-665`), View.hpp (`:824-900`, `:1834-1856`, `:3021-3046`) and SystemScheduler.hpp (`:790-833`, `:1058-1061`) use only `Test`, `HasAll`, `Any`, `Set`, `Reset`, `None`, `&`, `|`, `|=` and `Count`, so they stay source-compatible. Re-grep: `grep -rn "ComponentMask" include | grep -v "const ComponentMask&"`.

**Interfaces:**
- Produces: `Astra::kHotComponentThreshold`, `Astra::ComponentMask` (above), `Astra::ComponentMaskHash`. Removes `ComponentMask::WORD_COUNT`, `Data()` and `BatchHasAll` from the mask (they stay on `Bitmap`).

- [ ] **Step 1: Write the failing tests** in `ComponentMaskTest.cpp` (raw ids only; no `TypeID` is minted):
  - `ComponentMask.HotIdIsBitEqualToId`: `Set(5)`, `Set(255)`. Expected: `hot.Test(5)`, `hot.Test(255)`, `spill.empty()`.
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
- [ ] **Step 2: Run them.** Expected: FAIL (compile: `kHotComponentThreshold`, `spill` do not exist).
- [ ] **Step 3: Implement it.** Keep `#include "../Container/Bitmap.hpp"` and add `<vector>`.
- [ ] **Step 4: Run all three binaries, Debug and Release.** Expected: PASS. Re-run `BitmapTest` and `BitmapFuzzTest`; they test `Bitmap` directly and must not change.
- [ ] **Step 5: Quick benchmark smoke (information only).** Build AstraBenchmark Release and run `--benchmark_filter=^BM_(IterateTwoComponents|GetComponent|CreateEntities)/100000$ --benchmark_repetitions=3` against the same filter on `BASE`. A delta above 3% here is a signal to look at codegen now (for example `HasAll` not inlining) rather than at Task 11.
- [ ] **Step 6: Commit.** `feat(component): ComponentMask is a 256-id hot bitmap plus a spill bitset for cold ids; kHotComponentThreshold = 256 (lane step 3)`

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
        bool present = false;                  // a registered descriptor lives in desc
        uint32_t owner = 0;
        ModuleToken metaModule = nullptr;
    };
    ```
    plus `std::size_t m_presentCount = 0;` (written under `m_registrationMutex`). Rewrite the member comment (`:928-938`): slots never move, so `GetComponentDescriptor` pointers stay valid for every id; cold slots live in pages allocated on first registration.
  - `RegisterComponent` (`:61-63`): `Slot* s = m_slots.Find(id)`; the warm path is `s && s->registered.load(acquire)`. Under the lock, `Slot& s = m_slots.GetOrCreate(id)`.
  - `GetComponentDescriptor` (`:242`): `const Slot* s = m_slots.Find(id); return (s && s->present) ? &s->desc : nullptr;`. It must not read a `ComponentMask` spill, which can reallocate under a concurrent registration.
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
  - `ComponentRegistry.OverrideAndReleaseKeepCount`: `InstallOwned(7, owner 1, ...)` returns `Installed`; `InstallOwned(7, owner 2, ...)` returns `Overrode`; `Size() == 1`; `ReleaseModule(2)` (`ComponentRegistry.hpp:570`) restores owner 1's descriptor (`GetOwner(7) == 1`) and `Size()` is still 1; `ReleaseModule(1)` leaves `Size() == 0` and `GetComponentDescriptor(7) == nullptr`. The existing module shadow and release tests in `ComponentModuleTest.cpp` pass unchanged.
- [ ] **Step 2: Run them before the change.** Expected: PASS. These tests pin today's behaviour (this task is a refactor); run them again after Step 3.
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
- Replace every `idToColumn[x]` with `ColumnOf(x)`. Production sites at `453fcdb` (re-grep `grep -rn "idToColumn" include`):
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
  - `ArchetypeColumnMeta.HotOnlyHasNoColdSuffix`: ids 3, 7, 200. Expected: `firstColdColumn == columnCount == 3`, `ColumnOf(7) == 1`, `ColumnOf(8) == -1`, `ColumnOf(300) == -1`.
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
  - `:1170` `Column m_columns[MAX_COMPONENTS]{}` (4 KB per chunk object) becomes `Column* m_columns{nullptr};`, pointing at `meta->columnCount` `Column`s stored directly after the chunk object in the same allocation. Place the pointer next to `m_meta` (`:1164`) so the hot header stays together.
  - `CreateChunk` (`:1297-1311`; `Chunk` is `ArchetypeChunk`, `:1182`): allocate `::operator new(sizeof(Chunk) + n * sizeof(Column), std::align_val_t{alignof(Chunk)})` with `n = meta->columnCount`, value-initialize the `n` trailing `Column`s, then placement-new the chunk. `sizeof(Chunk)` is a multiple of `alignof(Chunk)`, and `alignof(Column) <= alignof(Chunk)` (add a `static_assert`).
  - The chunk constructor (`:984-995`) calls `InitializeColumns()`, which writes `m_columns`, so `m_columns` must be set **in the constructor's member initializer**, before that call: `m_columns(reinterpret_cast<Column*>(reinterpret_cast<std::byte*>(this) + sizeof(ArchetypeChunk)))`. Setting it after placement-new is too late.
  - `ChunkDeleter` (`:1225-1238`): `chunk->~Chunk();` then the matching `::operator delete(chunk, std::align_val_t{alignof(Chunk)})` instead of `delete chunk`; trailing `Column`s are trivially destructible (add a `static_assert`).
  - The move constructor (`:148-168`) has no caller (checked: `grep -rn "ArchetypeChunk(std::move\|ArchetypeChunk&&" include tests`). Delete it (`= delete`), since a moved chunk could not move its trailing storage.
  - Rewrite the comment at `:1130-1150`: the column table is sized to the archetype's column count and lives in the chunk object's own allocation.
- Modify: `include/Astra/Archetype/Archetype.hpp`:
  - Edges (`:1628-1662`, members `:2310-2313`): hot ids keep a dense `std::unique_ptr<Archetype*[]>` of `kHotComponentThreshold` entries per direction, allocated on the first hot edge. Cold ids use `std::vector<std::pair<ComponentID, Archetype*>>` per direction, kept sorted by id. `GetAddEdge(id)`: `id < 256 ? (m_addEdges ? m_addEdges[id] : nullptr) : ColdEdge(m_coldAddEdges, id)` with the cold side `ASTRA_NOINLINE`. Delete the `id < MAX_COMPONENTS` asserts (`:1630, 1635, 1640, 1646`). `ClearEdgesTo` scans the hot array if allocated, then the cold vectors, erasing matches. `ClearAllEdges` resets all four.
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
- `StampCoarse<true>` runs on parallel workers (`ComponentStorage.hpp:364-373`) and is `noexcept`. It must only call `Find`, never `GetOrCreate`. Every id it stamps must already have its `IdState` from the structural path (the sparse set's creation). If a coarse stamp can come before the store exists, create the `IdState` on that structural path; in the parallel path, a missing state is an `ASTRA_ASSERT` failure, not an allocation.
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
- Tests (re-grep `grep -rn "MAX_COMPONENTS" tests` — sites at `453fcdb`):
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
  - `ComponentRegistry.DescriptorPointerSurvivesColdRegistration` (Review Focus 1): on a fresh `ComponentRegistry`, install ids 10 and 300, keep both `GetComponentDescriptor` pointers, install ids 301..1300 (four more pages), and check both pointers still read the same `name` and `hash`.
  - `ComponentRegistry.ColdIdRegistersPastThreshold`: `InstallOwned` at 256 and at 65534 return `Installed`; at `INVALID_COMPONENT` returns `Refused`.
  - `Archetype.HotOnlyAllocatesNoColdStorage`: an archetype built from raw descriptors at hot ids 3, 7, 200, with hot add and remove edges set, has `!GetMask().HasCold()`, `firstColdColumn == columnCount`, and `EdgeBytes()` with no cold entries.
  - `NoCeilingGuard.NoCeilingNamesLeft`.
  The scheduler's conflict report for a cold id needs typed systems, so it is tested in AstraTestCold (Task 10, `ColdPath.ColdIdsInSchedulerMasks`). `SystemSchedulerOrdering.AmbiguityReportedForUnorderedResourceConflict` (`tests/System/SystemSchedulerTest.cpp:681`) covers the new `INVALID_COMPONENT` sentinel on the hot path.
- [ ] **Step 2: Run them.** Expected: FAIL (refusals still in place; guard finds names).
- [ ] **Step 3: Implement it.** Then `grep -rn "MAX_COMPONENTS" include tests premake5.lua scripts benchmark` must print only `MAX_SPARSE_COMPONENTS` and `ASTRA_MAX_SPARSE_COMPONENTS` lines.
- [ ] **Step 4: Regenerate and build.** The premake change needs a fresh project generation: `scripts/build.ps1 Debug` and `Release` do that. Run all three binaries, Debug and Release, each also with `--gtest_shuffle --gtest_repeat=3`. Expected: PASS.
- [ ] **Step 5: Commit.** `feat(component)!: no component-type ceiling -- MAX_COMPONENTS and ASTRA_MAX_COMPONENTS are deleted; registration refuses only INVALID_COMPONENT; ids >= kHotComponentThreshold take the cold path (lane step 3)`
  Commit body: "Breaking: consumers naming MAX_COMPONENTS, ASTRA_MAX_COMPONENTS, ComponentMask::WORD_COUNT/Data() or ArchetypeColumnMeta::idToColumn must move to kHotComponentThreshold, ComponentMask::ForEachSetBit and ColumnOf. Engine-core types must register first to stay hot."

**Traps:**
- AstraTest now registers more than 128 types with no raised ceiling; that is expected. Its count of minted ids at `453fcdb` is under 192, so all its typed components stay hot unless a test mints more than about 60 new types.
- `RegisterComponent<T>` still refuses over-aligned types (`ComponentRegistry.hpp:768-772`); `RegistrationGuardTest` keeps that.

### Task 10: AstraTestCold — a binary in which most types are cold

> Needs Task 9.

**Files:**
- Modify: `premake5.lua:517-518`: `astraTestVariant("AstraTestCold", 64, 32, "tests/Variant/Cold")` (default widths, no extra defines).
- Modify: `scripts/run-tests.ps1:37` and `scripts/run-tests.sh` (the `for NAME in ...` list): add `AstraTestCold`. Update their header comments.
- Modify: `scripts/build.sh:67`: add `AstraTestCold` to the `make` target list. (`scripts/build.ps1` builds the whole solution and needs no change; `.github/workflows/ci.yml` calls the scripts and needs no change.)
- Create: `tests/Variant/Cold/ColdEnvironment.cpp`: a `::testing::Environment` registered with a namespace-scope `const auto* kColdEnv = ::testing::AddGlobalTestEnvironment(new ColdEnvironment);`. Its `SetUp`:
  1. touches `TypeID<Position>::Value()` and `TypeID<Velocity>::Value()` first (the "engine roster": hot);
  2. mints filler ids with `template<std::size_t N> struct ColdFiller { int v; };` instantiated through an index sequence of 256, calling `TypeID<ColdFiller<I>>::Value()` only while the last minted id is below 255;
  3. asserts the next minted id is at least 256 (`ASSERT_GE(TypeID<Health>::Value(), kHotComponentThreshold)`).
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

> Needs Task 10. **Owner coordination:** the runs need a quiet machine (no games, no other builds). Schedule the window with the owner.

The gate (spec section 5.4): `BASE` (Task 1) versus the branch tip, median of three rounds, on this machine. A regression above 2% on any gate row fails the step. Gate rows (`benchmark/Benchmark.cpp` at `453fcdb`):
- `BM_CreateEntities`, `BM_CreateEntitiesBatch` (`:1317-1318`)
- `BM_IterateSingleComponent`, `BM_IterateTwoComponents`, `BM_IterateTwoComponentsHalf`, `BM_IterateTwoComponentsOne`, `BM_IterateThreeComponents`, `BM_IterateFiveComponents` (`:1327-1332`)
- `BM_RangeForSingleComponent`, `BM_RangeForTwoComponents`, `BM_RangeForTwoComponentsHalf`, `BM_RangeForThreeComponents`, `BM_RangeForFiveComponents` (`:1335-1339`)
- `BM_GetComponent`, `BM_GetMultipleComponents` (`:1350-1351`)

Gate filter: `^BM_(CreateEntities|CreateEntitiesBatch|Iterate(SingleComponent|TwoComponents|TwoComponentsHalf|TwoComponentsOne|ThreeComponents|FiveComponents)|RangeFor(SingleComponent|TwoComponents|TwoComponentsHalf|ThreeComponents|FiveComponents)|GetComponent|GetMultipleComponents)/` (the `BM_ParallelIterate*` rows at `:1342-1347` do not match). Recorded, not gated: `BM_AddComponents`, `BM_RemoveComponents`, the `*Batch` add/remove rows, `BM_AddRemoveByID`, `BM_CommandBufferAddRemove`, the relation walks (`:1354-1358`) and `BM_Storage_*`.

**Files:**
- Modify: `benchmark/width_compare.ps1`: add parameters `-BaseExe <path>`, `-BranchExe <path>`, `-GateThreshold <double>` (default 10) and `-BaseLabel <string>` (default `32x8`). When both exes are given, skip the build and the staleness warning and use them in place of `$exeBranch` / `$exeBase` (`:108-109`); the s4_gate call (`:187`) passes `-Threshold $GateThreshold -BaseLabel $BaseLabel`. The defaults keep step 1's behaviour. Update the header comment.
- Modify: `bench-compare/RESULTS.md`: a "Lane step 3 (component cap)" section.

- [ ] **Step 1: Build both benchmarks.** `git worktree add --detach D:\dev\starworks\Astra-cap-base <BASE>`. In each worktree run `scripts/build.ps1 Release` (it generates the projects with the pinned premake and builds the whole solution, AstraBenchmark included), inside the machine-mode budget or through `lease run -- ...`. Never build while a benchmark round is running.
- [ ] **Step 2: Gate run.** `powershell -NoProfile -File benchmark\width_compare.ps1 -BaseExe <base>\bin\Release-windows-x86_64\AstraBenchmark\AstraBenchmark.exe -BranchExe <branch exe> -Rounds 3 -Reps 5 -Filter '<gate filter>' -GateThreshold 2 -BaseLabel <BASE short hash> -Out test-results\step3-gate`. Expected: exit 0 and `S4 GATE: 45 compared, 45 PASS`. Exit 3 means the desk was loud: nothing was measured; retry later. Exit 4 means a leg stayed loud: the table is not to be trusted; retry.
- [ ] **Step 3: If a row is NOISY or LOUD,** re-run that row with `-Reps 9` in another quiet window. A row whose 9-rep delta is still above 2% with a stable sign is a FAIL.
- [ ] **Step 4: If a row FAILS,** fix the code, not the threshold. Look first at, in order: `ComponentMask::HasAll` / `Test` not inlining (check with `/FAs` or `-S`), `ColumnOf` cold branch inlined into View's per-chunk setup, `GetComponentPointer`'s extra load of `m_columns` (now a pointer), and `GetAddEdge`'s branch. The threshold 256 stays unless the runs show the gate failing for a reason a different power of two would fix; if so, write the change and the reason into this plan (Q6) before the code changes.
- [ ] **Step 5: Record-only run.** Same command with the recorded rows' filter and `-GateThreshold 1000` (the verdicts are information). Expected: completes; deltas recorded.
- [ ] **Step 6: Write `bench-compare/RESULTS.md`:** machine, date, `BASE` and branch hashes, the gate table (`-Markdown` output; s4_gate's median is taken over every repetition of the three rounds), the record-only table, and the AstraTest binary size before and after (information).
- [ ] **Step 7: Commit.** `bench: lane step 3 gate -- pure-table rows within 2% of <BASE> (median of 3); width_compare takes explicit base and branch executables`
- [ ] **Step 8: Remove the base worktree** (`git worktree remove D:\dev\starworks\Astra-cap-base`).

### Task 12: Docs, Arcane sync notes and branch close

**Files:**
- Modify: `README.md`: near the storage section (the sparse-slot line at `:145`), add: "There is no limit on component types. Ids below `kHotComponentThreshold` (256) take the fast path; register engine-core types first so they stay there. Registration refuses only `INVALID_COMPONENT`." Add a migration note for the removed names (the commit body of Task 9).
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
  - accept that binary archives written before the sync are format v5 at 32/8 and are already refused by step 1's width gate; v8 changes nothing for them.

---

## Compatibility impact

| Surface | Change | Who acts |
|---|---|---|
| On-disk format | `BINARY_FORMAT_VERSION` 7 → 8 (Q1 (a)). The archetype record holds a `u32` component count instead of mask words. v7 and older load with `ASTRA_LEGACY_ARCHIVE_MASK_WORDS` words (default 2 = the shipped 128-id build). A 64/32 build already refuses v6-and-older through step 1's width gate, so in the default build only v7 archives use the legacy path. v7 has not been vendored anywhere (Arcane vendors `fa5ff85`). | Nobody, unless a consumer built Astra with a non-default `ASTRA_MAX_COMPONENTS`: it must define `ASTRA_LEGACY_ARCHIVE_MASK_WORDS` to that build's word count to read its old archives. |
| Public headers | `MAX_COMPONENTS`, `ASTRA_MAX_COMPONENTS`, `ComponentMask::WORD_COUNT`, `ComponentMask::Data()`, `ArchetypeColumnMeta::idToColumn` and the fixed array members are removed. `ComponentMask` is a struct, 128 bytes, not trivially copyable. | Consumers naming those. Arcane names none in code. |
| Arcane plugin ABI | Layout of `ComponentMask`, `ArchetypeColumnMeta`, `ArchetypeChunk`, `ComponentRegistry`, `ComponentStorage`, `ResourceStorage` changes. Bump `kGamePluginABIVersion` at the sync. | Owner, at the Arcane sync. |
| Registration order | Types registered after 256 others are cold: correct, slower. | Hosts register engine-core types first (spec section 5). |
| Memory | Per chunk object: about 4 KB less (`Column[128]` → `Column[n]`). Per archetype: metadata shrinks from about 2.8 KB in the 128-id build (16-byte `ColumnDesc` and three 2-byte arrays, 128 entries each) to a 512-byte hot index, three vector headers, 16 bytes per column and 2 bytes per enableable or tracked column; hot edges unchanged, cold edges 16 bytes each. Per registry: `ComponentRegistry` hot page grows from 128 to 256 slots, plus 2 KB of page pointers in each `ComponentIdTable`. | Information. |

## Benchmark impact (expected, to be measured in Task 11)

- Iteration (`BM_Iterate*`, `BM_RangeFor*`): per-chunk setup gains a `columns.data()` load and a `ColumnOf` branch; per-entity loops are unchanged. Expected within noise.
- `BM_GetComponent`, `BM_GetMultipleComponents`: one predictable `id < 256` branch and the `m_columns` pointer load per access. This is the row most at risk of the 2% gate.
- `BM_CreateEntities*`: archetype creation walks `ForEachSetBit` instead of 128 ids, and the chunk object is smaller; expected neutral or faster.
- Add/remove (recorded only): one branch in `GetAddEdge` / `GetRemoveEdge`.

## Test strategy (summary)

- **Unit, raw ids (AstraTest):** `ComponentMask` (Task 3), `ComponentIdTable` (Task 4), column metadata and edges (Tasks 6-7), and registry, archetype and storage behaviour past the threshold (Task 9) use raw ids and `tests/Support/RawDescriptors.hpp`. They mint no `TypeID`, so AstraTest's own types keep their ids and the suite's results do not depend on test order.
- **Characterization (AstraTest):** Tasks 5 and 8 are refactors; their tests pin today's behaviour and run before and after the change.
- **Format (AstraTest and AstraTestLegacy):** v8 record layout, bounds and round trips in AstraTest; v7 and v6 golden blobs and synthesized v5/v3/v2 archives in AstraTestLegacy (Task 2).
- **End to end, typed (AstraTestCold):** every storage kind, enableable, change-tracked, commands, views, resources, scheduler, Inspector and save/load with cold types (Task 10). Its environment fixes which types are hot.
- **Shared types:** typed tests use `tests/TestComponents.hpp` (`Position`, `Velocity`, `Health`, `Transform`, `Name`, `Timer`, `Hierarchy`, `PosS`, `EnTag`, `TrackedPos`) and `ParityHierS` from `tests/Storage/StorageParity.hpp`. The only new types are the Cold binary's fillers.
- **Sanitizers:** Tasks 4 and 5 under TSan, Task 7 under ASan, everything in CI's ASan+UBSan and TSan legs through `scripts/run-tests.sh`.
- **Guard:** `NoCeilingGuard.NoCeilingNamesLeft` keeps the removed names out (Task 9).

## Decisions this plan made (and why)

- **D1. The sorted `columns` vector is the compact table.** It is already sorted by id for the merge-join (`Archetype.hpp:86-90`); a second sorted table would hold the same pairs.
- **D2. `ArchetypeColumnMeta::idToColumn` is deleted, not kept as an alias.** Deleting it makes the compiler list every site, including tests that index it with a raw id.
- **D3. The v8 record keeps a count rather than dropping the field.** It keeps the record's integrity check (`Archetype.hpp:1174-1183`) at 4 bytes.
- **D4. Legacy writers write real mask bits, not a synthetic code.** A synthesized v5 archive then matches what an old build wrote; an id that does not fit fails with `SizeMismatch`.
- **D5. Temporary `id >= MAX_COMPONENTS` refusals stay in place through Task 8.** Each task stays green; no id can reach a fixed array that has not been converted yet.
- **D6. AstraTest reaches cold ids only through raw ids.** A typed test that mints hundreds of types would push other suites' types cold in a shuffle-dependent way.
- **D7. `ResourceStorage` uses `ComponentIdTable` too** (spec says "dense array plus a spill map"): one structure, one set of tests, and a resource's index stays reachable lock-free.
- **D8. The chunk move constructor is deleted.** It has no caller and cannot move trailing storage.

## Open decisions for the owner

- **Q1. Archive format for the archetype record.**
  (a) Bump to v8; amend spec section 3.3's "v7 is the last bump" — **recommended**: a v7 archive and a new-layout archive can then never be confused, and the cost is one version number.
  (b) Change v7 in place; valid only while no v7 archive exists outside test data (true today: step 1 is not merged or vendored). One constant (`kArchetypeCountRecordVersion = 7`) switches the tasks to this.
  (c) No format change: keep writing 2 words and refuse to save an archetype holding an id at or above 128 — not recommended: it reintroduces a ceiling on save.
- **Q2. How v7-and-older archives are read.**
  (a) A fixed legacy word count, `ASTRA_LEGACY_ARCHIVE_MASK_WORDS`, default 2; AstraTestLegacy defines 3 for its blobs — **recommended**.
  (b) Regenerate the checked-in v6 blobs from a 128-id historical tree so every binary uses 2.
  (c) Stop loading pre-v8 archives at all.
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
- **Q6. The threshold value.** 256 — **recommended**, as the spec decides; revisit only if Task 11 fails for a reason another power of two fixes.
- **Q7. Arcane's hot-roster check at sync.**
  (a) Log a warning when a roster type is cold — **recommended**: wrong order is slower, not incorrect.
  (b) Fail host start-up.
  (c) No check.

## Biggest risks

1. **The 2% gate on a noisy machine.** E-core placement and background load have produced spreads above 2% before. Mitigation: alternating rounds in one quiet window, `width_compare.ps1`'s desk check and LOUD/NOISY verdicts, 9-rep reruns.
2. **`ComponentMask` no longer inlines as well as `Bitmap`.** The struct gains a vector and a branch; if `HasAll` or `Test` stops inlining into View's archetype matching, iteration rows move. Task 3 Step 5 catches it early.
3. **Lock-free reads racing cold registration** (Review Focus 1-2). Mitigated by `ComponentIdTable`'s release/acquire publishing and the TSan test.
4. **Legacy archive word count.** A consumer that built with a non-default `ASTRA_MAX_COMPONENTS` cannot read its old archives without defining the legacy macro. Only test builds did so in this repo.
5. **Test-order dependence of hot versus cold.** Mitigated by D6, the Cold binary's fixed split and its `ColdEnv.SplitIsFixed` check, and review (Review Focus 6).
6. **The format bump conflicts with the spec's "last bump" wording.** Needs the owner's Q1 answer before Task 2 lands.
7. **Arcane ABI bump timing.** If step 3 is vendored separately from step 1, Arcane bumps twice; if together, once. The owner chooses the sync order.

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
