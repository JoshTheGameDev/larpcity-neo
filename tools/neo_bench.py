#!/usr/bin/env python3
"""Offline Neo and LarpBench analysis. Python 3.10+, standard library only."""
from __future__ import annotations

import argparse
from bisect import bisect_left, bisect_right
import csv
import html
import json
import math
import re
import statistics as stats
from collections import defaultdict
from datetime import datetime, timedelta, timezone
from pathlib import Path

UTC = timezone.utc
STAMP = re.compile(r"^(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?Z)\s")
SEGMENT = re.compile(r"^=== Segment (\d+)/(\d+) \((.*?)\).*?(\d\d:\d\d:\d\d) -> (\d\d:\d\d:\d\d)")
FRAME = re.compile(r"([\d.]+) fps, ([\d.]+) ms/frame")
FG = re.compile(r"frame generation: ([\d.]+) presents a second, ([\d.]+) pictures shown; between presents longest ([\d.]+) ms")
PRESENT = re.compile(r"times between presents over (\d+) frames: .*?99th ([\d.]+), longest ([\d.]+)")
DRAWS = re.compile(r"(\d+) draws/frame")
ANSI = re.compile(r"\x1b\[[0-9;]*m")
MIB = 1024 ** 2


def timestamp(s):
    dt = datetime.fromisoformat(s.strip().replace("Z", "+00:00"))
    if dt.tzinfo is None:
        raise ValueError("UTC timestamps need a Z or explicit UTC offset")
    return dt.astimezone(UTC)


def utc(dt):
    return dt.isoformat().replace("+00:00", "Z")


def number(s):
    if s is None or s == "":
        return None
    x = float(s)
    if not math.isfinite(x):
        raise ValueError("Non-finite measurement")
    return x


def find(line, pattern):
    m = re.search(pattern, line)
    return number(m[1]) if m else None


def reduce_values(rows, key, fn=stats.median):
    values = [row[key] for row in rows if row.get(key) is not None]
    return round(fn(values), 3) if values else None


def report_segments(path, offset):
    text = path.read_text(encoding="utf-8-sig")
    header = re.search(r"^LarpBench (\d{8}-\d{6}) \((complete|partial)\)", text, re.M)
    stamp = header[1] if header else path.stem.removeprefix("bench-")
    start = datetime.strptime(stamp, "%Y%m%d-%H%M%S")
    zone = None
    if offset:
        if offset == "Z":
            offset = "+00:00"
        zone = datetime.strptime(offset, "%z").tzinfo
    settings = re.search(r"^Settings:\s*route speed (\d+)%, repeats (\d+), time of day (\d+), weather (\d+)", text, re.M)
    opts = dict(zip(("speed_pct", "repeats", "hour", "weather"), map(int, settings.groups()))) if settings else {}
    segments = []
    previous = start
    for line in text.splitlines():
        m = SEGMENT.match(line)
        if not m:
            if line.startswith("=== Segment"):
                raise ValueError("Unrecognized segment in report")
            continue
        n, total, name, left, right = m.groups()
        if int(n) != len(segments) + 1 or int(n) > int(total) or (segments and int(total) != segments[0]["of"]):
            raise ValueError("Inconsistent segment order or count")
        def local_clock(value, after):
            clock = datetime.strptime(value, "%H:%M:%S").time()
            dt = datetime.combine(after.date(), clock)
            if dt < after:
                if (after - dt) < timedelta(hours=12):
                    raise ValueError("Report times overlap or go backwards")
                dt += timedelta(days=1)
            return dt
        a = local_clock(left, previous)
        b = local_clock(right, a)
        previous = b
        # Without an explicit offset use the historical local offset for each boundary.
        a, b = (d.replace(tzinfo=zone).astimezone(UTC) for d in (a, b))
        if b <= a or (segments and a < segments[-1]["end"]):
            raise ValueError("Invalid segment duration or UTC offset")
        route = re.sub(r" run \d+/\d+$", "", name)
        segments.append(dict(n=int(n), of=int(total), route=route, name=name, start=a, end=b))
    if not segments:
        raise ValueError("No LarpBench segments found")
    complete = bool(header and header[2] == "complete" and len(segments) == segments[0]["of"])
    return segments, opts, complete


