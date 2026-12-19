# LarpCity Neo features and settings

This guide covers the native **Windows AMD** and **Windows NVIDIA** packages. Both use the C++ Direct3D 12 renderer and shader translator. The selected adapter, driver and available runtimes determine which features work. Check **F10** for the active settings and **F9** for performance.

For offline timing charts, shader preparation and repeatable route comparisons, see [Neo benchmark reports](tools/NEO-BENCH.md).

## Choose a starting point

| Goal | Try first | What to watch |
| --- | --- | --- |
| Reliable visual comparison | Keep `pipeline_misses = wait` and frame generation off. | A first-use pause can mean a pipeline is compiling. Compare repeat runs with similar cache state. |
| Less video memory use | Choose **Series S** or try **low** under **This PC**. Change one at a time. | Check the F9 VRAM row against the current budget. Lower texture detail if usage stays high. |
| Less system memory use at startup | Set `preload_threads = auto` and leave full pipeline retention off. | Windows commit measures memory Windows has promised to back with RAM or the page file. It is separate from VRAM. |
| A sharper image | Try **quality** or **native** under **F10 → Picture**. | Higher internal resolution increases GPU work. Check frame time before adding sharpening. |
| Smoother presentation | Establish a stable base rate, enable a supported upscaler, then try `2x`. | Generated frames improve motion continuity. Input still depends on the base rate. |

## Where settings live

All relative paths start beside `LarpNeo.exe`. Keep a copy of any file you customize. Close Neo before editing files by hand so later changes from the interface cannot overwrite your edit.

