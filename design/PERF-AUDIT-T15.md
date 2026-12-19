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

## 7. Session of 2026-12-18 13:54 (265 s, fork build on t15) - the bottleneck moved

The fork's t15 build is installed in `G:\Recomps\LarpNeo` (backup of the previous one kept as
`bin\larp_aab9220_bak.exe`). Against the t14 baseline recorded in section 1:

| | t14 baseline | this session |
| --- | --- | --- |
| median play frame | 48.0 ms / 20.8 fps | **34.2 ms / 29.2 fps** |
| card busy | ~3% | **73-85%** |
| draws per frame | 10637 | 7437 |
| layer preparing | 6.3 ms (0.59 us/draw) | 6.7 ms (0.90 us/draw) |
| queue idle, ms/frame | 16.28 | 11.78 |
| 1% low | - | 15.9 fps median, 0.4 fps at the worst |

The submit path is no longer the limit. The residual "awaiting the title's next submission" is now
*correct* behaviour, not a stall: a frame is 34.2 ms of which about 25.1 ms is the card working,
6.7 ms is the layer preparing, and only about 2 ms is genuine CPU headroom. The analyser's
"unaccounted" column reads as CPU time only while the card is idle, which was true of t14 and is not
true now; the numbers above come from the card-busy percentages instead.

### What is left: the GI tier's flicker

Every present gap past a second landed on the title rebuilding its FidelityFX context and NGX
creating the upscaler again, four times in three minutes (13:57:12, :27, :44 and 58:00), each at the
2288x960 to 3440x1440 parameters it had already used - gaps of 2276, 1859, 1770 and 1903 ms, with
99.9th-percentile frame times of 1.9 to 2.4 s and one-percent lows of 0.4 to 0.5 fps. Each was
immediately preceded by an `active GI tier changed` line. `rt_ultra` in `raw` mode maps the title's
GI tier straight onto the SR's full-res-direct/half-res choice, and that tier is the title's own
load-shedding estimate: under load it dips for a few frames and comes back. Fixed in 464d5d4 by
letting a new tier settle for `LARP_RT_ULTRA_GI_SETTLE` frames (45) before the SR mode follows it.

The same flicker is now the best lead on the `larp_gpu::regions` aliasing errors, which the audit
listed as still open:

| session | duration | GI changes | new FFX context | aliasing errors |
| --- | --- | --- | --- | --- |
| t15 previous (`audit-results/t15-custom-play`) | 925 s | **1** | 1 | **0** |
| this session | 265 s | 3 | 5 | **44** |
| t14 baseline | 575 s | 2 | 8 | 44 |

The 925 s run never left full-res SR and reported nothing. Both error sites - `shadow_lookup` reading
through a window of title memory over a GPU-owned buffer, and `host_memory` reading a buffer's own
range - are geometry/heap paths, which is exactly what a GI tier drop and its SR rebuild churn.
After the settle fix, the expectation is that the errors go away with the flicker; a long session
that stays clean is the evidence. If they return while `active GI tier changed` stays absent, the
correlation is wrong and the bisect ladder in section 6 stands.

### Other findings, both ours, both fixed in 464d5d4

* The frame generation line claimed 5 to 8 presents "per title frame" at 2x. Its counters are
  exchanged on the five-second report but it was divided by the frames of one second.
* `LARP_PIPELINE_HOT` came up `listed=0 made_live=0`, which is correct for this run: the hot list
  records pipelines that waited long *at their first draw in play*, and 98727 cached PSOs meant none
  waited. Nothing to fix; the switch pays off on a cold or partially cold cache, not here.

### Not bottlenecks (measured, so they stay off the list)

* **The aliasing ERROR lines themselves.** `nth` doubles (1, 2, 4, ... 2048), so 44 lines cover
  thousands of reads of two 2 MiB heap regions that were never mapped GPU-owned. The reads go through
  the page tables without a copy. Fix the geometry for correctness, not for frames.