def parse_logs(paths):
    """Merge split stdout/stderr logs chronologically. Never attach metrics across distant windows."""
    events = set()
    meta, builds = {}, set()
    queued = None
    for path in paths:
        with path.open("rb") as raw_file:
            encoding = "utf-16" if raw_file.read(2) in (b"\xff\xfe", b"\xfe\xff") else "utf-8-sig"
        with path.open(encoding=encoding, errors="replace") as f:
            for raw in f:
                line = ANSI.sub("", raw).strip()
                m = STAMP.match(line)
                if m:
                    line = line[m.end():].lstrip()
                    if any(t in line for t in (" fps,", "times between presents", "presents a second",
                                               "card memory, the system", "pipeline warmup", "workers_making_s",
                                               "creations in earlier runs are queued", "every queued one is made",
                                               "render phases are built", "host pipeline workers: started",
                                               "waited for its pipeline in play", "DLSS: feature made")):
                        events.add((timestamp(m[1]), line))
                if m := re.match(r"larp build ([\w.-]+)(?: \(([0-9a-f]+)\))?", line):
                    builds.add(m[0])
                    meta["build"] = m[0].removeprefix("larp build ")
                if m := re.match(r"card\s+([^,]+?) \((?:NVIDIA|AMD|Intel)\)", line, re.I):
                    meta["adapter"] = m[1][:90]
                if m := re.match(r"processor\s+([^,]+),", line):
                    meta["cpu"] = m[1][:90]
                if m := re.match(r"console\s+(.+)", line):
                    meta["profile"] = m[1][:30]
                if m := re.search(r"driver (\d+(?:\.\d+){2,})", line):
                    meta["driver"] = m[1]
    if len(builds) > 1:
        raise ValueError("Multiple builds in log inputs. Supply only files from one session")
    frames, phases, waits = [], {}, {}
    meters, memory = {}, {}
    for time, line in sorted(events):
        fields = dict(re.findall(r"\b(\w+)=([\d.]+)", line))
        if "host pipeline workers: started" in line:
            meta.update({k: int(fields[k]) for k in ("logical", "workers", "while_held") if k in fields})
        if "DLSS: feature made" in line and (m := re.search(r"render=(\d+x\d+) output=(\d+x\d+)", line)):
            meta.update(render=m[1], output=m[2])
        if "pipeline warmup" in line and "complete=true" in line and "elapsed_ms" in fields:
            elapsed = int(fields["elapsed_ms"])
            if "warmup" in phases and abs((time - phases["warmup"]["end"]).total_seconds()) > 1:
                raise ValueError("More than one pipeline warmup. Split the sessions first")
            phase = phases.setdefault("warmup", dict(end=time, seconds=elapsed / 1000))
            phase.update({k: int(fields[k]) for k in ("shader_hits", "shader_misses", "cached_psos", "new_psos", "deferred") if k in fields})
        if "creations in earlier runs are queued" in line:
            queued = time
        if "every queued one is made" in line and "created_without_blob" in fields and queued is not None:
            if "warmup" not in phases:
                phases["warmup"] = dict(end=time, seconds=round((time - queued).total_seconds(), 3),
                                        estimated=True, new_psos=int(fields["created_without_blob"]))
            elif abs((time - phases["warmup"]["end"]).total_seconds()) > 1:
                raise ValueError("Multiple sessions in logs. Choose matching files")
        if "workers_making_s" in fields and "warmup" in phases and abs((time - phases["warmup"]["end"]).total_seconds()) < 1:
            for key in ("hits", "misses"):
                if "shader_cache_" + key in fields:
                    phases["warmup"]["shader_" + key] = int(fields["shader_cache_" + key])
            phases["warmup"]["worker_seconds"] = number(fields["workers_making_s"])
        if "render phases are built" in line and "ms" in fields:
            phases["render_hold"] = dict(end=time, seconds=int(fields["ms"]) / 1000,
                                         queued=int(fields.get("queued_at_its_start", 0)))
        if "waited for its pipeline in play" in line:
            # The extra creation details can share the event's timestamp.
            if "ms" in fields:
                waits[time] = max(waits.get(time, 0), number(fields["ms"]))
        if m := PRESENT.search(line):
            meters[time] = dict(frames=int(m[1]), p99_ms=number(m[2]), worst_ms=number(m[3]))
        elif m := re.search(r"card's own in use (\d+) MB of a budget of (\d+) MB", line):
            memory[time] = dict(vram_mb=int(m[1]), budget_mb=int(m[2]))
        elif m := FRAME.search(line):
            draws = DRAWS.search(line)
            frames.append(dict(time=time, source="host", fps=number(m[1]), ms=number(m[2]),
                               draws=int(draws[1]) if draws else None, busy=find(line, r"card about (\d+)% busy"),
                               compiling=find(line, r"\((\d+) being made\)"), prep_ms=find(line, r"([\d.]+) ms preparing")))
        elif m := FG.search(line):
            frames.append(dict(time=time, source="fg", fps=number(m[1]), pictures=number(m[2]), worst_ms=number(m[3])))
    if not frames:
        raise ValueError("No timestamped Neo FPS or frame-generation records found")
    previous = {}
    wait_times = sorted(waits)
    before, after = sorted(meters), sorted(memory)
    for row in frames:
        t, key = row["time"], row["source"]
        if t == previous.get(key):
            raise ValueError("Conflicting frame records at the same time. Check log inputs")
        if key == "host":
            i, j = bisect_right(before, t) - 1, bisect_left(after, t)
            if i >= 0 and (t - before[i]).total_seconds() <= 1 and before[i] in meters:
                row.update(meters.pop(before[i]))
            if j < len(after) and (after[j] - t).total_seconds() <= 1 and after[j] in memory:
                row.update(memory.pop(after[j]))
        # A timestamp marks the end of a window. Use the meter duration where available.
        duration = row.get("frames", 0) * row.get("ms", 0) / 1000
        if not duration:
            duration = (t - previous[key]).total_seconds() if key in previous else 5
            if duration > 7.5:
                duration = 5
        row["start"] = t - timedelta(seconds=duration)
        if key == "host":
            # Do not count the same wait twice if rounded frame times overlap.
            start = max(row["start"], previous.get(key, row["start"]))
            matched = wait_times[bisect_right(wait_times, start):bisect_right(wait_times, t)]
            row["pipeline_waits"] = len(matched)
            row["max_wait_ms"] = max((waits[w] for w in matched), default=None)
            if row.get("budget_mb"):
                row["over_budget_mb"] = max(0, row["vram_mb"] - row["budget_mb"])
        previous[key] = t
    return meta, frames, phases