| Location | Purpose | When changes apply |
| --- | --- | --- |
| `launcher.ini` | Remembers the **Play** choices and advanced launcher settings. | Next launcher start |
| `options.ini` | Five startup options shared by the launcher and the two command shortcuts. | Next run |
| `settings.ini` under `data\` | Picture, latency, memory and advanced rendering settings. Use **Settings → Open settings.ini** to find the active file after the first run. | F10 shows immediate changes, renderer resets and next-start changes. |
| `controls.example.ini` → `controls.ini` | Optional custom keyboard and mouse layout. An existing `controls.ini` takes priority over the built-in profile. | Next run |
| `bin\neo-switches.txt` | Optional overrides for diagnostics and advanced features. The packages leave this file absent. | Next run |
| `recommended-settings.txt` | The latest hardware recommendations. **This PC** lets you review suggested changes. | Only the changes you confirm are applied. |
| `cache\` and `logs\` | Local caches and diagnostic output. | Neo writes these during use. |

Start with the launcher for common changes. Use **F10** while Neo is running. For manual edits, keep one `key = value` line per option. A `default` value in `settings.ini` lets Neo choose the value, including any active preset. Restore the shipped values below to undo startup changes.

## Launcher

| Page | What you can do |
| --- | --- |
| **Play** | Select **Series X** (default) or **Series S** (lighter rendering profile), choose an input mode and choose whether to keep the startup video (off by default). Review run status and open a crash report if one exists. |
| **This PC** | Run the hardware check, inspect recommendations, preview individual changes and confirm selected rows. Change graphics mode and pipeline worker count here. |
| **Settings** | Set the startup cap and streaming budget. Once `settings.ini` exists, adjust resolution, upscaling, sharpening, frame generation, Reflex, texture detail and ray-tracing options. Open either INI for the full list. |
| **Tools** | Review the local copy plan before confirming it. The source stays unchanged. Cache reuse depends on compatibility. Open logs and the optional extensions folder, create a report ZIP or open the issue page. NVIDIA profile controls require driver support. |
| **Updates** | Check the public Neo release list on demand and open the release page. The launcher never applies updates automatically. |

Launcher edits can create `options.ini.bak` and `settings.ini.bak`. Check the preview when applying recommendations so you keep intentional overrides.

### Advanced launcher settings

In **Settings → Advanced settings**, change one option at a time. These choices apply next time you select **Play** in the launcher. They leave the command scripts unchanged. Select **default** to stop requesting an option. An explicit entry for one of these four switches in `bin\neo-switches.txt` takes priority, including edits made while the launcher is open.

| Option | When to try it | Equivalent switch |
| --- | --- | --- |
| **Packed pipeline cache** | Experimental. Writes new pipeline blobs in batches to `pso.pack` with an index in `pso.idx`. Keeps existing loose files readable. A second writer falls back to loose files. Returning to default leaves the pack on disk and may require preparing some entries again. | `LARP_NEO_PSO_PACK=1` |
| **Audio decode workers** | Try this for crackling or dropouts. Moves decoding and reverb to worker threads. Restore default if the sound starts to lag. | `LARP_AUDIO_DECODE_THREAD=1` |
| **Whole geometry buffers** | Tries larger buffers on adapters with at least 14 GiB of dedicated VRAM and enough remaining budget. May increase memory use. | `LARP_NEO_GEOMETRY_WHOLE=1` |
| **DLSS frame generation backend** | NVIDIA only. Choose **streamline** if you have the compatible runtime. Enable frame generation separately. The package does not include the runtime. | `LARP_FG_BACKEND=streamline` |

### Language and command-line options

Automatic language selection uses Simplified Chinese for Windows display languages `zh-CN`, `zh-SG` and `zh-Hans` variants, and English otherwise. To override it for one launch, use `LarpNeo.exe --launcher-language zh-CN` or `LarpNeo.exe --launcher-language en`. This affects only the launcher window. F9, F10 and raw diagnostics retain their original language.

| Option for `LarpNeo.exe` | Effect |
| --- | --- |
| `--launcher-language auto`, `en` or `zh-CN` | Choose the launcher language. `auto` is the default. |
| `--play` | Run without opening the launcher window and wait for the result. Saved preferences supply missing choices. |
| `--series-x` or `--series-s` | Override the profile for a `--play` run. |
| `--input auto`, `--input pad` or `--input kbm` | Override automatic, controller-only or keyboard and mouse input for a `--play` run. |
| `--intro` or `--no-intro` | Keep or skip the startup video for a `--play` run. |
| `--root <folder>` | Choose another Neo package folder for the launcher. Normally it uses its own directory. |
| `--render-test <folder>` | Developer option that renders sample launcher pages to PNG files. |

### All five startup options

| `options.ini` key | AMD default | NVIDIA default | Choices and effect |
| --- | --- | --- | --- |
| `graphics_mode` | `default` | `default` | `default`, `low`, `lowest`. Presets fill unspecified settings for this run. |
| `frame_rate` | `60` | `60` | `30`, `40`, `60`. Select the startup frame cap. The actual rate depends on hardware and workload. |
| `stream_budget` | `default` | `default` | `default` or a positive whole number of MB. The launcher offers 1500, 2000, 2500, 3000 and 3500. A lower budget reduces streamed detail. Too little can cause repeated loading. |
| `preload_threads` | `auto` | `high` | `auto` or `high`. More parallel compilation can shorten startup and increase peak memory use. |
| `pipeline_misses` | `wait` | `wait` | Edit this line in the file. `wait` can pause a frame to complete a required pipeline. `worker` moves eligible graphics misses to background workers and can briefly omit draws. Required compute work still waits. |

**Preset behavior.** With `graphics_mode = default`, the startup frame cap overrides F10. With `low` or `lowest`, the shipped cap of `60` counts as unspecified. To keep the higher cap with a preset, choose it in F10. Either lower value set explicitly at startup takes priority. NVIDIA's shipped `high` worker setting also yields to a selected preset.

- **Low** selects 1920×1080, the lowest `frame_rate` choice and more conservative graphics memory settings. It is a starting point for 6–8 GB cards.
- **Lowest** selects 1280×720, reduces texture detail by one level, disables dynamic ray-traced shadows and selects low acceleration-structure quality. It is a starting point for 4 GB cards.
- Explicit picture choices can override preset values. The presets leave saved picture settings intact. The default streaming ceilings are 6236 MB for Series X and 3977 MB for Series S. A budget at or above the profile ceiling has no effect.

## Controls and overlays

In Automatic mode, controller activity takes priority. Keyboard mapping resumes about 300 ms after the last controller input. Controller-only mode leaves the pointer free. **Keyboard + mouse** enables key prompts and direct mouse control. For custom bindings, copy `controls.example.ini` beside the launcher as `controls.ini`, edit the copy and restart. See the [controls guide](CONTROLS.md) for layouts, sensitivity, controller behavior and input shortcuts.

| Shortcut | Action |
| --- | --- |
| **F5** | Temporarily return to the standard keyboard layout when the alternate input layout is active. Press again to restore it. |
| **F6** | Toggle mouse capture when keyboard and mouse input is active. |
| `[` and `]` | Decrease or increase sensitivity while the mouse is captured. |
| **F7** | Toggle the alternate camera perspective where supported. |
| **F8** | Cycle automatic, off and on for camera centering where supported. |
| **Alt + Enter** | Toggle between a window and borderless full screen. |
| **F9** | Cycle through the small performance panel, medium panel and off. The default is off. |
| **F10** | Open or hide settings. The **Controls** tab reports the active profile and input status. Edit bindings in `controls.ini`. |
| **Up / Down**, **Left / Right** | Select a row and change pages. While editing, use left and right to choose a value. |
| **Enter** or controller **A**, **Esc** or controller **B** | Begin or confirm an edit, or cancel and go back. |

Use F5, F6, F8 and the sensitivity keys with keyboard and mouse enabled and F10 closed. Sensitivity and centering shortcuts affect the current session.

The classic F10 menu shows which settings are unavailable, overridden or deferred until restart. Its alternate style, import and export rows are inactive in these packages.

## Picture and performance

**F10 → Picture** is the fastest way to check an active setting. Select a row and read its status before changing it. An unavailable provider can leave Neo using its built-in rendering path. A renderer reset can briefly interrupt the picture.

| Setting | Default behavior | Custom choices |
| --- | --- | --- |
| `resolution` | Profile output size | `1280x720`, `1664x936`, `1920x1080`, `2560x1440`, `3440x1440`, `3840x2160` or `5120x1440`. Restart to apply. The launcher identifies the current display size and ultrawide choices. |
| `upscaler` | Try DLSS, then FSR, then the built-in path. | `off` keeps the built-in path. `dlss`, `fsr` and `dittosr` request a specific provider. |
| `upscaler_mode` | Half the output width and height with an active provider. | `native` (100%), `ultra quality` (77%), `quality` (67%), `balanced` (58%), `performance` (50%) or `ultra performance` (33%). Dimensions round to multiples of 16. |
| `upscaler_sharpening` | Off | `off` or `0.1` through `1` in tenths. DLSS uses NVIDIA Image Scaling sharpening. FSR uses its own. DittoSR uses its own configuration. |
| `frame_generation` | Off | `off` or `2x` through `6x`, subject to the selected provider. At `2x`, one generated frame accompanies each rendered frame. |
| `frame_generator` | Prefer DLSS when available, then FSR. | `dlss`, `fsr`, `mvfg` or `ditto`. Choose the generator separately from the upscaler. |
| `reflex` | On where supported | `off`, `on` or `boost`. Reflex adjusts CPU timing to reduce latency. Boost can increase clock speed and power use. |
| `texture_detail` | No reduction | `full`, `1 level down` or `2 levels down`. Lower detail reduces texture memory use. |
| `exposure` | Neutral | Choose a brightness offset from −2 to +2 EV. |
| `hud_placement`, `hud_scale` | Automatic placement and 100% size | Experimental overlay layout where supported. Choose `centered` or `screen edges` and `50%`, `75%`, `100%`, `125%` or `150%`. |

### Provider availability

Both packages include the DLSS and FidelityFX libraries. Each runtime checks the selected GPU and driver independently. Full rendering requires Direct3D 12 shader barycentrics, mesh shader support and DXR 1.1 ray queries. If the launcher reports an unsupported GPU, check the capabilities listed in the log before changing quality settings.

| Provider | Availability and limits |
| --- | --- |
| **NVIDIA DLSS** | Requires compatible NVIDIA hardware, a driver that exposes the requested NGX feature and the matching runtime. Upscaling and frame generation have separate capability checks. The driver reports the maximum generation multiplier. |
| **AMD FSR** | Requires a FidelityFX provider for the selected adapter. Available versions depend on runtime and driver support. Frame generation supports `2x`. |
| **MVFG** | Neo's built-in frame generator, selectable on either package. Supports up to `6x` when the required inputs are available. |
| **DittoSR** | Optional external runtime, absent from both packages. Select `dittosr` for upscaling or `ditto` for generation. Its own `frame_gen=1` setting is required for `2x` generation. |
| **NVIDIA Reflex** | Requires supported NVIDIA driver interfaces. Active Streamline frame generation can require Reflex even when the preference is off. AMD Anti-Lag 2 is unavailable in these native packages. |

For frame generation, first enable a working DLSS, FSR or DittoSR upscaler. Select the generator and then the multiplier. Check the F10 status and the `frame generation` lines in `logs\play.log` for the active limit. Neo can present the original frame if the required inputs are missing. If motion looks unstable, compare with generation off using the same resolution and cap.

### Advanced picture options

**F10 → Untested** contains experimental controls. A listed option can have little or no visible effect. The comments above each key in `settings.ini` list its accepted values, when it takes effect and any higher-priority override. Use `default` to clear an individual override.

- **Shadows and ray tracing.** `rt_directional_shadows`, `rt_local_shadows` and `bvh_quality` offer `low`, `medium`, `high` and `ultra`. Lower values can reduce GPU work or memory use. **Turn off five shadow effects** changes `rt_lod_light_shadows`, `rt_dynamic_shadows`, `shadow_alpha_tinted_shadows`, `shadow_long_shadows` and `shadow_particle_shadows` together. Restore those five keys individually to undo it.
- **Image quality.** The advanced rows include temporal anti-aliasing, motion blur, gamma, sharpening, lighting, reflections, volumetrics, tessellation and texture quality. Keep `taa` and `scaling_mode` at their defaults when comparing external upscalers.
- **Frame timing and memory.** Advanced rows expose synchronization interval, compute and transfer queues, shading rate, streaming quality, texture distance and texture updates per frame. Adjust one setting at a time. The startup frame cap remains the first place to set a target.

## Pipeline preparation and memory

Neo caches compiled pipelines locally. A cold cache, a driver change or different shader settings can increase preparation time. A warm cache can still need new pipelines. The progress display distinguishes cache loading from compilation.

- **AMD auto** uses half the logical processor count, limited to 1–8 workers. **NVIDIA auto** uses Neo's CPU and RAM policy. **High** requests three quarters of the logical processor count, limited to 2–24.
- **AMD startup protection** activates automatically below 4 GiB of available Windows commit. Only the first two successfully started workers take speculative jobs. Other workers can still handle direct requests. Normal scheduling resumes at 6 GiB, if memory sampling fails, or when the startup hold ends. This does not change the VRAM budget.
- **Local cache location.** Set `pipeline_cache_dir` in `settings.ini` to a writable folder to change the pipeline cache location. Use `default` to restore Neo's location. Restart after changing it.
- **Retention.** `keep_graphics_pipelines` defaults to off. Choosing `on` retains more compiled graphics pipelines in memory. This can reduce later compilation stalls and greatly increase Windows commit usage. Restart to apply.
- **Hot list.** Off by default. Set `LARP_PIPELINE_HOT=1` (or `on`) to record pipelines that cause long waits in play in `hot-pipelines.txt` beside the other pipeline lists (bounded to the top 512 by total wait time, plain text, shareable). Stored wait times and counts are halved on the first successful hot-list save of each run so old waits age out. On the next start, Neo warms the listed pipelines first during the startup hold and keeps them resident under the same Windows commit guard as drawn pipelines.

## Advanced switches

Use the optional UTF-8 file `bin\neo-switches.txt` for settings that have no launcher control. Enter one `NAME=value` per line. A `#` starts a comment. The launcher clears inherited `LARP_` variables, then supplies its own choices. Neo reads the file at startup and leaves variables already set by the launcher unchanged. Remove a line or comment it out and restart to restore normal behavior.

