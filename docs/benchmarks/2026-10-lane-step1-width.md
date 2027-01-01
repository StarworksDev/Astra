# Lane step 1: entity width A/B (32x8 vs 64x32)

Status: **NOT MEASURED: desk loud (2026-10-28 09:58, foreign CPU 13.1 % mean / 20.1 % max over 60 s, one `cl.exe` from another tree alive)**.
The measurement is owed before the Arcane sync. This is an information row (design R6, section 4 A1), not a gate.

## Method

- `premake5 --entity-width=TOTALxVERSION` adds `ASTRA_ENTITY_BITS` / `ASTRA_ENTITY_VERSION_BITS` to AstraBenchmark only; its output goes to `bin/Release-windows-x86_64/AstraBenchmark-w32x8/` (objects in `bin-int/...`), so the two builds never overwrite each other. The default build (64/32) stays in `.../AstraBenchmark/`.
- `benchmark/width_compare.ps1` checks the desk (60 s of total CPU; refuses above 10 % mean or with any cl/link/MSBuild alive, exit 3), builds both Release variants at BelowNormal priority with msbuild `/m:2 /nr:false`, then runs 3 alternating rounds of `--benchmark_repetitions=5 --benchmark_out_format=json` on the rows of interest (CreateEntities, CreateEntitiesBatch, AddRemoveByID, Iterate{Single,Two,Five}Components, GetComponent, Storage_RandomGet_*, AddComponents, RemoveComponents, CommandBufferAddRemove, ForEachChild, ForEachDescendant). Each leg samples foreign CPU (total minus the benchmark's own share) once a second; a leg above 10 % or that saw cl/link is logged LOUD and redone once. Results go to `base_<r>.json` (32x8) and `branch_<r>.json` (64x32), then `benchmark/s4_gate.ps1 -Dir <out> -Threshold 10 -BaseLabel 32x8 -Markdown` prints the table (PASS / LOUD / NOISY / FAIL on the median of rounds).
- Invocation: `powershell -NoProfile -File benchmark\width_compare.ps1` (use `-SkipBuild` when both exes exist, `-DeskCheckOnly` to only sample the desk).

## Desk load observed

| time | foreign CPU mean / max | build processes | verdict |
|---|---|---|---|
| 2026-10-28 09:58:31 (60 s) | 13.1 % / 20.1 % | `cl.exe` (Arcane tree, `/Zs` syntax check) | not measured |

Both Release variants were built (BelowNormal, `/m:2`) and the exes exist; only the timing run is owed.

## Table

Not measured. Rerun on a quiet desk, paste the `-Markdown` output here, and report any non-LOUD row above +10 % to the user before the Arcane sync.
