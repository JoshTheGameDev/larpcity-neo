# neo-t15 merge into the fork (branch `neo-t15-custom`)

Merged upstream tag **`neo-t15`** (`4124559f3e3c8cad1ad701b33bdd0740c3d31e95`, released 2026-12-17,
https://git.larpcity.xyz/larpcity/larpcity-neo/releases) into `neo-t14-custom` (13 fork commits + 1 WIP commit).
Merge commit: `cfd15ee` (`git describe` = `neo-t15-15-gcfd15ee`). 255 upstream commits taken, 316 files touched
upstream, 47 of them overlapping the fork; 8 files conflicted.

Pre-merge working tree is preserved: branch `neo-t14-custom` @ `1f84813`, tag `wip/pre-t15-neo-t14`.

## What t15 brings that we want

| Upstream change | Where | Why it matters here |
| --- | --- | --- |
| `LARP_PIPELINE_HOT=1` hot list: prepares pipelines that waited longest last run first | `src/gpu/pipeline_*` | Our t14 session warm-up was 98,707 pipelines / 42.5 s; hot list targets first-use stalls |
| Texture-heap allocation searches more places before "cannot fit" | `src/gpu/texheap*` | Fewer false "out of memory" on 16 GB of used / 31 GB card |
| RT: non-finite / absurd vertex positions marked inactive in BLAS build; instance table rebuilt in one ordered pass with no temp array | `src/gpu/rt_*`, `4124559` | Cheaper instance rebuild per frame, no NaN-geometry blow-ups |
| Descriptor cleanup: released null descriptors cleared after the heap lock is released | `src/gpu/descriptor_host*` | Removes a lock-hold on the descriptor path (our hot submit path) |
| Loader: rejects entry points / export addresses / relocation reads outside the image | `src/loader/image.cpp` | Hardening; new `crash_report.cpp` |
| Shader: median respects explicit IEEE mode, compute checks group-shared addresses against the guest allocation, translator follows one dependent value across retries | `src/shader/emit/*` | **Shader cache rebuild expected** on first t15 run |
| `LARP_COPY_SAME` / `LARP_COPY_SAME_EVERY` | `src/gpu/copy_same.cpp` | Diagnostics for the `larp_gpu::regions` aliasing ERRORs (see below) |
| Memory diagnostics: sustained Windows video-memory pressure + spare-heap sweep bytes | `src/gpu/*`, `src/hle/modules/xmem.cpp` | Explains budget pressure without `LARP_CARD_TIMES` |
| `LARP_OPT_DSP_FMA`, audio queue storage reuse, saved-data size check; `LARP_DSTORAGE_ARC_ZLIB_RETRY`, `LARP_DSTORAGE_ZERO_READ_REPORT` | `src/hle/**` | Audio/DStorage polish |
| Tracy profiling at build time (`-DLARP_TRACY=ON`, `LARP_ZONE` in submit/copy paths) | `include/larp/core/prof.h` | Directly targets our finding: CPU submit path is the wall |

## Conflicts and how they were resolved

| File | Resolution |
| --- | --- |
| `CMakeLists.txt` | Kept both: fork `LARP_AGILITY_INCLUDE_DIR` + upstream `LARP_TRACY` |
| `include/larp/gpu/perf_flags.h` | Union of test-forcing `Flag` enum: upstream `CopySame` + the fork's 7 Agility/diag flags |
| `src/gpu/perf_flags_win.cpp` | Took upstream (file is now the thin Win32 `host::environment()` shim); fork's flags + `copy_coalesce_gap()` (with its test forcing) re-implemented portably in `src/gpu/perf_flags.cpp` |
| `src/gpu/reflex_win.cpp` | Took upstream (now reflex's platform part: NVAPI load + env); the fork's marker-order delta (`claim_present_frame`, `mark_submit_end`, `mark_present_start`, stale-post pruning, reset) re-implemented in `src/gpu/reflex.cpp` |
| `src/gpu/host_sends.cpp` | Fork signature (extra `first_list` arg for the batched-copy fast path) + upstream's `LARP_ZONE("copy batch")` |
| `src/gpu/host_sends_win.cpp` | Kept both includes (`core/log.h`, upstream `core/prof.h`) |
| `src/gpu/pipeline_manifest_win.cpp` | Upstream's `std::to_array` list shape; runtime-only name list = fork entries + upstream `LARP_OPT_DSP_FMA`, `LARP_COPY_SAME`, `LARP_COPY_SAME_EVERY` (53 names, no duplicates) |
| `src/gpu/slfg.cpp` | Kept the fork's `finish_on` lambda (UI-recomposition fallback + step-down retry); upstream's hook-order comment and unlock shape folded in |

Adapted after the merge:

* `tests/unit/gpu/dlssfg_present_test.cpp` - upstream's new extents-mismatch test assumed a single
  `std::optional<Inputs>`; the fork uses a submitted-inputs ring, so it now mutates `submitted.back()`.
* `tests/unit/hle/settings_menu_test.cpp` - upstream's new mouse-sensitivity test pressed `NEXT_PAGE` once;
  the fork inserts a Ray Tracing page, so Controls is two pages on (fork convention already used elsewhere).

## Kept deliberately (fork-only, upstream has no equivalent in t15)

DLSS 4.5 Ray Reconstruction (Preset F) + RT Ultra, Streamline UI recomposition + hudless pool with the
multi-slot `InputCopies` ring, F10 RT/RR/DoF toggles and DoF draw skip, wave32 shadow tile rules +
`LARP_SHADER_REPLACE_EXCLUDE`, `LARP_RR_SHADOW_PATCH_EARLY`, Agility 1.722.1-preview opt-ins
(`LARP_ASYNC_COPY_BATCH`, `LARP_ASYNC_TEX_COPY_BATCH`, `LARP_NATIVE_DEPTH_UAV`, `LARP_GPU_COPY_DESCRIPTORS`,
`LARP_RT_TLAS_FAST_BUILD`, `LARP_FENCE_BARRIERS`, `LARP_UI_TEX_DIAG`), `LARP_OPT_COPY_COALESCE_GAP`, numpad/OEM
prompt labels.

## Test status on this merge

* Full MSVC Release build (1588 targets): clean.
* `larp_unit.exe`: 2207 tests, 1 failed before the menu-page fix above; rerun recorded in
  `W:\LLM Stuff\Recomps\larpcity-neo-build\msvc-release\build-t15-fix.log`.
* 12 `refdiff_*` ctest suites fail (DLSS-FG inputs/feature/streamline, Reflex, host device/submit/texsends/
  present2, slfg present, DLSS-NGX, `settings_file`, `game_dump`). **Measured against the pre-merge tree, this is
  pre-existing, not merge damage:** building `wip/pre-t15-neo-t14` on this machine and running
  `ctest -R refdiff` fails exactly the same 12 suites (`12 tests failed out of 187`, log
  `W:\LLM Stuff\Recomps\larpcity-neo-build\baseline-t14-refdiff.log`). They compare the fork's behaviour with the
  stock Rust reference goldens, which the fork's FG/Reflex/submit/menu work diverges from on purpose.
  Note: `build.ps1` presets pin `binaryDir` to `../larpcity-neo-build/<preset>`, so building a second tree in a
  worktree shares and overwrites that build folder - rebuild the tree you want last (done: the merged tree is
  rebuilt into `msvc-release` after the baseline run).

## Follow-ups

1. Done: the 12 `refdiff_*` failures are identical on `wip/pre-t15-neo-t14`, so nothing in this merge regressed
2. Ship the t15 binaries (the live `G:\Recomps\LarpNeo` install is still t14 = `38a7071`), then run the region
   aliasing bisect laid out in `G:\Recomps\LarpNeo\bin\neo-switches.txt` (`LARP_COPY_SAME=1` for one run, then
   `LARP_NEO_GEOMETRY_WHOLE` / `LARP_COPY_MEMO` / `LARP_HEAP_SCATTER` one at a time). The t15 shader changes mean
   one long pipeline-preparation run is expected. The `shadow_lookup.cpp:779` / `host_memory.cpp:223` aliasing is
   **not** addressed by t15 (`t14..t15` diff in those two files is Tracy zones + `LARP_COPY_SAME` watching only),
   so it still needs an upstream issue with the log lines.
3. A/B the new `LARP_PIPELINE_HOT=1` against the t14 warm-up (42.5 s for 98,707 pipelines) and the present-rate
   wall (~20 fps presented / ~10 fps simulated, GPU ~83% idle, 17.5 ms residual per frame).