For example, to start borderless with a compact panel in the upper right, use these lines.

```text
LARP_DISPLAY_MODE=borderless
LARP_PERF_OVERLAY=mini
LARP_PANEL_CORNER=top-right
```

### Test 15 switches this fork has in `bin\neo-switches.txt`

| Switch | Effect |
| --- | --- |
| `LARP_PIPELINE_HOT=1` | The Test 15 hot list: the pipelines that waited longest on the last start are prepared first. Documented under "Pipeline preparation and memory" above. |
| `LARP_COPY_SAME=1` (with `LARP_COPY_SAME_EVERY=64`) | Test 15 copy diagnostic: says when a copy writes a payload that is already at that identical range. Used for the `larp_gpu::regions` aliasing hunt; run it for one session, then comment it out. |
| `LARP_OPT_DSP_FMA=1` | Test 15 audio: the reverb multiply-add path. Changes audio math, never a pipeline description. |
| `LARP_DSTORAGE_ARC_ZLIB_RETRY=1` | Test 15 DirectStorage: retry the arc + zlib decode path before failing the request. |
| `LARP_DSTORAGE_ZERO_READ_REPORT=1` | Test 15 DirectStorage: report requests that read zero bytes. |
| `-DLARP_TRACY=ON` (build time) | Tracy zones in the submission and copy paths (`include/larp/core/prof.h`), for finding where the CPU submit path spends the frame. Off in shipped builds. |