def load_samples(path):
    if not path:
        return []
    samples, pids = {}, set()
    with path.open(encoding="utf-8-sig", newline="") as f:
        reader = csv.DictReader(f)
        columns = set(reader.fieldnames or [])
        native = {"timestamp_utc", "process_cpu_pct", "system_cpu_pct"} <= columns
        if not native and not {"utc", "neo_pct", "total_pct"} <= columns:
            raise ValueError("Expected neo-sample or measure-neo-load CSV")
        for r in reader:
            if not native and r.get("neo_instances") not in (None, "1"):
                continue
            pid = r.get("pid" if native else "neo_pid")
            if pid:
                pids.add(pid)
            time = timestamp(r["timestamp_utc" if native else "utc"])
            if time in samples:
                raise ValueError("Duplicate CPU sample timestamp")
            cpu = number(r["process_cpu_pct" if native else "neo_pct"])
            system = number(r["system_cpu_pct" if native else "total_pct"])
            if any(v is not None and not 0 <= v <= 100 for v in (cpu, system)):
                raise ValueError("CPU percentages must be between 0 and 100")
            ram = number(r.get("available_ram_bytes" if native else "available_mb"))
            commit = number(r.get("commit_headroom_bytes"))
            if not native and r.get("commit_limit_bytes") and r.get("committed_bytes"):
                commit = number(r["commit_limit_bytes"]) - number(r["committed_bytes"])
            samples[time] = dict(time=time, process=cpu, system=system,
                                 ram=ram / MIB if native and ram is not None else ram,
                                 commit=commit / MIB if commit is not None else None)
    if len(pids) > 1:
        raise ValueError("Multiple process IDs in CPU samples. Supply one session")
    return list(samples.values())


def hardware(path, segments):
    data = defaultdict(list)
    if path and path.is_file():
        with path.open(encoding="utf-8-sig", newline="") as f:
            reader = csv.DictReader(f)
            keys = ("vram_mb", "budget_mb", "temp_c", "clock_mhz", "power_w", "load_pct")
            if not {"segment", "t_s", *keys} <= set(reader.fieldnames or []):
                raise ValueError("Unexpected LarpBench hardware CSV header")
            for row in reader:
                n = int(row["segment"])
                if not 1 <= n <= len(segments):
                    raise ValueError("Hardware CSV and report segments disagree")
                elapsed = number(row["t_s"])
                length = (segments[n-1]["end"] - segments[n-1]["start"]).total_seconds()
                if elapsed is None or not 0 <= elapsed <= length + 2:
                    raise ValueError("Hardware sample falls outside its route")
                raw = {k: number(row[k]) for k in keys}
                # The recorder initializes unsupported device measurements to zero.
                if not any(raw[k] for k in keys[2:]):
                    raw.update(dict.fromkeys(keys[2:]))
                if not raw["budget_mb"]:
                    raw.update(vram_mb=None, budget_mb=None)
                data[n].append(raw)
    return data


