# Frame generation audit & the overlay's input — 2026-12-18 late session

Log read: `audit-results/t15-custom-play/play.log` (session 2026-12-18 10:48–11:03, 925 s,
exit `0x00000000`, no TDR, `0 missing` imports). Fork build `cpp-404fff7`, deployed binary
now `27ef8bbd…` (`neo-t15-20-ge9ee794`).

## 1. First: this run's headline number is not comparable to t14's

| | t14 gameplay | this run, long steady stretch | this run, real gameplay |
|---|---|---|---|
| draws/frame (median) | 10,637 | **959** | 7,393 |
| frame ms (median) | 48.0 | 16.7 | 31.8 |
| GPU busy | 73% of frame | 18% | 71% of frame |
| CPU + wait | 13.2 ms | — | 8.7 ms |

The 9.5-minute stretch at *exactly* 959 draws/frame, card 18–20% busy, frame times identical to
0.1 ms across ~120 windows, is a static or near-static scene — not free-roaming play. It cannot be
compared against t14's 10,618-draw sessions.

Taking only windows with ≥3,000 draws/frame (real gameplay) in both runs: **48.0 ms → 31.8 ms
frame time, 13.2 → 8.7 ms of CPU-and-wait per frame.** That is the genuine, apples-to-apples gain,
and the residual (title CPU submit/record) is still ~89% of the queue-idle estimate, so it remains
the bottleneck. The GPU is never above ~83% at these draw counts.

Do not quote "20.9 → 60.0 fps" from these two logs. Quote the ≥3,000-draw comparison, or re-run a
matched route with the overlay gate on.

## 2. The character flicker with FG on

`jitter=[-0.0,-0.0]` on the first tagged frame is only the once-logged first frame, and the
`sanitizeResourceExtent … (0 x 0)` warning comes from our own *untag* path (null resource, empty
extent, sent when FG stands aside) — Streamline resets it to the full backbuffer and behaves
correctly. Neither is the cause. Spelling the extent out was tried, broke `slfg_test.cpp:816`, and
was reverted: it only removes a cosmetic warning on the menu/load path.

What the log can and cannot tell us:

* Depth, motion vectors, camera, `depth_inverted=1`, `mvec_scale` are all present and finite — the
  mandatory inputs are there.
* `hudless=true ui=true` on the very first tagged frame, so FG is *not* running blind at start-up.
* **Nothing afterwards.** `slfg::line()` — the function that reports per-window tagged/untagged,
  camera-missing and frames-shown counts — was ported and declared but never called by anything,
  upstream included, and was `debug()` besides. So every 5-second window of the whole session is
  silent on whether FG kept its optional inputs. That is exactly the period in which the flicker
  appears.

Two mechanisms remain, and the new counters separate them:

1. **A frame reaches present without its depth/MV pair.** `before_present` then sends the untag
   list while `state.on` is still true — a generated frame inferred from the *previous* frame's
   data with no new inputs. Flicker that comes and goes matches this.
2. **The hudless colour or the interface buffer goes missing while FG stays on.** NVIDIA's DLSS-G
   checklist §5.0 calls providing both "critical" for image quality; without them the generated
   frame interpolates HUD and text together with the scene. Flicker on the character specifically
   matches this better.

`LARP_SLFG_LINE=1` now prints every report, and the line counts hudless-tagged and
interface-tagged presents separately and says `TROUBLE: …` at info level by itself when a tagged
window looks wrong. One run with FG on and the flicker provoked answers which mechanism it is.
Note §2's cause is *not* fixed yet — this makes it measurable.