### Switches this fork adds on top of upstream

`LARP_RR`, `LARP_RR_PRESET`, `LARP_RR_SKIP_HOLEFILL`, `LARP_RR_SHADOW_PATCH_EARLY`, `LARP_RR_DIAG`,
`LARP_RT_ULTRA`, `LARP_RT_ULTRA_PROBES`, `LARP_RT_ULTRA_DIST_SCALE`, `LARP_RT_ULTRA_RTGI_BATCH`,
`LARP_RT_SR_RES`, `LARP_RT_ULTRA_GI_SETTLE`,
`LARP_SHADER_REPLACE_EXCLUDE`, `LARP_EMIT_FORM_LOG`, `LARP_EMIT_RULES_LOG`, `LARP_SKIP_COMPUTE`,
`LARP_UI_TEX_DIAG`, `LARP_OPT_COPY_COALESCE_GAP`, `LARP_OPT_COALESCE_GAP_ON_FEED`, `LARP_ASYNC_COPY_BATCH`, `LARP_ASYNC_TEX_COPY_BATCH`,
`LARP_NATIVE_DEPTH_UAV`, `LARP_GPU_COPY_DESCRIPTORS`, `LARP_RT_TLAS_FAST_BUILD`, `LARP_FENCE_BARRIERS`,
`LARP_AGILITY_EXPERIMENTAL`, `LARP_OVERLAY_GATE`, `LARP_OVERLAY_FG`, `LARP_OVERLAY_DIAG`,
`LARP_OVERLAY_HOLD_MS`, `LARP_OVERLAY_WINDOW`, `LARP_SLFG_LINE`. See [T15-MERGE.md](T15-MERGE.md) for what the Test 15 merge kept, changed and why.

