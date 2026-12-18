# Performance audit - the 2026-12-18 17:03 session

Log: 2 022 lines, 310 s, exit 0x00000000, no TDR, 0 missing imports. `LARP_CARD_TIMES` was on, so
this is the most instrumented session captured and the first with a `submit preparing breakdown`.

## 1. The headline: frame generation died at 17:06:24 and never came back

`larp_gpu::slfg`, presents per window with the generated-frame rate:

    17:06:13  tagged 161/161   2.00 frames per present
    17:06:19  tagged  83/83    1.98
    17:06:24  tagged  73/73    0.00   TROUBLE: nothing generated on tagged frames
    ...       every window to 17:08:06, 0.00

The input tags stayed perfect (101/101 tagged, 0 without inputs, 0 without camera, status 0x0), so
our side kept feeding Streamline correctly - DLSS-G stopped producing. The first `0.00` window lands
in the same second as the first over-budget line:

    17:06:13  card in use 13 780 MB / budget 14 330 MB   headroom   550 MB     FG 2.00
    17:06:19  card in use 14 322 MB / budget 14 055 MB   OVER by  267 MB       FG 1.98
    17:06:24  card in use 14 390 MB / budget 14 055 MB   OVER by  335 MB       FG 0.00  <-- died here
    17:07:xx  card in use 14 742 MB / budget 14 055 MB   OVER by  687 MB       FG 0.00

Windows pulled our budget from 28 352 MB to 14 050 MB across the run (23 budget-advisor lines), while
use climbed 3.7 GB -> 14.7 GB. Streamline's own first warning is also at 17:06:19
(`dlfgPresent.cpp:1323 Frame rate over 100.00ms, reseting frame timer`).

So the reported 21.3 fps is **the session without frame generation for its last third**, and the
menu-to-play numbers were taken with FG alive. They are not comparable.

## 2. Root cause: LARP_KEPT_MIPS_MB=8192, my change, and it is now reverted

`kept_limit()` in `src/gpu/mips_win.cpp:1055`:

    u64 kept_limit(std::optional<u64> target, std::optional<u64> cap) noexcept {
      if (cap) return *cap;                                        // replaces, does not cap
      if (target) return std::clamp(*target / 24, 128<<20, 512<<20);
      return 0;
    }

and `neo::card::kept_limit` in `src/gpu/neo_card.cpp:137`:

    if (explicit_limit || used <= target || limit == 0 || !trim_on()) return limit;

An explicit value therefore does two things at once: it **discards** the budget-derived ceiling
(budget/24 clamped to 128-512 MB) and it **disables** the over-target emergency trim that keeps
nothing when the card is over. 8192 MB is 16x the ceiling upstream picked on purpose.

My reasoning in the previous session was backwards: under WDDM the budget is not ours to fill, and
filling it is what makes Windows lower it. Fixed in `bin/neo-switches.txt` (now commented out with
the measurement attached); backup `neo-switches.vram-bug-20261219-0419.bak`.

## 3. The measured pipeline, with the diagnostics subtracted

Play windows only (>= 3 000 draws/frame), 29 windows. Note every figure here still carries
CARD_TIMES + DEVICE_MEMORY_TRACE + DRED + RR_DIAG + UI_TEX_DIAG, all now off:

    fps 21.3 median   frame 46.8 ms   draws 9 216/frame   card 78% busy
    layer preparing  9.8 ms  (1.13 us per draw, 20.7% of the frame)
    copies 0.3 ms / 0.3 MB     on the GPU 0.0 ms     copying back 0.1 ms
    everything else 36.1 ms - the title's own record + submit + waits

`submit preparing breakdown`, ms/frame median over 55 windows - the layer's named stages:

    small_heap_send  3.87      preludes 0.68     tex_send 0.56     steps 0.35
    card_before 0.07  ask_once 0.05  flush 0.01  snapshots 0.01    sum 5.58

`small_heap_send` alone is 69% of the named stages and it walks ~6 000 copies per frame:

    heap copies/frame 5 759 of 35.8 MB = 5 813 bytes each
    buffer objects 90, taken buffers 43, pieces 25; 24.2 lists, 24.0 fence signals
    compute scatter 5 697 heap ranges in 8.9 lists
    1 600 distinct pipeline "kinds" per frame on the graphics queue

`ExecuteCommandLists` 13 ms/frame over 9 calls, longest 17-24 ms (never the 60-200 ms of the
loading hitches, so the driver is not blocking us in play).

## 4. The copy count is not coming down, and one code path cannot merge

`heapfeed_win.cpp:240`:

    const u32 gap_limit = perf_flags::copy_coalesce_gap();
    const u32 effective_gap = (most == ~usize{0}) ? gap_limit : 0u;

`feed_copies` is called with `kFeedMost = 4096` (`host_sends.h:144`), so every drain by the
`larp-copy-feed` thread runs with `effective_gap = 0` and can only join copies that already touch.
Merging also needs a group of **>= 3** members (`member_count >= 3` gates both `any_merged` and the
piece cut), so touching pairs are left alone. `LARP_OPT_COPY_FEEDER` defaults on and is not in the
switches file, so nothing had ever tested it off.

What the log shows on the *post-decision* copy list (`lie()` runs on the merged output):

    23.6 sends of 5 994 copies per frame; 102 starting exactly at the previous reach,
    1 053 within 64 bytes behind it (~35 bytes between), median 36.6 KB of gap per frame

6 000 queued leaving as 6 000 sent means merging is not happening on either path. Two candidate
causes - the feeder's `gap = 0` and the >= 3 rule - and one leg each. I have read the code for both
and measured the absence of merging; I have **not** proven which dominates, which is what
`feeder_off.txt` and `feeder_off_gap0.txt` settle. Worth 1.5 ms/frame of CPU and ~24 000 fewer
driver copy calls a second if it lands.

## 5. Weather animating too fast: nothing in the log, one live suspect

No wind, weather or timestep line exists in this format - the title's weather is not hooked by the
layer (`include/larp/hle/rainrange.h` is the only weather-adjacent code, and it only pins the rain
height range across the tick/render race). So the log cannot show it directly.

The one mechanism we own that could produce it is `LARP_REFLEX_SLEEP=1`: the update thread sleeps
before each game tick for as long as the driver asks (`reflex.cpp`), averaging 0.0-12.9 ms a tick
this session with peaks of 35-38 ms. If the weather and vegetation read frame delta rather than a
fixed step, stretching the gap between ticks animates them faster than the world. `tree_tessellation_enabled` is still pinned off, so that is not it again.

Until proven otherwise I am reading "extreme winds" as a symptom of the frame pacing this session
had: FG dying mid-run, 46 ms frames, 2.9 s 99.9th-percentile stalls and Reflex sleeping up to 38 ms
before a tick. Re-run clean and say whether the weather still looks wrong.

## 6. Legs to run, in order

| leg | what it decides |
|---|---|
| `clean_baseline` | t15 with the diagnostics off and no mip override. Nothing else is comparable until this exists. Watch that FG survives the whole run. |
| `feeder_off` | does the copy feeder's `gap = 0` drain cost us the merge? needs CARD_TIMES on to read |
| `feeder_off_gap0` | what the coalescing pass costs when it cannot merge anyway |
| `reflex_sleep_off` | the pre-tick sleep's share of frame time, and how the weather looks |

Order matters: the three diagnostics legs above already set `LARP_CARD_TIMES=1` themselves.
