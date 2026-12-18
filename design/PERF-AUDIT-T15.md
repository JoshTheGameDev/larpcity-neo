# Performance audit, research and plan - `neo-t15-custom` (RTX 5090 / Ryzen 9 9950X3D)

Method: one measured session (`G:\Recomps\LarpNeo\logs\play.log`, 575 s, 2026-12-17, on the t14 build) read
with the new `tools/perf_log.py`; the merged t15 tree; `design/PERF-ROADMAP.md` (the Rust-era roadmap),
`design/PERF-RESEARCH.md`, `docs/findings.md` post-mortems; upstream release notes and tag state; Microsoft,
NVIDIA and Intel documentation. Goal: frames per second and 1% lows, **no** picture-quality loss.

## 1. What was measured

| Phase | Presenting | ms/frame | draws/frame | layer preparing | copies | "on the GPU" | unaccounted |
| --- | --- | --- | --- | --- | --- | --- | --- |
| play (65 samples) | **20.8 fps** (p10 18.9, lowest 8.2) | 48.0 (p90 52.9) | 10,637 | 6.3 ms = **0.59 us/draw** | 0.3 ms, 0.3 MB | 0.0 ms | **41.3 ms = 3.88 us/draw** |
| menus / light (42) | 60.0 fps | 16.7 | 85 | 1.7 ms | 0.3 ms | 0.0 ms | 14.7 ms |