### The GI tier's flicker and the multi-second stalls it caused

With RT Ultra in `raw` mode and `LARP_RT_SR_RES` left on its default (`auto`), the SR mode follows the
title's own GI tier: full-res direct at Ultra, half-res upscaled below it. That tier is the title's
load-shedding estimate and it dips for a few frames whenever a ray-tracing pass falls out of budget.
In the session of 2026-12-18 each dip made the title throw away its FidelityFX context and NGX build
the upscaler again - four times in three minutes, at the same 2288x960 to 3440x1440 parameters it had
already used - and each rebuild opened a 1.8 to 2.3 second hole in the presents, showing as a 0.4 to
0.5 fps one-percent low. The GI tier is now acted on only once it has held long enough to be real.

| Switch | Default | Effect |
| --- | --- | --- |
| `LARP_RT_ULTRA_GI_SETTLE` | `45` | Frames of the title's SR updates a new GI tier must hold before the SR's mode follows it. `0` restores the old instant response, stalls included. A settled dip leaves the picture in the mode it was already rendering with, which is what it returns to when the dip ends. |

The ray-tracing settings (`global_illumination_quality`, `reflection_quality`) still take effect the
moment the title applies them: those go through `set_sr_res_mode` and `set_mode`, which adopt the
tier at once rather than waiting for it to settle.

