# LarpCity Neo (Custom Fork)

This repository is an official fork of [`larpcity/larpcity-neo`](https://git.larpcity.xyz/larpcity/larpcity-neo), branched from upstream tag `neo-t14` (`38a7071`) and carried onto `neo-t15` (`4124559`) on branch `neo-t15-custom`.

- [Upstream Repository](https://git.larpcity.xyz/larpcity/larpcity-neo)
- [Test 15 merge record (what was taken, conflicts, adaptations, follow-ups)](T15-MERGE.md)
- [Controls](CONTROLS.md)
- [Features & Settings](FEATURES.md)
- [Proposed Upstream Pull Request Roadmap](#proposed-upstream-pull-request-roadmap)

## Overview of Differences vs. Upstream (`neo-t14`, t15 merge in [T15-MERGE.md](T15-MERGE.md))

Compared to `neo-t14` (`38a7071`), this fork spans **153 changed files (+13,751 / -1,084 lines)** across the C++ D3D12 renderer, GFX10-to-DXIL shader translator, resource upload pipeline, DLSS Ray Reconstruction / Frame Generation, F10 settings menu, and unit/refdiff test suites (verified at **2070/2070** passing `larp_unit.exe` unit tests).

| Area | What Changed | Key Files |
| --- | --- | --- |
| Performance & Agility 1.722.1-Preview | Submission prelude batching, scratch pooling, fed-heap gap coalescing, lower heap-scatter threshold, RT UAV scratch pool, atomic mip-trim state, `LARP_CARD_TIMES` breakdown, and opt-in Agility 1.722.1-preview D3D12 paths | `include/larp/gpu/perf_flags.h`, `src/gpu/host_submit.cpp`, `src/gpu/host_texsends.cpp`, `src/gpu/descriptor_host_win.cpp`, `src/gpu/host_device_win.cpp`, `src/gpu/rt_record.cpp` |
| DLSS 4.5 Ray Reconstruction | Preset F integration, built-in G-buffer capture, compute guide conversion with bilinear hit-distance upsampling, camera/pre-transparency snapshots, reactive & specular MVs, denoiser/hole-fill bypasses, early shadow-stage patch, and `LARP_SKIP_COMPUTE` | `include/larp/gpu/rr.h`, `src/gpu/rr.cpp`, `src/gpu/rr_convert_win.cpp`, `src/gpu/dlss_ngx.cpp`, `src/gpu/draw_dispatch.cpp`, `apps/larp/imports.cpp` |
| RT Ultra & Live RT Gates | Quality-3 NaN roughness guard, Crisp/RawBypass modes, probe spacing (`32px`/`16px`/`8px`), RTGI update batch budget, half/full SR sync, distance scaling, and per-area live RT gates (`RTGI`, `Reflections`, `Shadows`) | `apps/larp/rt_ultra.cpp`, `apps/larp/imports.cpp`, `src/gpu/draw_indirect.cpp`, `src/gpu/rr.cpp` |
| Wave32 Shadow Lowering & Shader Bisection | `WaveWide` / `LanePairs`, `idle_lds_reads`, `stripped_gone`, and `uint_buffer_480` `(4, 480)` rules for shadow classifier & RT shadow compute shaders, `LARP_SHADER_REPLACE_EXCLUDE`, and `LARP_EMIT_FORM_LOG` / `LARP_EMIT_RULES_LOG` diagnostics | `include/larp/shader/emit/by_hash.h`, `src/shader/emit/by_hash.cpp`, `src/shader/emit/translate.cpp`, `src/shader/emit/emit.cpp`, `src/gpu/shader_replace_apply.cpp`, `src/gpu/pipeline_manifest_win.cpp` |
| DLSS Frame Generation & Reflex | 12-slot `InputCopies` ring, bounded submitted FIFO, cross-queue fence sync, held-list input commit, Streamline UI color+alpha recomposition, 8-slot refcount-guarded hudless pool, and split Reflex markers | `src/gpu/slfg.cpp`, `src/gpu/dlssfg_inputs.cpp`, `src/gpu/host_show.cpp`, `src/gpu/hudless_win.cpp`, `src/gpu/queue_win.cpp`, `src/gpu/reflex_win.cpp` |
| Dynamic Texture Uploads & Barriers | Immediate flush for 1-mip 2D dynamic atlases & write locks, `UNDEFINED -> COMMON` copy barriers, tight sub-rect footprints, 256-byte row-pitch repitch, and async texture copy safety guards | `src/gpu/texevents_objects_win.cpp`, `src/gpu/barriers_win.cpp`, `src/gpu/list_win.cpp`, `src/gpu/host_texsends.cpp`, `src/gpu/host_texsends_win.cpp` |
| F10 Menu, DoF Skip & Prompts | Dedicated **Ray Tracing** tab in F10, live Depth of Field draw skip (`LARP_DOF`), RT Shadows-only preset, and numpad / OEM keyboard prompt labels | `src/hle/settings_menu.inc`, `src/game/settings.cpp`, `src/gpu/dof.cpp`, `src/gpu/draw_draw.cpp`, `src/game/prompts.cpp` |

---

## Performance Improvements

### CPU Submission, Upload & Memory Hot-Path Optimizations

- **Submission Prelude Batching (`PendingPreludeLists` / `ScopedPreludeLists`):** On late graphics submissions, `object_send` and `descriptor_prelude` command lists are collected into `PendingPreludeLists` and folded into the same `ExecuteCommandLists` call ahead of title command lists instead of submitting separately (`include/larp/gpu/host_texsends.h`, `src/gpu/host_submit.cpp`, `src/gpu/host_texsends.cpp`).
- **Thread-Local Scratch Reuse:** Added bounded (`<= 65536` capacity) thread-local scratch pools (`copy_at_scratch()`, `emit_key_scratch()`) in `src/gpu/host_copies.cpp` and `batch_pool` / `ends_pool` in `src/gpu/host_submit.cpp` to eliminate repeated heap allocations during copy sorting and submission recording.
- **Fed-Heap Copy Gap Coalescing (`LARP_OPT_COPY_COALESCE_GAP`):** `heapfeed_win.cpp` supports bridging small gaps (`0..4096` bytes, default `0`) between adjacent fed-heap copies during full drains when `can_bridge_gap()` verifies the gap is outside `cards_own`, owned regions, and active transient ranges without overlapping splits. The copy feeder drains in bounded batches, which turn the gap off; `LARP_OPT_COALESCE_GAP_ON_FEED=1` lets the gap apply there too, with the same whole-range checks.
- **Lower GPU Heap-Scatter Threshold (`LARP_HEAP_SCATTER_MIN`):** Lowered the default scatter activation threshold in `include/larp/gpu/scatter.h` from `64` copies to `16` (configurable `8..256` via `LARP_HEAP_SCATTER_MIN`), allowing smaller copy batches to use GPU scatter uploads. Added source/destination aliasing guards (`x.from == heap_dst`, `len == 0`) in `src/gpu/host_sends.cpp`.
- **Ray-Tracing UAV Scratch Pool (`ScratchPool`):** `src/gpu/rt_record.cpp` recycles up to 12 power-of-2 `COMMON`-state scratch buffers via `acquire_uav_buffer()` and `hold_scratch` so RT builds promote implicitly to `UNORDERED_ACCESS` and decay back to `COMMON` across lists without re-allocating.
- **Atomic Mip-Trim State & Single-Probe Capability Caching:** `src/gpu/mips_win.cpp` tracks `g_kept_count`, `g_over_budget`, and `g_trim_frame` via lock-free atomics to avoid unnecessary trim checks; `src/gpu/host_device_win.cpp` probes Agility SDK capabilities once into `cached_agility_caps()` and removes repeated per-list `CheckFeatureSupport` / mutex overhead in `src/gpu/host_sends_win.cpp` and `src/gpu/host_texsends_win.cpp`.
- **Per-Phase Submission Timing Breakdown (`LARP_CARD_TIMES=1`):** `src/gpu/host_submit.cpp` and `src/gpu/host_meter.cpp` record and report per-frame milliseconds across `ask_once`, `steps`, `preludes`, `flush`, `snapshots`, `tex_send`, `small_heap_send`, and `card_before`.

### Direct3D 12 Agility SDK 1.722.1-Preview Opt-Ins

All Agility SDK optimizations are gated behind opt-in switches (off by default) and runtime capability checks in `cached_agility_caps()`:

- **Batched Async Buffer Copies (`LARP_ASYNC_COPY_BATCH=1`):** Uses `ID3D12GraphicsCommandList12::CopyBufferRegions` when `D3D12_FEATURE_ASYNC_COMMANDS` reports native support (`impl == 2`) in `src/gpu/host_sends_win.cpp`.
- **Batched Async Texture Uploads (`LARP_ASYNC_TEX_COPY_BATCH=1`):** Uses `ID3D12GraphicsCommandList12::CopyTextureRegions` for disjoint Enhanced-Barrier texture uploads in `src/gpu/host_texsends.cpp` and `src/gpu/host_texsends_win.cpp`, protected by `detail::async_texture_copy_reject_reason()` (rejecting `poolheap_alias_active`, `null_resource`, `zero_extent`, `a8_unorm_format`, `shared_dst_texture`, and `shared_src_buffer`), explicit `D3D12_BOX` regions, inter-batch `record_copy_barrier()` synchronization, and `object_send` subresource coalescing.
- **GPU-Timeline Descriptor Copies (`LARP_GPU_COPY_DESCRIPTORS=1`):** On `ResourceBindingTier >= 4` adapters supporting `ID3D12CommandListGpuCopyDescriptors`, populates descriptor tables on the GPU timeline inside submission preludes (`src/gpu/descriptor_host_win.cpp`, `src/gpu/descriptor_stage_win.cpp`).
- **Native Depth/Stencil UAVs (`LARP_NATIVE_DEPTH_UAV=1`):** Uses Agility 1.621+ native UAV support for single-plane depth formats (`R32_TYPELESS` / `R16_TYPELESS`) to avoid allocating and copying depth color-twin textures (`src/gpu/resource_win.cpp`, `src/gpu/descriptor_host_win.cpp`).
- **Command-List Fence Barriers (`LARP_FENCE_BARRIERS=1`):** Enables `ID3D12GraphicsCommandList11` `SignalBarrier` / `WaitBarrier` on copy-queue lists (`src/gpu/host_sends_win.cpp`, `include/larp/gpu/perf_flags.h`).
- **Fast-Build RT TLAS (`LARP_RT_TLAS_FAST_BUILD=1`):** Prefers `PREFER_FAST_BUILD` over `PREFER_FAST_TRACE` for ray-tracing top-level acceleration structures (`src/gpu/rt_record.cpp`).
- **Experimental Agility Build & Probe Hooks:** `CMakeLists.txt` adds `LARP_AGILITY_INCLUDE_DIR`, and `src/gpu/host_device_win.cpp` adds `LARP_AGILITY_EXPERIMENTAL=1` (`D3D12EnableExperimentalFeatures` for SM 6.10, Shader Execution Reordering, byte-offset views, and DXR CLAS/PTLAS indirect RTAS capability detection).

### Live GPU Workload Controls

- **Depth of Field Draw Skip (`LARP_DOF` / F10 Picture Tab):** `src/gpu/dof.cpp` and `src/gpu/draw_draw.cpp` allow skipping the title's Depth of Field downsample, classify, prefilter, blur, and composite (`456f02b52910aabc`) passes live to reclaim GPU frame time.
- **Per-Area Live RT Trace Gates & Preset:** `LARP_RT_GI_TRACE`, `LARP_RT_REFLECTIONS_TRACE`, and `LARP_RT_SHADOWS_TRACE` gate individual ray-tracing dispatches live (`src/gpu/rr.cpp`, `src/gpu/draw_dispatch.cpp`, `src/gpu/draw_indirect.cpp`), paired with a one-click **"Preset: RT Shadows only (RTGI/Refl off)"** action in the F10 Ray Tracing tab.

---

## Visual Quality & Feature Improvements

- **DLSS 4.5 Ray Reconstruction (Preset F):**
  - Integrated into `src/gpu/dlss_ngx.cpp`, `src/gpu/rr.cpp`, and `src/gpu/rr_convert_win.cpp` with automatic capture of the title's 6-target G-buffer (`albedo`, `oct24` normals, `gloss` roughness, `F0^2` specular reflectance), camera view matrix reconstruction (`View::of_constants`), and pre-transparency snapshots.
  - Added compute-shader guide conversion (`rr_convert_win.cpp`) including **bilinear upsampling** for sub-resolution hit-distance buffers, plus reactive and specular motion-vector guide generation.
  - Added denoiser and hole-fill bypass controls (`LARP_RR_SHADOW_BYPASS`, defaulting off, and `LARP_RR_SKIP_HOLEFILL`), automatically suppressing the hole-fill bypass whenever half-resolution SR is active to prevent artifacts, plus opt-in early load-time title shadow-stage patching (`LARP_RR_SHADOW_PATCH_EARLY=1`) and per-hash compute dispatch skipping (`LARP_SKIP_COMPUTE`).
- **Wave32 Shadow Tile & RT Shadow Shader Lowering (`src/shader/emit/by_hash*.{cpp,inc}`, `src/shader/emit/translate.cpp`, `src/shader/emit/emit.cpp`, `src/gpu/shader_replace_apply.cpp`):**
  - Added `WaveWide` / `LanePairs`, `idle_lds_reads`, `stripped_gone`, and `uint_buffer_480` `(slot=4, dword=480)` lowering rules for the shadow tile classifier and RT shadow compute families (including `CS_ShadowRenderTiledCascades` `191ecaed66eea3b1`), checked against duplicate hashes in `larp_unit`.
  - Added `LARP_SHADER_REPLACE_EXCLUDE` across `apply()`, `replace_present()`, `without_translation()`, and `untranslated()` to bisect prebuilt DXIL replacements against native GFX10-to-DXIL translations.
  - Added `LARP_EMIT_FORM_LOG=1` and `LARP_EMIT_RULES_LOG=1` diagnostics, with `differs_by_diagnostics_for()` re-translating only affected rule/uint480 shaders on a warm shader cache and `kNeoRuntimeNames` preserving the warm PSO manifest across diagnostic and runtime-only switch toggles.
- **RT Ultra Tuning (`apps/larp/rt_ultra.cpp`, `apps/larp/imports.cpp`):**
  - Patches Quality-3 NaN roughness tables, supports `Off` / `Crisp` / `RawBypass` denoiser modes, configurable RTGI probe spacing (`32px`, `16px`, `8px`), RTGI update batch budget (`2`–`16`), SR resolution (`Auto`, `Half`, `Full`), and ray trace distance scaling (`0.5`–`2.0`).
  - Coordinates active half-res SR state directly with Ray Reconstruction and automatically resets the sticky RTGI probe clamp back to stock `32` if GI quality drops below Ultra.
- **F10 Menu Expansion (`src/hle/settings_menu.inc`, `src/game/settings.cpp`, `src/hle/settings.cpp`):**
  - Added a dedicated **Ray Tracing** tab exposing GI/reflection/mirror/RT shadow quality, live RT area trace toggles, RT Ultra mode/probe/batch/distance/SR resolution settings, Ray Reconstruction preset/guide toggles, and the RT Shadows-only preset.
  - Added the live **Depth of field** toggle to the **Picture** tab.
- **Keyboard Prompt Labels (`src/game/prompts.cpp`):**
  - Added virtual-key label mappings for numpad keys (`N0`–`N9`, `*`, `+`, `,`, `-`, `.`, `/`) and OEM punctuation keys (`;`, `=`, `,`, `-`, `.`, `/`, `` ` ``, `[`, `\`, `]`, `'`, `OEM8`).

---

## Frame Generation, Reflex & Correctness Fixes

- **Streamline DLSS-FG Ring & Cross-Queue Synchronization (`src/gpu/slfg.cpp`, `src/gpu/dlssfg_inputs.cpp`, `src/gpu/queue_win.cpp`):**
  - Expanded `InputCopies` to a lazily allocated 12-slot ring (`kInputRingSize = 12`) and replaced single-entry submitted tracking with a bounded FIFO (`kSubmittedCap = 4`, propagating `reset` flags across evictions).
  - Detached and committed upscaler inputs across held command-list cuts (`hold_submitted()` / `commit_held()`) so `List::Reset` cannot discard inputs before deferred queue execution.
  - Added automatic `before_copy` / `after_copy` texture layout transitions around depth and motion-vector copies and cross-queue completion fence tracking.
- **Streamline UI Color+Alpha Recomposition & Menu Detection (`src/gpu/slfg.cpp`, `src/gpu/host_show.cpp`, `src/gpu/planes_source.inc`):**
  - Added UI recomposition (`LARP_SLFG_UI_RECOMP`, default on) with `ui_ring` slot management and automatic fallback to HUD-less only if `slDLSSGSetOptions` rejects UI recomposition.
  - Added opt-in fullscreen menu detection (`LARP_SLFG_MENU_DETECT=1`).
- **Hudless Pool Refcount & Discard Safety (`src/gpu/hudless_win.cpp`, `src/gpu/host_submit.cpp`):**
  - Upgraded the hudless texture pool to an 8-slot lazy pool (`kHudlessPoolSize = 8`) checking `externally_held()` COM refcounts so in-flight GPU consumer textures are never overwritten.
  - Routed skipped untouched command lists through `hudless_discarded()` rather than marking them submitted.
- **NVIDIA Reflex Marker Ordering (`src/gpu/reflex_win.cpp`, `src/gpu/host_show.cpp`, `src/gpu/queue_win.cpp`):**
  - Split `present_begin()` into `claim_present_frame()`, `mark_submit_end()`, and `mark_present_start()` so Reflex `SubmitEnd`, `PresentStart`, and `PresentEnd` markers bracket actual frame submission and presentation across both Streamline and native DLSS-FG paths.
- **Dynamic Texture / Font Atlas Uploads & Enhanced Barriers (`src/gpu/texevents_objects_win.cpp`, `src/gpu/barriers_win.cpp`, `src/gpu/list_win.cpp`):**
  - Flushes explicit write locks and 1-mip 2D dynamic atlases immediately (even under nested/persistent maps) and drains pending object writes via `flush_pending_objects()`.
  - Updated `around_copy_dest()` / `bracket_copy_dest()` so `UNDEFINED` textures transition to `COMMON` (and update tracked `HostTexture` layout) rather than reverting to `UNDEFINED` and discarding uploaded texels.
  - Added `tight_footprint_bytes()` for sub-rect uploads near buffer ends and `plan_repitch()` to automatically repitch unaligned title footprints to 256-byte D3D12 row alignment.
  - Centralized `LARP_UI_TEX_DIAG=1` (`perf_flags::ui_tex_diag()`) for bounded upload/async-copy diagnostic logging.

---

## Environment Switches Reference

<details>
<summary>Fork performance, D3D12 Agility, Ray Reconstruction, RT Ultra, and Frame Generation switches</summary>

| Variable | Default | Purpose |
| --- | --- | --- |
| `LARP_OPT_COPY_COALESCE_GAP` | `0` | Max gap in bytes (`0`–`4096`) to bridge between adjacent fed-heap copies during drain. |
| `LARP_OPT_COALESCE_GAP_ON_FEED` | `0` | `1` / `on` applies that gap to the copy feeder's bounded drain as well, where the fed heap's copies actually go. |
| `LARP_HEAP_SCATTER_MIN` | `16` | Minimum copy count (`8`–`256`) before heap scatter activates (upstream default: `64`). |
| `LARP_ASYNC_COPY_BATCH` | `0` | `1` / `on` batches disjoint copy-queue buffer copies via `ID3D12GraphicsCommandList12::CopyBufferRegions`. |
| `LARP_ASYNC_TEX_COPY_BATCH` | `0` | `1` / `on` batches disjoint Enhanced-Barrier texture uploads via `ID3D12GraphicsCommandList12::CopyTextureRegions`. |
| `LARP_GPU_COPY_DESCRIPTORS` | `0` | `1` / `on` enables GPU-timeline `CopyDescriptors` on `ResourceBindingTier >= 4` adapters. |
| `LARP_NATIVE_DEPTH_UAV` | `0` | `1` / `on` enables Agility 1.621+ native depth/stencil UAVs to skip depth color twins. |
| `LARP_FENCE_BARRIERS` | `0` | `1` / `on` enables `ID3D12GraphicsCommandList11` `SignalBarrier` / `WaitBarrier` on copy-queue lists. |
| `LARP_RT_TLAS_FAST_BUILD` | `0` | `1` / `on` prefers `FAST_BUILD` over `FAST_TRACE` for RT top-level acceleration structures. |
| `LARP_AGILITY_EXPERIMENTAL` | `0` | `1` / `on` calls `D3D12EnableExperimentalFeatures` for preview shader models / DXR preview. |
| `LARP_UI_TEX_DIAG` | `0` | `1` / `on` logs dynamic/UI texture upload and async texture copy batch diagnostics. |
| `LARP_CARD_TIMES` | `0` | `1` / `on` adds per-phase `submit preparing breakdown` timing to periodic meter logs. |
| `LARP_DOF` | `on` | `0` / `off` skips Depth of Field blur and composite draws live. |
| `LARP_DLSS_RR` / `LARP_RR` | `off` | Enables DLSS 4.5 Ray Reconstruction (`LARP_RR_PRESET`, `LARP_RR_GBUFFER`, `LARP_RR_CAMERA`, `LARP_RR_HIT`, `LARP_RR_REACTIVE`, `LARP_RR_SPEC_MV`, `LARP_RR_TRANSPARENCY`, `LARP_RR_SHADOW_BYPASS`, `LARP_RR_SKIP_HOLEFILL`, `LARP_RR_DIAG`). |
| `LARP_RR_SHADOW_PATCH_EARLY` | `0` | `1` patches the title's CPU shadow denoise stage at load time even when `rt_ultra` runtime hooks are active. |
| `LARP_SKIP_COMPUTE` | unset | Comma-separated 16-hex compute shader hashes whose direct and indirect dispatches are dropped (warm manifest preserved). |
| `LARP_SHADER_REPLACE_EXCLUDE` | unset | Comma/space-separated 16-hex shader hashes excluded from prebuilt DXIL replacement so native translations run instead. |
| `LARP_EMIT_FORM_LOG` / `LARP_EMIT_RULES_LOG` | `0` | `1` logs active `by_hash` rules and lowering form choices (re-translating only affected shaders on a warm cache). |
| `LARP_RT_ULTRA` | `off` | Enables RT Ultra tuning (`LARP_RT_ULTRA_PROBES`, `LARP_RT_ULTRA_RTGI_BATCH`, `LARP_RT_ULTRA_DIST_SCALE`, `LARP_RT_SR_RES`). |
| `LARP_RT_GI_TRACE` / `LARP_RT_REFLECTIONS_TRACE` / `LARP_RT_SHADOWS_TRACE` | `1` | `0` / `off` disables ray-trace dispatches for that RT area live. |
| `LARP_SLFG_UI_RECOMP` | `on` | `0` / `off` disables Streamline UI color+alpha recomposition (falls back automatically if rejected). |
| `LARP_SLFG_MENU_DETECT` | `0` | `1` enables Streamline fullscreen menu detection. |

</details>

<details>
<summary>Upstream development settings for comparisons</summary>

These settings apply to the current development source. Change one setting at a time and record the GPU, driver and cache state. Leave the variable unset to restore its default.

| Environment setting | What to compare |
| --- | --- |
| `LARP_NEO_GEOMETRY_WHOLE=1` | Try whole streamed geometry buffers on cards with at least 14 GiB of dedicated memory. Neo checks the current budget and can fall back to tiled allocation. This can increase memory use. |
| `LARP_SHADER_OPT=grouped` | Group translation retries for complex shaders. Compare preparation time with equivalent caches. |
| `LARP_HEAP_SCATTER=1` | Use a compute queue for uploads and batch eligible graphics heap writes. Compare CPU submission time, GPU gaps, frame times and matching images. Compute uploads can compete with rendering. Leave unset for the standard copy queue. |
| `LARP_COMPACT_HALF=1` | Use a shorter integer sequence to round 32-bit values to 16-bit floats. Arithmetic precision stays the same. Allow shaders to recompile, then compare GPU frame times and matching images with warm caches. |
| `LARP_FAST_LEGACY_MUL=1` | Diagnostic for NVIDIA only: translate console legacy multiplies (`0 × anything = 0`) as plain multiplies. This is not exact: `0 × inf` and `0 × NaN` give NaN, which can show as black or flickering pixels. Allow shaders to recompile, then compare GPU frame times and check images closely. |
| `LARP_BUFFER_HEAP_MB=128` | NVIDIA adapters with up to 8 GiB use 32 MiB blocks by default. Select `32`, `64` or `128` to compare. Other adapters still default to 128 MiB. |
| `LARP_COMPACT_TEXHEAPS=0` | NVIDIA adapters with up to 8 GiB and Tier 2 support now share compact texture heaps automatically. Use `0` for separate 64 MiB pools, `1` for compact separate pools or `shared` to request sharing on Tier 2. |
| `LARP_HEAP_FIRST_LANE=0` | On AMD, Neo reads uniform pixel shader descriptor indices from the first active lane by default. Set this to `0` in `bin/neo-switches.txt` to compare with the earlier behavior. |
| `LARP_D3D12_DRED=1` | Request Direct3D breadcrumbs and page fault information before device creation. Use this for a device loss report. Recording can affect performance. |
| `LARP_HEAP_NONUNIFORM=0` | Disable the RX 6000 compute workaround for comparison. It preserves per-lane descriptor selection in one compute shader on identified RDNA 2 cards. |
| `LARP_DXIL_LAYOUT=original` | Compare the earlier shader metadata on AMD, Intel or an NVIDIA device reporting a maximum wave size of 32 or 64. |
| `LARP_NO_LIVE_QUADS=all` | Discard pixels early. This is the default on native Windows with Intel graphics. Use `0` to disable it or a comma-separated list of 16-digit hexadecimal program hashes to target specific programs. Compare foliage and cutout edges. |
| `LARP_COMMITTED_GUARD=1` | Read committed triangle data only for a triangle hit. Native Windows on Intel enables this by default. Use `0` to compare. |
| `LARP_EXPOSURE_WAIT=1` | Order the histogram and metering passes. Intel defaults to both waits on native Windows and the histogram wait under Wine. Use `0` to disable both. |
| `LARP_D3D12_DRED_NUMERIC=1` | With `LARP_D3D12_DRED=1`, omit object names from the device removal diagnostic block. Other parts of the log can still contain personal information. |
| `LARP_FRAME_INTERVALS=1` | Log title frame intervals, intervals between successful swap chain present returns and time spent creating NGX features. CPU timestamps do not measure display scanout. |
| `LARP_NEO_EPOCH_WATCH=1` | Try the two-level map for tracking writes to memory pages. It can speed up dense synthetic workloads and use more memory for sparse writes. Check both time and memory use. |
| `LARP_OPT_RECORD_PRIORITY=ab` | Compare command recording with and without a priority change in alternating windows. Neo restores the saved priorities of eligible workers between windows. Use [the performance report](tools/neo_perf_report.py) to compare complete pairs. |

</details>

---

## Building & Verification

Configure and build the MSVC release preset from the repository root:

```powershell
.\build.ps1 -Preset msvc-release
```

Run the C++ unit test suite (verified **2070/2070 passing**, 0 failed):

```powershell
..\larpcity-neo-build\msvc-release\larp_unit.exe
```

Optional reference-comparison and switch suites (`refdiff.exe`, `larp_switch_test.exe`) are also built under `..\larpcity-neo-build\msvc-release\`.

---

## Proposed Upstream Pull Request Roadmap

To simplify review and upstream integration into [`larpcity/larpcity-neo`](https://git.larpcity.xyz/larpcity/larpcity-neo), the changes on `neo-t14-custom` are structured to split cleanly onto `upstream/main` in nine independent PRs:

| # | Proposed PR Scope | Primary Modules |
| --- | --- | --- |
| 1 | **Numpad & OEM keyboard prompt labels** | `src/game/prompts.cpp`, `tests/unit/game/prompts_test.cpp` |
| 2 | **Dynamic texture atlas uploads, tight sub-rect footprints, unaligned pitch repitch & `UNDEFINED -> COMMON` barriers** | `src/gpu/texevents_objects_win.cpp`, `src/gpu/barriers_win.cpp`, `src/gpu/list_win.cpp`, unit tests |
| 3 | **CPU upload/submit hot-path optimizations** (prelude batching, scratch pools, RT UAV scratch pool, atomic mip-trim, `LARP_HEAP_SCATTER_MIN`, `LARP_OPT_COPY_COALESCE_GAP`, `LARP_CARD_TIMES`) | `src/gpu/host_submit.cpp`, `src/gpu/host_copies.cpp`, `src/gpu/heapfeed_win.cpp`, `src/gpu/rt_record.cpp`, `src/gpu/mips_win.cpp`, `include/larp/gpu/scatter.h` |
| 4 | **D3D12 Agility 1.722.1-preview opt-ins** (`CopyBufferRegions`, guarded `CopyTextureRegions`, GPU `CopyDescriptors`, native depth UAV, fence barriers, fast-build TLAS, cap probe) | `CMakeLists.txt`, `src/gpu/host_device_win.cpp`, `src/gpu/host_sends_win.cpp`, `src/gpu/host_texsends*.cpp`, `src/gpu/descriptor_host_win.cpp`, `src/gpu/resource_win.cpp` |
| 5 | **DLSS-FG / Streamline ring hardening, UI recomposition, held-list sync, hudless pool & Reflex marker ordering** | `src/gpu/slfg.cpp`, `src/gpu/dlssfg_inputs.cpp`, `src/gpu/host_show.cpp`, `src/gpu/hudless_win.cpp`, `src/gpu/queue_win.cpp`, `src/gpu/reflex_win.cpp` |
| 6 | **Depth of Field live draw skip (`LARP_DOF`) & F10 toggle** | `src/gpu/dof.cpp`, `src/gpu/draw_draw.cpp`, `src/game/settings.cpp` |
| 7 | **DLSS 4.5 Ray Reconstruction (Preset F), guide conversion, `LARP_SKIP_COMPUTE` & per-area live RT trace gates** | `src/gpu/rr.cpp`, `src/gpu/rr_convert_win.cpp`, `src/gpu/dlss_ngx.cpp`, `src/gpu/draw_dispatch.cpp`, `src/gpu/draw_indirect.cpp` |
| 8 | **RT Ultra tuning, `LARP_RR_SHADOW_PATCH_EARLY` & dedicated F10 Ray Tracing tab** | `apps/larp/rt_ultra.cpp`, `apps/larp/imports.cpp`, `src/hle/settings_menu.inc`, `src/hle/settings.cpp`, `src/game/settings.cpp` |
| 9 | **Wave32 shadow tile & RT shadow lowering rules, `uint480` views, `LARP_SHADER_REPLACE_EXCLUDE` & emit form/rule diagnostics** | `src/shader/emit/by_hash*.{cpp,inc}`, `src/shader/emit/translate.cpp`, `src/shader/emit/emit.cpp`, `src/gpu/shader_replace_apply.cpp`, `src/gpu/pipeline_manifest_win.cpp` |