def cpu_stats(rows):
    return dict(samples=len(rows), process_cpu_pct=reduce_values(rows, "process", stats.mean),
                system_cpu_pct=reduce_values(rows, "system", stats.mean),
                available_min_mib=reduce_values(rows, "ram", min), commit_min_mib=reduce_values(rows, "commit", min))


def phase_stats(meta, phases, samples):
    result = {}
    for name, fields in phases.items():
        end = fields["end"]
        start = end - timedelta(seconds=fields["seconds"])
        record = dict(fields, start=utc(start), end=utc(end),
                      **cpu_stats([s for s in samples if start <= s["time"] < end]))
        if name == "warmup" and fields["seconds"] and "worker_seconds" in fields:
            active = fields["worker_seconds"] / fields["seconds"]
            record["mean_workers"] = round(active, 3)
            if meta.get("while_held"):
                record["worker_occupancy_pct"] = round(100 * active / meta["while_held"], 2)
        result[name] = record
    return result


def summarize(rows):
    peaks = [x["worst_ms"] for x in rows if x.get("worst_ms") is not None]
    pending = [x["compiling"] for x in rows if x.get("compiling") is not None]
    return dict(windows=len(rows), rate_mean=reduce_values(rows, "fps", stats.mean),
                rate_median=reduce_values(rows, "fps"), rate_min=reduce_values(rows, "fps", min),
                pictures_mean=reduce_values(rows, "pictures", stats.mean),
                frame_ms_median=reduce_values(rows, "ms"), draws_median=reduce_values(rows, "draws"),
                busy_pct_median=reduce_values(rows, "busy"), prep_ms_median=reduce_values(rows, "prep_ms"),
                pending_windows=sum(v > 0 for v in pending) if pending else None,
                p99_window_median_ms=reduce_values(rows, "p99_ms"), worst_present_ms=max(peaks, default=None),
                pacing_windows=len(peaks), over_100ms=sum(x > 100 for x in peaks) if peaks else None,
                over_250ms=sum(x > 250 for x in peaks) if peaks else None,
                max_wait_ms=reduce_values(rows, "max_wait_ms", max),
                over_budget_peak_mb=reduce_values(rows, "over_budget_mb", max),
                vram_peak_mb=reduce_values(rows, "vram_mb", max), budget_min_mb=reduce_values(rows, "budget_mb", min))


def covered_seconds(rows):
    """Union of window intervals. Rounding can make successive duration estimates overlap."""
    end = None
    seconds = 0.0
    for row in sorted(rows, key=lambda r: r["start"]):
        start = row["start"] if end is None else max(row["start"], end)
        seconds += max(0, (row["time"] - start).total_seconds())
        end = max(start, row["time"])
    return seconds