### The mod menu's overlay window

A mod menu drawn over the game (Kerosene through ViceHook) takes the keyboard focus without the
title being told, so the game keeps playing behind a page you are reading. The overlay gate notices
and, while the menu has the screen, rests the title's keyboard, controller and mouse and stands
frame generation aside - a menu page changes what is on screen without the title's motion vectors
saying so, which shows as flicker in the generated frames. Both return when the menu closes.

| Switch | Default and choices |
| --- | --- |
| `LARP_OVERLAY_GATE` | On by default. `0` lets the game keep playing behind an open menu. |
| `LARP_OVERLAY_FG` | On by default. `0` keeps frame generation running through the menu. |
| `LARP_OVERLAY_DIAG` | Off by default. `1` logs each window found in front, to name a menu the gate does not yet match. |
| `LARP_OVERLAY_HOLD_MS` | `30`. How long the hold runs on after the menu was last seen, 1 to 10000. Raise it if the input comes back in the middle of a page. |
| `LARP_OVERLAY_WINDOW` | Extra window-class names to treat as the overlay, separated by commas. |

### Frame generation's report

`LARP_SLFG_LINE=1` prints one line every 5 seconds saying how many presents frame generation was
tagged on, how many carried a hudless colour and an interface buffer, how many had no camera, and
how many frames DLSS-G actually showed. The line prints itself whenever a window looks wrong even
without the switch. See [design/FG-FLICKER-AND-OVERLAY-T15.md](design/FG-FLICKER-AND-OVERLAY-T15.md).

The layer also asks Streamline what memory its generated frames will hold and says it once, with
the first capability line: `the card memory it expects mb=… times=…`. Streamline can answer with
code 39 (`warning: out of VRAM`) when the card is too full for what was asked, and that answer is
still an `on`: generation runs from a smaller working set and can stop mid-play while the layer
keeps reporting it running. The switch line already prints 39 by name (`code=39 result=warning:
out of VRAM`); when the capability probe answers 39 the log adds its own line there, naming the
lower multiplier or the smaller kept set as the way to stop it. Compare the figure with the budget
the memory lines report before raising a multiplier: NVIDIA's own run-time table puts frame
generation at about 489 MB of card memory at 1440p and 725 MB at 4K, on top of everything else,
and says the footprint barely changes between 2x and 6x.

### Display and overlay switches

| Switch | Default and choices |
| --- | --- |
| `LARP_DISPLAY_MODE` | Windowed by default. `borderless` covers the current monitor. |
| `LARP_STRETCH` | Preserves aspect ratio by default. `1` fills the window and can distort the image. |
| `LARP_PERF_OVERLAY` | `off`, `mini` or `medium`. F9 changes the current size. |
| `LARP_PANEL_CORNER` | `top-left` by default. Also accepts `top-right`, `bottom-left` or `bottom-right`. |
| `LARP_PANEL_SCALE`, `LARP_PANEL_OPACITY` | Small panel percentages. Scale defaults to 100 and ranges from 50 to 200. Opacity defaults to 50 and ranges from 0 to 100. |
| `LARP_PANEL_COLOR` | Small panel background. Choose `black` (default), `plum`, `graphite`, `navy`, `petrol`, `forest`, `wine`, `violet`, `brown` or `midnight`. |
| `LARP_PANEL_SMALL_DETAIL` | Details are visible by default. Set `0` for a simpler compact panel. |

### AMD and NVIDIA comparisons

Leave these unset for normal use. Change one line per comparison and keep the same driver, cap and cache conditions.