Also open: the fork holds FG inputs in a ring where the reference had one slot. `kSubmittedCap = 4`
(include/larp/gpu/dlssfg.h:465), and `streamline_frame` takes `submitted.front()` and `pop_front()`
— oldest first, a FIFO that pairs dispatch N with present N. That is right while the title renders
every dispatch it makes; it goes wrong the moment a dispatch is recorded and never presented, or a
present happens with no dispatch, because then every later present is handed a frame that is one or
more frames behind — depth and motion vectors from frame N painted onto the backbuffer of frame
N+k, which is precisely a flickering character in the generated frames. Making the ring hand out
`back()` instead is the one-line change, but it is wrong to take on faith: with a real backlog the
newest entry is the one whose GPU work has not finished, so the swap could trade flicker for a
resource-use-after-present. Read it once the counters say whether the bad windows are the ones with
untagged presents (mechanism 1 above) or ones where every frame was tagged.

## 3. The overlay gate

`larp/core/overlay_gate.h` + `src/core/overlay_gate{,_win}.cpp`: Kerosene (via ViceHook, loaded
into this process) takes the foreground window without the title knowing. The gate samples once per
input poll and once per present, and while an overlay window has the screen it rests the title's
keys, pads and mouse — the same path the layer's own settings menu uses — and stands frame
generation aside. Input and FG both return when the overlay closes. The windows are asked at most
every `kAskUs` = 8 ms, the window must be seen `kSeenRun` = 2 times running before the hold starts
(so roughly 16 ms to engage), and the hold then runs on for `kHoldUs` = 30 ms past the last
sighting so a menu that blinks for one sample cannot hand the input back mid-page. A window
belonging to another process is never treated as the overlay.

That 30 ms is the thing to look at first if the gate seems not to work: if Kerosene's window is
seen on one sample and missed on the next, the hold keeps restarting and never satisfies the two
sightings. `LARP_OVERLAY_DIAG=1` shows the front window being found while `overlay_gate::held()`
never says held - in that case raise `LARP_OVERLAY_HOLD_MS` to 100-200 so one missed sample cannot
break the run.

Rule and timing are portable and covered by 8 unit tests; only the window probe is Win32.
`LARP_OVERLAY_GATE` / `LARP_OVERLAY_FG` default to on; `LARP_OVERLAY_DIAG=1` logs what was in front
so an unmatched class is still visible.

The session log predates this code (its `larp.exe` has no `overlay_gate` string), so the gate has
**never been exercised live**. That is the first thing to check next run: look for
`larp::overlay_gate` lines when opening the menu.

## 4. Switches file

`bin/neo-switches.txt` rewritten into 13 sorted sections: 54 active, 26 documented commented,
0 unparseable lines (checked against the launcher's own parser, which truncates at `#`). Backup:
`neo-switches.presort-20261218.txt`.

Newly active, all cheap and all aimed at "the log could not tell us":
`LARP_PERF_LOG=1` (CPU-side frame percentiles, 1% lows, busiest threads, DirectStorage queue times
— none of which was in the log before), `LARP_SLFG_LINE=1`, `LARP_MINIDUMP=1`,
`LARP_OVERLAY_DIAG=1`. Commented with what each answers: `LARP_CARD_TIMES`,
`LARP_DEVICE_MEMORY_TRACE`, `LARP_D3D12_DRED`, `LARP_RR_DIAG`, `LARP_UI_TEX_DIAG`,
`LARP_PERF_OVERLAY`, `LARP_COPY_SAME`, `LARP_OPT_DSP_FMA`, `LARP_DSTORAGE_ZERO_READ_REPORT`.
`LARP_KEPT_MIPS_MB` carries a note to try 4096/8192: play peaked at 15.4 GB of a 31.4 GB budget.

## 5. Still open

* `larp_gpu::regions` aliasing errors — unfixed by t15; bisect ladder is in §13 of the switches file.
* Process private commit 11,972 → 33,866 MB in one session; `LARP_DEVICE_MEMORY_TRACE` for that.
* 1,245,184 title view slots clamped to null — possible black-texture source, `LARP_UI_TEX_DIAG`.
* 12 pre-existing `refdiff_*` failures (fork vs reference divergence), unchanged by this work.
* The golden `gpu_host_meter_golden.txt` grew the 420 new `FgLine` report calls (420 added, none
  removed).