def analyze(paths, report=None, offset=None, load=None, min_draws=1500, max_draws=None, legacy=None):
    meta, frames, phases = parse_logs(paths)
    samples = load_samples(load)
    warnings, segments, settings = [], [], {}
    complete = True
    if report:
        segments, settings, complete = report_segments(report, offset)
        if not offset:
            warnings.append("Times use the analysis PC's local zone. Set --utc-offset for a remote capture.")
        if legacy:
            if settings and legacy != settings:
                raise ValueError("Settings differ from the report")
            if not settings:
                settings = legacy
                warnings.append("Using manually supplied route settings. Verify them before comparison.")
        if not settings:
            warnings.append("Route settings unavailable. Cross-run comparison is disabled.")
        if not complete:
            warnings.append("Partial or unconfirmed report. Missing routes are not scored.")
    else:
        settings = dict(min_draws=min_draws, max_draws=max_draws)
    gpu = hardware(report.with_suffix(".csv") if report else None, segments)
    if phases.get("warmup", {}).get("estimated"):
        warnings.append("Warmup estimated from queue and completion timestamps. Older logs omit exact start time.")
    if load and not any(frames[0]["start"] <= s["time"] <= frames[-1]["time"] for s in samples):
        warnings.append("No CPU sample inside the frame timeline. Check session and UTC timestamps.")
    results, groups, traces = [], defaultdict(list), []
    if not report:
        segments = [dict(n=1, name="Session", route="Session", start=frames[0]["start"], end=frames[-1]["time"])]
    included = []
    for seg in segments:
        n, start, end = seg["n"], seg["start"], seg["end"]
        if report:
            # Local report times truncate to seconds. Leave one second of margin on entry.
            subset = [x for x in frames if x["start"] >= start + timedelta(seconds=1) and x["time"] <= end]
        else:
            subset = [x for x in frames if x["source"] == "fg" or
                      (x["draws"] is not None and x["draws"] >= min_draws and
                       (max_draws is None or x["draws"] <= max_draws))]
        included.extend(subset)
        if not subset:
            warnings.append(f"Segment {n} has no complete matching windows. Check log, time zone and duration.")
        for source in ("host", "fg"):
            rows = [x for x in subset if x["source"] == source]
            if not rows and (subset or source != "host"):
                continue
            if not report and rows:
                start = min(x["start"] for x in rows)
                end = max(x["time"] for x in rows)
            hw = gpu[n]
            coverage = None
            if report and rows:
                coverage = 100 * covered_seconds(rows) / (end - start).total_seconds()
                if coverage < 75:
                    warnings.append(f"Segment {n} has less than 75% {source} time coverage.")
                    complete = False
            selected = [s for s in samples if rows and start <= s["time"] < end]
            if not report and selected:
                selected = [s for s in selected if any(x["start"] <= s["time"] < x["time"] for x in rows)]
            record = dict(segment=n, route=seg["route"], name=seg["name"], source=source if rows else "missing",
                          start=utc(start), end=utc(end), coverage_pct=round(coverage, 2) if coverage is not None else None,
                          **summarize(rows), **cpu_stats(selected),
                          gpu_samples=len(hw), gpu_power_w=reduce_values(hw, "power_w", stats.mean),
                          gpu_temp_max_c=reduce_values(hw, "temp_c", max), gpu_clock_mhz=reduce_values(hw, "clock_mhz"),
                          gpu_load_pct=reduce_values(hw, "load_pct", stats.mean),
                          gpu_vram_max_mb=reduce_values(hw, "vram_mb", max))
            results.append(record)
            if rows:
                groups[seg["route"], source].append(record)
                if len(rows) < 3:
                    if report:
                        complete = False
                    warnings.append(f"Segment {n} has fewer than three {source} windows.")
            for x in rows:
                traces.append(dict(segment=n, **{k: utc(v) if isinstance(v, datetime) else v for k, v in x.items()}))
    if not included:
        raise ValueError("No matching windows. Check UTC offset, log session and draw range")
    if report and settings:
        counts = defaultdict(int)
        for segment in segments:
            counts[segment["route"]] += 1
        if any(n != settings["repeats"] for n in counts.values()):
            complete = False
            warnings.append("Reported repeats differ from recorded segments.")
    if any(x["source"] == "fg" for x in included):
        warnings.append("FG presents and pictures shown are separate from host FPS. FG has no draw filter.")
    routes = []
    for (route, source), rows in groups.items():
        rates = [r["rate_mean"] for r in rows]
        spread = round(max(rates) - min(rates), 3)
        routes.append(dict(route=route, source=source, runs=len(rows),
                           windows=sum(r["windows"] for r in rows), mean=round(stats.mean(rates), 3),
                           spread=spread if len(rows) > 1 else None))
        if len(rows) > 1 and spread > .05 * stats.mean(rates):
            warnings.append(f"{route} ({source}) repeat range exceeds 5% of its mean.")
    summaries = {s: summarize([x for x in included if x["source"] == s]) for s in ("host", "fg")
                 if any(x["source"] == s for x in included)}
    if not report:
        for low, high in [(0, 3500), (3500, 5500), (5500, 7500), (7500, 9500), (9500, math.inf)]:
            group = [x for x in included if x["source"] == "host" and low <= x["draws"] < high]
            if group:
                bottom, top = max(low, min_draws), min(high - 1, max_draws if max_draws is not None else math.inf)
                name = f"{bottom}-{top}" if math.isfinite(top) else f"{bottom}+"
                routes.append(dict(route=name + " draws", source="host", runs=1, windows=len(group),
                                   mean=reduce_values(group, "fps", stats.mean), spread=None))
    return dict(schema=1, mode="routes" if report else "session", meta=meta, settings=settings,
                complete=complete and all(x["windows"] for x in results), phases=phase_stats(meta, phases, samples),
                summary=summaries, segments=results, groups=routes, windows=traces, warnings=warnings,
                logged_waits=sum(x.get("pipeline_waits", 0) for x in included))