| Scope | Switch or control | Purpose |
| --- | --- | --- |
| Both | `LARP_DXIL_LAYOUT=original` | Neo uses SDK-compatible shader metadata on AMD and on NVIDIA adapters reporting a maximum wave size of 32 or 64. Use `original` to compare. Switching layouts can trigger shader preparation. |
| NVIDIA | `LARP_BUFFER_HEAP_MB=128` | Cards with up to 8 GiB of dedicated memory use 32 MiB buffer blocks. Other cards use 128 MiB. Choose `32`, `64` or `128` to compare. |
| NVIDIA | `LARP_COMPACT_TEXHEAPS=0` | On cards with up to 8 GiB and Tier 2 support, Neo shares compact texture heaps by default. Use `0` for separate 64 MiB pools, `1` for separate compact pools or `shared` to request sharing on Tier 2. |
| AMD | `LARP_JOIN_EDGES=0` | Neo simplifies empty shader branches by default on native AMD. Set `0` to compare. Under Wine the default is off and `1` opts in. Changing the effective setting can trigger preparation. |
| AMD | `LARP_HEAP_FIRST_LANE=0` | AMD normally reads a uniform pixel shader descriptor index from the first active lane. Set `0` to compare with the earlier behavior or `1` to enable it explicitly. |
| AMD RDNA 2 | `LARP_HEAP_NONUNIFORM=0` | Identified RDNA 2 adapters preserve per-lane descriptor selection in one affected compute shader by default. `0` disables that workaround. `1` forces it for that shader on AMD. |
| Both | `LARP_ONE_QUEUE=1` | Routes compute work through the graphics queue for diagnosis. Separate queues are the default, including on RDNA 2. Sharing a queue can reduce overlap. |
| NVIDIA | **Tools → NVIDIA shader heap** | Inspect the current driver profile before changing it. The launcher offers 1024 or 2048 MiB. Record the original value first. A change needs administrator approval and takes effect on restart. If the tool updates an existing profile, removing the Neo profile will leave that change in place. |
| NVIDIA | `LARP_CVV=1` | Opt in to CPU-visible VRAM through NVAPI on supported systems with a BAR larger than 256 MiB when native GPU upload heaps are unavailable. Off by default. Use the startup switch because the native renderer ignores the `nvapi_cvv` file row. |
| NVIDIA | `LARP_FG_BACKEND=streamline` | Optional alternative to the normal NGX generation path. Requires a compatible Streamline runtime, absent from the packages. `LARP_STREAMLINE_DIR` can point to its folder. |

### Optional performance settings

The following comparisons are opt-in unless a row says otherwise. Keep `pipeline_misses = wait` for a consistent visual baseline. More preparation or retention can increase startup time, CPU use and memory use.

