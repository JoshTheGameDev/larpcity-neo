# Neo benchmark reports

[neo_bench.py](neo_bench.py) turns existing logs into a local HTML report with a timeline, the five largest host gaps over 100 ms, pipeline preparation, hardware samples and CSV exports. It uses Python 3.10 or newer and the standard library. It makes no network requests and starts no workload.

## Review a session

From the repository root in PowerShell, use a new output directory each time.

```powershell
python -I -B tools/neo_bench.py --log logs/play.log --out results/session
```

Open `results/session/report.html`. For split streams, add `--log logs/play.log.err` from the same session. If only the second stream contains timing records, you can pass it alone. A report without `--out` prints a terminal summary.

The default session filter selects host windows with at least 1,500 draws per frame, including any ongoing pipeline work. Set `--min-draws 0` to include lighter host windows or use `--min-draws 5500 --max-draws 7499` to study a specific range. Draw counts are a rough workload indicator. Match the scene and settings before drawing conclusions.

## Compare repeatable routes

The optional [LarpBench](https://github.com/NaoNerfaMeuQ/LarpBench) input is its text report. Keep the matching hardware CSV beside it with the same base name. The report uses local time while Neo writes UTC. Supply the recording machine's UTC offset on the capture date, for example `--utc-offset=-03:00`. Omitting the offset uses the analysis machine's local time zone.

```powershell
python -I -B tools/neo_bench.py --report A/bench-20260110-110000.txt --log A/play.log --utc-offset=+05:30 --out results/A
python -I -B tools/neo_bench.py --report B/bench-20260110-130000.txt --log B/play.log --utc-offset=+05:30 --baseline results/A/summary.json --out results/B
```

- Use identical routes, speed, time, weather and repeats. Keep cache state, driver, profile, resolution, upscaling, frame generation and power settings consistent except for the variable under test. The tool cannot verify route contents or every setting.
- Aim for at least three repeats per route. The report gives each repeat's window mean equal weight and shows the range across repeats. A range above 5% of the mean triggers a warning. A single pass provides no estimate of variation.
- For older reports without a settings line, use `--route-settings 100,1,12,1` **only** if the recorded speed percent, repeats, hour and weather match those values. Unknown settings disable comparison.
- Route mode includes complete windows only, with a one-second entry margin for rounded local timestamps. It skips draw filtering. Comparison requires complete reports, matching route order, repeats and rate sources, at least three windows and at least 75% time coverage per segment and source. Duration tolerance is the greater of two seconds or 5% of baseline duration.

## Measure preparation CPU use

On Windows, [measure-neo-load.ps1](measure-neo-load.ps1) can sample an active session. Use English performance counter names and capture the phase of interest. Keep other compilation jobs idle during comparisons.

```powershell
.\tools\measure-neo-load.ps1 -OutputCsv .\load.csv -Samples 3600
python -I -B tools/neo_bench.py --log logs/play.log --load load.csv --out results/sampled
```

The reporter also accepts a `neo-sample.ps1` CSV with UTC timestamps. It averages process and total system CPU over samples inside each interval. Check sample counts and available RAM alongside warmup time, shader cache hits and misses, new pipelines and time held before rendering. Worker occupancy divides worker time by elapsed time and configured warmup workers. A worker can wait inside a driver call. CPU use requires separate measurements.

## Investigate a frame gap

Start with the largest host gaps in the report, then inspect the matching log timestamps. The detailed counters below are in the log. Capture both runs with the same instrumentation, since timing queries and verbose output can change the workload.

| Observation | What to measure next |
| --- | --- |
| A draw waited on a pipeline | Match the wait number with its creation counters. Compare `wait_blob_lookup_us`, `wait_blob_driver_us` and `wait_compile_driver_us`. A cache hit can still take time in the driver. Test preparation of frequently reused pipelines separately from storage throughput. |
| GPU memory exceeds the sampled budget | Check several windows around the gap for changes in residency, uploads and system RAM. Test a smaller working set while holding the route and output settings fixed. |
| CPU texture conversion overlaps a stall | Compare the default with `LARP_NEO_DETILE_BANDS=1`. Look for changes in both preparation time and frame gaps. CPU helpers may compete with audio, decompression or pipeline workers. |
| Queue work is short but presentation is late | Use `LARP_CARD_TIMES=full` to inspect gaps. Use `passes` for a more detailed capture. A busy queue can overlap another queue's idle interval. |

### Read the GPU gaps line

The total between lists is split into four categories in milliseconds per frame. The line stays visible even when the busiest 40 entries contain no gaps.

- **Same submission** covers time between lists submitted together.
- **Not yet sent** covers the part before the next submission. Check CPU recording, resource preparation and submission timing.
- **Sent but not begun** covers time after submission. Check dependencies, fence waits and scheduling.
- **Send time unknown** covers gaps without a usable send timestamp.

Compare one queue at a time. Adding the four categories to their total double-counts the interval. Graphics and compute can overlap, so their sum cannot estimate frame time. Start with the default queue routing. If a logical queue spans physical engines, verify timestamp clocks before interpreting differences.

## Interpret the results

- Host FPS, frame-generation presents per second and pictures shown per second are separate metrics. Frame-generation records have no draw filter. The chart uses capture order and omits unselected time.
- A window typically spans about five seconds. The mean weights windows equally. P99 is the median of per-window 99th percentiles. The logs cannot reconstruct per-frame 1% lows or exact hitch counts.
- An amber bar marks a window containing a gap over 100 ms. Compare its longest pipeline wait with the gap and check memory against the budget sampled at that window's end. Coincidence alone does not prove the cause.
- `summary.json` contains the full analysis. `segments.csv`, `groups.csv` and `windows.csv` show individual runs, grouped results and the timeline. Missing measurements stay blank in CSV. Review hardware details, timestamps and route names before sharing reports.