def compare(run, base):
    if not isinstance(base, dict):
        raise ValueError("Expected a Neo benchmark summary as baseline")
    if run["mode"] != "routes" or base.get("mode") != "routes" or base.get("schema") != 1:
        raise ValueError("Comparison requires two LarpBench route summaries")
    if not (run["complete"] and base["complete"]):
        raise ValueError("Cannot compare incomplete segment sets")
    if not run["settings"] or run["settings"] != base["settings"]:
        raise ValueError("Route settings are missing or differ")
    def sequence(r):
        return [(s["segment"], s["name"], s["source"]) for s in r["segments"]]
    if sequence(base) != sequence(run):
        raise ValueError("Route order, repeats or FPS sources differ")
    for a, b in zip(run["segments"], base["segments"]):
        current = (timestamp(a["end"]) - timestamp(a["start"])).total_seconds()
        prior = (timestamp(b["end"]) - timestamp(b["start"])).total_seconds()
        if abs(current - prior) > max(2, prior * .05):
            raise ValueError("Route durations differ by more than the timing tolerance")
    for key in ("cpu", "adapter", "profile", "driver", "render", "output", "build", "while_held"):
        if run["meta"].get(key) != base["meta"].get(key):
            run["warnings"].append(f"Baseline differs in {key}. Check other settings before attributing a change.")
    old = {(g["route"], g["source"]): g["mean"] for g in base["groups"]}
    for g in run["groups"]:
        value = old[g["route"], g["source"]]
        g["baseline"] = value
        g["delta_pct"] = round(100 * (g["mean"] / value - 1), 2) if value else None


def label(source):
    return {"host": "Host FPS", "fg": "FG presents/s", "missing": "No windows"}[source]


def fmt(value):
    return "—" if value is None else f"{value:.2f}" if isinstance(value, float) else str(value)