| Area | Setting and effect |
| --- | --- |
| Preload only | `LARP_PRELOAD=1` prepares pipelines from earlier runs and exits after preparation. Remove this line before the next normal run. `LARP_PRELOAD_FLUSH_S` limits the wait for pending cache writes in this mode, default 120 seconds. |
| Warmup profiles | `LARP_PROFILE_WARMUP=1` defers some unused graphics pipelines during startup. With matching local cache records, `LARP_PIPELINE_NEIGHBORS=family` or `siblings` can also prepare related pipeline states. Leave quad prewarming and asynchronous misses off for this comparison. |
| Hot-list retention | `LARP_PIPELINE_HOT` is off by default. Set `1` or `on` to record pipelines that caused long waits in play to `hot-pipelines.txt` (top 512 by total wait, wait times and counts halved on the first successful hot-list save of each run), warm them ahead of ordinary listed pipelines at startup, and keep them resident while Windows commit headroom holds. |
| Background preparation | `LARP_NEO_PIPELINES_AHEAD=1` prepares likely graphics pipelines after the initial hold. `LARP_NEO_PIPELINES_AHEAD_THREADS` accepts 1–4 and defaults to 2. `LARP_NEO_PIPELINES_AHEAD_MB` overrides the default budget of 64 MiB per GiB of RAM above 16 GiB, capped at 4096 MiB for the automatic budget. |
| Full retention threshold | `LARP_NEO_KEEP_ALL_RAM_GB=1` requests full retention on systems with 64 GB of RAM and at least 64 GiB of free Windows commit. A number of 32 or higher sets a custom RAM threshold. Leave this off on memory-constrained systems. |
| First-use compilation | `LARP_NEO_PIPELINE_MISS_WORKER=1` can assign a requested graphics pipeline to an idle worker while the caller waits. The separate `pipeline_misses = worker` option can skip an affected draw. |
| Video memory | `LARP_NEO_CARD_RESERVE=1` requests a reservation from Windows. `LARP_NEO_CARD_TRIM=1` avoids retaining extra streamed textures while over target. Low and lowest request both automatically. `LARP_NEO_BUDGET_ADVISOR` logs budget reductions by default. Set `0` to silence it. |
| Texture conversion | `LARP_NEO_DETILE_BANDS=1` lets up to three CPU helpers share eligible texture conversions of at least 1 MiB. Off by default. Remove it if CPU contention or stutter increases. |
| Queue timing | `LARP_CARD_TIMES=full` or `passes` includes a separate GPU gaps line for each measured queue. See [how to interpret queue timing](tools/NEO-BENCH.md#investigate-a-frame-gap). |
| Compute queue | `LARP_COMPUTE_LANE=1` lets more eligible work use a separate compute queue. This experiment stays off with PIX, Streamline or a single queue. Remove the switch if display or stability changes. |
| Ray-tracing counters | Leave `LARP_NEO_RT_COUNTS_ON_CARD` unset for automatic selection. Native Windows builds try mapped video memory on discrete NVIDIA adapters with GPU upload support. Set `0` to use shared memory or `1` to request mapped video memory explicitly. Diagnostics and failed allocations use shared memory. |
| Memory experiments | `LARP_NEO_GEOMETRY_WHOLE=1` tries whole geometry buffers where the adapter and memory budget allow. `LARP_NEO_EPOCH_WATCH=1` changes memory write tracking and can use more RAM for sparse workloads. Test each separately. |
| Pipeline cache writer | `LARP_NEO_BLOB_WRITER` is on by default. It raises writer priority when work accumulates. `LARP_NEO_BLOB_FLUSH_S` controls how long shutdown waits for pending writes, from 2 to 600 seconds, default 90. |
| Audio | `LARP_AUDIO_DECODE_THREAD=1` moves decoding and convolution to workers. `LARP_SOUND_THREADS=1` requests Windows Pro Audio scheduling for eligible threads. Reverb is enabled by default. Use `LARP_DSP_REVERB=0` to compare dry audio. |
| Storage | `LARP_DSTORAGE_WORKER_HANDLES=1` gives parallel reads separate handles on suitable storage. `LARP_DSTORAGE_STORE_ZLIB=1` caches additional decompressed results, trading disk space for less repeated work. |

### Comparing reports

For two comparable runs, keep the adapter, settings, route and cache state the same and vary only one option. Record whether each run started with a warm cache. Use the same inclusive draw range for both logs. For example, from a source checkout run `python tools/neo_perf_report.py --draws 6000 --max-draws 8999 first.log second.log`. Pick a range with enough samples in both reports. A draw count alone cannot establish that the workloads were identical.

## Troubleshooting and private diagnostics

1. Record the build from `BUILD.txt`, the adapter and driver, the profile and the exact option you changed. Compare one change at a time. Note whether the cache was cold or warm.
2. Check `logs\play.log` and the matching `logs\crash-*.txt` if present. A `.partial` file can be incomplete. Use the text report from the same run.
3. For a device loss, add `LARP_D3D12_DRED=1` to `bin\neo-switches.txt` before restarting. Check for the startup message confirming breadcrumbs and page faults. Add `LARP_D3D12_DRED_NUMERIC=1` to omit object names from the device-removal section. A list number indicates a possible match and cannot establish the cause by itself.
4. For irregular pacing, try `LARP_FRAME_INTERVALS=1` for CPU-side frame and presentation intervals or `LARP_CARD_TIMES=1` for GPU timing summaries. Presentation timestamps do not measure monitor scanout. Remove diagnostic overrides before measuring normal performance.

For advanced diagnostics, `LARP_D3D12_DEBUG=1` requests the Direct3D debug layer where available. Adding `LARP_D3D12_GBV=1` requests GPU-based validation and can greatly increase preparation time. `LARP_OPT_RECORD_PRIORITY=ab` alternates recording-thread priorities for comparison. Compare complete pairs of measurement windows.

**Review before sharing.** The launcher can create a ZIP locally and open an issue page. You choose what to share. Check the archive, logs and screenshots for personal paths, account names, identifiers and unrelated details. Numeric diagnostics affect only part of the report. Keep memory dumps private.