* **DirectStorage.** Peak 1156 MB/s against a 990 PRO that does about 7 GB/s; queue 99th percentile
  mostly 1 to 5 ms. It is not the feed.
* **Reflex sleeps.** Median 2.2 ms, and corr(fps, sleep) = -0.33, i.e. it reacts to slow frames rather
  than causing them.
* **The 1245184-slot view heap.** That is the translator's clamp probe, not a real heap; a heap that
  large cannot be made. The warning is the probe's own noise.
* **CPU cores.** 8-13 of 32 busy in play; the record path is single-threaded per list, but the card is
  the wall now, so more recording threads would not raise the frame rate.

## 8. Session of 2026-12-19 (c8e8ef1): the dead FG caught in the act, and the gap switch wired

The newest `play.log` (the 17:03 run, 2022 lines) ends its frame generation like this:

```
17:08:01  Streamline: DLSS Frame Generation switched on=false times=1 code=39 result=warning: out of VRAM
17:08:06  Streamline frame generation: 276 presents (1.00 per frame), 3 tagged, 273 without inputs
```

That is the silent death in the act: the driver answers `slDLSSGSetOptions` with **39 (`warning:
out of VRAM`)**, generation keeps reporting itself on for seconds, then every present goes without
its inputs. Code 39 was only visible on the switch path; nothing asked the driver what the generated
frames want before asking for them. Fixed in `c8e8ef1`: the capability probe now sets
`eRequestVRAMEstimate` and says the figure once (`the card memory it expects mb=... times=...`), and
a 39 from any step says what it means. The estimate rides the probe's own options only - the options
that reach `slDLSSGSetOptions` keep the flags they had, which the goldens check.

The same session also proves the coalescing verdict: the card-times report still counted 7.0 sends
of 177.8 copies a frame in small_heap_send with `LARP_OPT_COPY_COALESCE_GAP=256` set in the switch
file - because `drain` zeroed the gap on every bounded drain and the feeder always drains bounded
(`kFeedMost` = 4096).
`LARP_OPT_COALESCE_GAP_ON_FEED` (off by default, whole-range checks unchanged) lifts that clamp for
an A/B: legs `gap_on_feed.txt` (256) and `gap_on_feed_4096.txt`, baseline `clean_baseline.txt`.

Also settled, by reading rather than measuring:

* **The NVIDIA shader heap is already right.** The log's third line: `nvidia shader heap: 2048 MiB,
  from the driver profile`, and `larp nv-profile --exe LarpNeo.exe` reads the `Victory` profile
  holding `bin/larp.exe` at 2048 MiB (0x80000000). The root `LarpNeo.exe` matches no profile and
  needs none: it is the launcher, it imports no D3D12/DXGI, and the layer is the process that makes
  the device. NVPI-R's `Reference.xml` carries the same setting (`0x001ABC0F`, "VA space reserved
  for the shader heap", DX12 default 512 MB, DXR needing more), so the driver's own default is what
  the 98707-PSO boot outgrows - the 2048 MiB profile is the cure and it is already applied.
* **NVPI-R has no DLSS preset knobs.** Its DLSS entries are opaque reserved keys; model choice
  lives in the NVIDIA App override or, as here, in the layer's own `LARP_DLSS_PRESET` /
  `LARP_RR_PRESET`, which beat it anyway. Nothing to set there.
* `LARP_FAST_LEGACY_MUL` (merged from upstream) is keyed in the pipeline identity (`emit.h
  kSwitches`), so its leg `fast_mul_on.txt` runs cold once, then warm - the warm number is the one.

The live install at `G:\Recomps\LarpNeo` moved from `cpp-464d5d4` to `cpp-c8e8ef1` on 2026-12-19
(bin\larp.exe + bin\larp.pdb + LarpNeo.exe; old copies kept as `larp_cpp-464d5d4_bak_*.exe` and
`LarpNeo_cpp-464d5d4_bak_*.exe`). 2221 unit tests pass; ctest shows the same 12 pre-existing
refdiff divergences, verified identical to the pre-change list.