def html_report(data):
    def esc(v):
        return html.escape(fmt(v))
    def table(rows, columns):
        return ('<div class="overflow"><table><thead><tr>' +
                "".join(f"<th>{esc(title)}</th>" for title in columns.values()) +
                '</tr></thead><tbody>' + "".join('<tr>' + "".join(
                    f'<td>{esc(r.get(k))}</td>' for k in columns) + '</tr>' for r in rows) + '</tbody></table></div>')
    meta, opts = data["meta"], data["settings"]
    head = " · ".join(esc(meta[k]) for k in ("build", "cpu", "adapter", "output") if k in meta)
    body = ['<!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">',
            '<title>Neo benchmark</title><style>',
            """*{box-sizing:border-box}body{margin:0;background:#11141b;color:#f1f4fa;font:15px/1.55 system-ui,sans-serif;
            font-variant-numeric:tabular-nums}main{max-width:1180px;margin:auto;padding:4vw}h1{font-size:clamp(29px,4vw,46px);
            line-height:1.1;letter-spacing:-.035em;margin:10px 0}h2{font-size:20px;margin:32px 0 10px}p,small{color:#aab8cf}
            small{font-size:13px}header{border-top:3px solid #72dfc5;padding-top:16px}strong{color:#72dfc5}
            .grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:12px}
            article,.overflow,figure{background:#1a202b;border-radius:10px;overflow-x:auto;margin:0}article{padding:14px}
            b{display:block;font-size:27px}table{width:100%;border-collapse:collapse;white-space:nowrap}
            th,td{text-align:right;padding:11px 13px;border-bottom:1px solid #30394a;font-size:13px}
            th{color:#aab8cf;font-weight:500}td:first-child,th:first-child{text-align:left}
            aside{border-left:3px solid #f5bf61;color:#ffda96;padding:4px 12px;margin:10px 0}
            figure{padding:16px;margin:14px 0}svg{width:100%;display:block;margin:8px 0}footer{margin:32px 0;color:#aab8cf}
            </style><main><header><strong>LARPCITY NEO &nbsp; / &nbsp; BENCHMARK</strong>""",
            f'<h1>{"Route report" if data["mode"] == "routes" else "Session report"}</h1><p>{head}</p></header>',
            '<small>' + ' · '.join(f'{esc(k.replace("_", " "))} {esc(v)}' for k, v in opts.items() if v is not None) + '</small>']
    if data["mode"] == "session":
        body.append(f'<p>Logged pipeline waits within selected windows · {data["logged_waits"]}</p>')
    for note in data["warnings"]:
        body.append(f"<aside>{esc(note)}</aside>")
    for kind, s in data["summary"].items():
        body.append(f'<h2>{label(kind)}</h2><div class="grid">')
        cards = [("rate_median", "Window median"), ("rate_mean", "Window mean"), ("rate_min", "Slowest window"),
                 ("worst_present_ms", "Longest gap · ms"), ("over_100ms", "Windows >100 ms"), ("windows", "Windows")]
        if kind == "fg":
            cards[2] = ("pictures_mean", "Mean pictures/s")
        for k, title in cards:
            body.append(f'<article><small>{title}</small><b>{esc(s[k])}</b></article>')
        body.append('</div>')
        rows = [r for r in data["windows"] if r["source"] == kind]
        peak = max(1, max(r["fps"] for r in rows))
        body.append(f'<figure><small>{label(kind)} by window in capture order · scale 0 to {peak:g}</small>'
                    '<svg viewBox="0 0 960 110" role="img" aria-label="Window rates in capture order">')
        width = 960 / len(rows)
        for i, r in enumerate(rows):
            color = "#ffba62" if (r.get("worst_ms") or 0) > 100 else "#72dfc5"
            height = r["fps"] * 108 / peak
            body.append(f'<rect x="{i*width:.3f}" width="{width*.88:.3f}" y="{110-height:.2f}" height="{height:.2f}" fill="{color}">'
                        f'<title>{esc(r["time"])} · {esc(r["fps"])} · longest gap {esc(r.get("worst_ms"))} ms</title></rect>')
        body.append('</svg><small>Amber marks a window with a gap over 100 ms. Hover for UTC time and rate.</small></figure>')
    gaps = sorted((r for r in data["windows"] if r["source"] == "host" and (r.get("worst_ms") or 0) > 100),
                  key=lambda r: r["worst_ms"], reverse=True)
    if gaps:
        body.append('<h2>Largest host gaps</h2><p>Up to five windows over 100 ms. The wait is the longest logged pipeline '
                    'wait in that window. Memory is sampled at the end. These clues alone cannot establish cause.</p>')
        body.append(table(gaps[:5], dict(segment="Segment", time="Window end UTC", worst_ms="Gap ms", max_wait_ms="Wait ms",
                                         vram_mb="VRAM MB", budget_mb="Budget MB", over_budget_mb="Over MB")))
    if data["phases"]:
        body.append('<h2>Pipeline preparation</h2>')
        if "while_held" in meta and "logical" in meta:
            body.append(f'<p>{esc(meta["while_held"])} workers during startup · {esc(meta["logical"])} logical processors. '
                        'Occupancy measures time spent by workers. CPU use requires a separate sample file.</p>')
        body.append(table([dict(phase=k.replace("_", " "), **v) for k, v in data["phases"].items()],
                          dict(phase="Phase", seconds="Seconds", shader_misses="Shader misses", new_psos="New PSOs",
                               mean_workers="Mean workers", worker_occupancy_pct="Occupancy %", process_cpu_pct="Neo CPU %",
                               system_cpu_pct="System CPU %", available_min_mib="Min RAM MiB", commit_min_mib="Min commit free MiB")))
        body.append('<p>Worker occupancy includes time waiting inside work. CPU percentages require a matching sampler CSV.</p>')
    body.append('<h2>Routes and repeats</h2>' if data["mode"] == "routes" else '<h2>Draw ranges</h2>')
    columns = dict(route="Group", metric="Metric", runs="Runs", windows="Windows", mean="Mean", spread="Range")
    if any("baseline" in g for g in data["groups"]):
        columns.update(baseline="Baseline", delta_pct="Change %")
    body.append(table([dict(metric=label(g["source"]), **g) for g in data["groups"]], columns))
    body.append('<h2>Segment details</h2>')
    columns = dict(name="Segment", metric="Metric", windows="Windows")
    if data["mode"] == "routes":
        columns["coverage_pct"] = "Coverage %"
    columns.update(rate_mean="Mean", pictures_mean="Pictures/s", rate_min="Slowest", p99_window_median_ms="Median P99 ms",
                   worst_present_ms="Max gap ms", over_100ms=">100 ms", pending_windows="Pending", vram_peak_mb="Peak VRAM MB")
    body.append(table([dict(metric=label(g["source"]), **g) for g in data["segments"]], columns))
    body.append('<h2>Hardware samples</h2>')
    body.append(table([r for i, r in enumerate(data["segments"]) if not i or r["segment"] != data["segments"][i-1]["segment"]],
                      dict(name="Segment", samples="CPU samples", process_cpu_pct="Neo CPU %", system_cpu_pct="System CPU %",
                           available_min_mib="Min RAM MiB", gpu_samples="GPU samples", gpu_load_pct="GPU load %",
                           gpu_temp_max_c="Max °C", gpu_power_w="Power W", gpu_vram_max_mb="Sampled VRAM MB")))
    body.append('<footer>Rates are averages over roughly five seconds. P99 is summarized across windows. '
                'A window may contain several long gaps. Dashes indicate missing measurements.</footer></main></html>')
    return "".join(body)