* Queue-idle estimate, medians over 9 windows: total 16.28 ms/frame of which **residual ("awaiting next title
  submission") 13.14 ms = 81%**, copy queue 0.72, Present 0.09, **compute queue 0.00**.
* Resolution is not the lever: 2000x832 to 2656x1104 (1.77x pixels, balanced to ultra quality) moved the present
  rate not at all (21.7-26.6 to 19.6-23.7 fps).
* Card memory has no pressure: budget flat at 31,419 MB, 16.8 GB used, no budget fall, no retirement events.
* Warm-up: 98,707 pipelines in 42.5 s (96,025 resident, 8 new, 0 shader-cache misses). Multi-second stalls
  (2.3-5.0 s) all sit on FG toggles or DLSS/RR feature re-creation, not on blob compilation
  (`created_in_play_compiled=0`).
* Reflex Boost slept 20-24 ms average, 33 ms max: the simulation tick is late and Boost paces around it.
* 44 `larp_gpu::regions` aliasing ERRORs (correctness, `shadow_lookup.cpp:779` / `host_memory.cpp:223`);
  untouched by t15 - filed separately, not a fps item.

## 2. What that means

**The frame is bound by the title's CPU submit path, not the 5090.** 41.3 ms of every 48 ms frame is title
record+submit+waits, 3.88 us per draw at ~10.6k draws/frame; the layer's own share of that is 0.59 us/draw
(15%). Presented 20.8 fps is Frame Generation 2x on a **~10.4 fps base**, so every 1 ms taken off the base frame
buys ~0.5 presented fps, and nothing taken off pixel work can help (the resolution test).

Ruled out for this rig, with the numbers that rule them out:

| Not the wall | Because |
| --- | --- |
| Pixel/geometry shader work | 1.77x pixels, no change; `on the GPU` 0.0 ms |
| Two-host-queue cross waits (roadmap item 3a) | compute queue idle 0.00 ms/frame, copy 0.72 - nothing is waiting on the other queue |
| Card memory budget (roadmap item 2) | budget never falls on 31.4 GB |
| Pipeline compilation during play | `created_in_play_compiled=0`; the multi-second gaps are feature re-creation |
| Descriptor copy volume | copies 0.3 ms / 0.3 MB per frame |

So the work list is: **fewer title draws that produce nothing visible**, **less CPU per draw in the layer**,
**and the t15 wins that remove the tail** - in that order.

## 3. Research

**t15 (now merged) gives us, at zero quality cost:** the pipeline hot list (`LARP_PIPELINE_HOT`: `created::hot()`
+ `created::note_hot()` in `src/gpu/pipeline_make_win.cpp`, queue priority `start(..., hot)` and residency keep)
which is exactly roadmap item 1 and Q5/Q6; texture-heap allocation search; RT geometry non-finite culling and
**one ordered pass** instance-table rebuild with no temporary array; null-descriptor clearing after the heap lock
release; `LARP_COPY_SAME(_EVERY)` for the copy-aliasing hunt; video-memory pressure + spare-heap sweep reporting;
Tracy zones in the submit/copy paths (`-DLARP_TRACY=ON`, `include/larp/core/prof.h`); audio/DStorage polish.
Nothing newer exists upstream to wait for: `git rev-list --count neo-t15..upstream/main` = **0** (main is fully
contained in the tag), so t15 *is* the newest code.

**Post-mortems that already failed here** (`docs/findings.md`, `design/PERF-ROADMAP.md` section 4) - do not spend
days on these: bundles/`ExecuteIndirect` (no shared state to batch, no published gain); bindless heap indexing
(already: no per-draw descriptor copies); more recording threads (the title records on its own 8, the layer must
not reorder); `ID3D12PipelineLibrary` (5.35 GB written per save, 79 s); shipping compiled blobs (adapter/driver
tied); ASD (store-only); GDeflate/Zstd GPU decompression (assets are zlib + BCPack, tests show worse 1% lows);
large pages; hard affinity (`LARP_CORES=fast` already binds); Reflex/Anti-Lag/anti-latency tricks (latency only -
and Reflex 2 Frame Warp is not compatible with DLSS Frame Generation); per-draw micro-tuning measured on 8 GB
cards (that data says GPU-bound; this rig is not).

**Docs that steer the remaining work** (all official): D3D12 records-then-submits per-thread model and why a
single submit thread is the serial point
(https://learn.microsoft.com/en-us/windows/win32/direct3d12/command-queues-and-command-lists,
https://learn.microsoft.com/en-us/windows/win32/direct3d12/design-philosophy-of-command-queues-and-command-lists);
NVIDIA's guidance to spread RT rebuilds, own scratch per build and keep tile-mapping updates off the direct queue
(https://developer.nvidia.com/blog/best-practices-using-nvidia-rtx-ray-tracing/,
https://developer.nvidia.com/blog/advanced-api-performance-memory-and-resources/); Reflex is a pacing/latency
tool, not an fps source (https://developer.nvidia.com/performance-rendering-tools/reflex). Intel's guidance
matches what the layer already does: allocate by topology, do not pin hard
(https://www.intel.com/content/www/us/en/developer/articles/technical/optimizing-threading-for-gaming-performance.html).

## 4. Plan

Gain is on presented fps at 3440x1440 with FG 2x, RR Preset F, DLSS Balanced held fixed. `us/draw` and
`preparing` are read straight from `tools/perf_log.py`, so every item is checkable.

| # | Item | Type | Expected | Effort | Risk | Quality | Legs |
| --- | --- | --- | --- | --- | --- | --- | --- |
| P0 | **Measure inside the 41.3 ms**: one leg with `LARP_CARD_TIMES=1` + `larp_gpu::host=debug`, one with `LARP_ONE_QUEUE=1` cross-check | free | decides P2 | 1 run | none | none | `cardtimes`, `one_queue` |
| P1 | **Drop compute passes RR already replaces** (title denoisers/SSAO/SSR when RR Preset F is on, mirrored from the `emit_forms` leg through `tools/skip_forms.py`) | config, opt-in | -10 to -20% draws at 3.88 us/draw = **-4 to -8 ms base**, i.e. +2-4 presented fps | 2 legs + eye gate | low (visual) | eye-gated per pass | `emit_forms` then a skip leg |
| P2 | **Cut the layer's 0.59 us/draw** once P0 says where it is (descriptor stage, per-draw view lookups, counters, log formatting under gates) | code | -1 to -3 ms/frame base | 1-3 days | low (no picture) | none | `baseline` vs after |
| P3 | **Tail: t15 hot list kept on** (`LARP_PIPELINE_HOT=1` in the game's switches) + prove it with `hot_off` A/B; `LARP_KEEP_GRAPHICS_PIPELINES=1`, `LARP_NEO_PIPELINE_MISS_WORKER=1` stay | config | kills in-play 1% lows | 2 legs | none | none | `hot_off` |
| P4 | **Mip headroom on a 32 GB card**: `LARP_KEPT_MIPS_MB` 2048 to 8192 (budget never fell), `LARP_NEO_CARD_RESERVE=1` stays | config | fewer mip re-uploads, less pop-in | 1 leg | low | **better** | add a leg file |
| P5 | **Pacing config**: FG stays 2x (4x at a 10 fps base buys warnings, not smoothness); A/B `LARP_REFLEX=on` vs the title's boost; add an NVIDIA App profile for `LarpNeo.exe` (log: "path and file name could not be matched to the same profile") | config | 1-3 fps of consistency | 2 legs | none | none | `reflex_on` |
| P6 | **Free driver-side test**: `larp nv-profile --mb 1024` (admin, once) then compare the multi-second feature re-creations | admin | removes 2-5 s stalls if it is the driver shader heap | 3 legs | none | none | re-run `baseline` |

**Next code frontier (only after P0):** tile mapping / compare-fetch off the direct queue (roadmap 3c) and the
"skip records no work" gate for `LARP_SKIP_COMPUTE` passes, both measured against `us/draw`.

## 5. Work done in this pass

* `tools/perf_log.py` - play.log to the tables above: fps/ms-per-frame percentiles, per-phase split, **us/draw**,
  unaccounted CPU, queue-idle split with residual share, pipeline waits, budget fall, hot-list waits, video
  pressure, copy-MB, dropped draws, ERROR-by-asker, WARN categories. Verified against the 2026-12-17 log.
* `tools/perf_ab.ps1` - leg runner: sets `LARP_*` from a leg file, launches `LarpNeo.exe` directly (the file
  cannot override what is already in the environment, env wins on that path), records for N seconds, saves the
  log per leg, then prints all legs side by side. `-Manual` mode times from your click.
* `config/audit/` - 11 leg files: `baseline`, `cardtimes`, `one_queue`, `hot_off`, `descriptor_on`,
  `fence_barriers`, `reflex_on`, `emit_forms`, `alias_memo`, `alias_scatter`, `alias_geomwhole`.
* `tools/skip_forms.py` - harvests shader hashes from a log (with `stage=compute` evidence, kilobytes, and the
  replace-file names) and prints a ready `LARP_SKIP_COMPUTE=` line, capped small, candidates only.
* `bin/neo-switches.txt` in the game (backed up as `neo-switches.t14bak-20261218.txt`): hot list on,
  `LARP_GPU_COPY_DESCRIPTORS=0`, `LARP_DSTORAGE_ARC_ZLIB_RETRY=1`, documented A/B and aliasing bisect ladders.

## 6. What to run (Josh, ~25 minutes)

```powershell
cd "W:\LLM Stuff\Recomps\larpcity-neo"
powershell -File tools\perf_ab.ps1 -Legs baseline,cardtimes,one_queue -Seconds 240 -Manual
powershell -File tools\perf_ab.ps1 -Legs hot_off,reflex_on,emit_forms -Seconds 240 -Manual
```

Then send back `W:\LLM Stuff\Recomps\perf\*\cmd.txt` + the `play.log` set, and the top 8 hashes from
`python tools\skip_forms.py <results>\emit_forms\play.log --top 8 --switch 4` with a note on which ones you can
see change the picture. P2 starts from the `cardtimes` answer.