def write_outputs(folder, result):
    folder.mkdir(parents=True, exist_ok=False)
    (folder / "summary.json").write_text(json.dumps(result, indent=2, allow_nan=False), encoding="utf-8")
    (folder / "report.html").write_text(html_report(result), encoding="utf-8")
    for name in ("segments", "windows", "groups"):
        rows = result[name]
        with (folder / (name + ".csv")).open("w", encoding="utf-8-sig", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=list(dict.fromkeys(k for r in rows for k in r)))
            writer.writeheader()
            for row in rows:
                writer.writerow({k: "'" + v if isinstance(v, str) and v.lstrip().startswith(("=", "+", "-", "@")) else v
                                 for k, v in row.items()})


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--report", type=Path, help="LarpBench text report, paired hardware CSV read automatically")
    parser.add_argument("--log", type=Path, action="append", help="play.log or play.log.err, repeat for split logs")
    parser.add_argument("--utc-offset", help="report machine offset e.g. --utc-offset=-03:00")
    parser.add_argument("--route-settings", help="verified speed,repeats,hour,weather for older reports")
    parser.add_argument("--load", type=Path, help="neo-sample.ps1 or measure-neo-load.ps1 CPU measurements")
    parser.add_argument("--min-draws", type=int, default=1500, help="session mode only, inclusive")
    parser.add_argument("--max-draws", type=int, help="session mode only, inclusive")
    parser.add_argument("--baseline", type=Path, help="prior route summary.json")
    parser.add_argument("--out", type=Path, help="new folder for HTML, JSON and CSV")
    args = parser.parse_args(argv)
    try:
        if args.report and (args.min_draws != 1500 or args.max_draws is not None):
            raise ValueError("Draw filters only apply in session mode")
        if args.min_draws < 0 or (args.max_draws is not None and args.max_draws < args.min_draws):
            raise ValueError("Invalid inclusive draw range")
        if not args.report and (args.route_settings or args.utc_offset or args.baseline):
            raise ValueError("Route options require --report")
        legacy = None
        if args.route_settings:
            speed, repeats, hour, weather = map(int, args.route_settings.split(","))
            if not (25 <= speed <= 300 and 1 <= repeats <= 10 and 0 <= hour < 24 and weather >= 0):
                raise ValueError("Invalid route settings")
            legacy = dict(speed_pct=speed, repeats=repeats, hour=hour, weather=weather)
        logs = args.log
        if not logs:
            root = args.report.resolve().parent if args.report else Path.cwd()
            candidates = [root, root / "logs"]
            if root.name == "bench" and root.parent.name == "mods":
                candidates.append(root.parent.parent / "logs")
            for folder in candidates:
                logs = [folder / n for n in ("play.log", "play.log.err") if (folder / n).is_file()]
                if logs:
                    break
        if not logs:
            raise ValueError("Supply --log for the matching run")
        result = analyze(logs, args.report, args.utc_offset, args.load, args.min_draws, args.max_draws, legacy)
        if args.baseline:
            compare(result, json.loads(args.baseline.read_text(encoding="utf-8-sig")))
        if args.out:
            write_outputs(args.out, result)
    except (ValueError, OSError, TypeError, KeyError, csv.Error, OverflowError) as exc:
        parser.error(str(exc))
    for msg in result["warnings"]:
        print("Note", msg)
    for name, p in result["phases"].items():
        print(name, p["seconds"], "seconds | measured CPU %", p["process_cpu_pct"] if p["process_cpu_pct"] is not None else "n/a", "| samples", p["samples"])
    for source, summary in result["summary"].items():
        print(label(source), summary["windows"], "windows | median", summary["rate_median"], "| longest gap ms", summary["worst_present_ms"])
    for group in result["groups"]:
        extra = ""
        if group["spread"] is not None:
            extra += f' | spread {group["spread"]}'
        if group.get("delta_pct") is not None:
            extra += f' | change {group["delta_pct"]:+.2f}%'
        print(group["route"], label(group["source"]), "mean", group["mean"], "| runs", group["runs"], extra)
    if args.out:
        print("Saved", args.out / "report.html")


if __name__ == "__main__":
    main()
