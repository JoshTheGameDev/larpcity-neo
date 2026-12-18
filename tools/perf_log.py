#!/usr/bin/env python3
"""perf_log.py - turn a Neo play.log into the numbers the fps work runs on.

Reads a LarpCity Neo log (t13..t15 formats) and prints:
  * phase table (menus / play) from the 5-second `larp_gpu::host` frame lines
  * the frame-time split the layer reports, per frame and per draw call
  * the queue-idle estimate split (residual = title CPU, layer preparing, copy/Present)
  * 1% lows, present-rate spread, pipeline waits, hot-list waits (t15)
  * card-memory budget high/low, video-memory pressure lines (t15), spare-heap sweep (t15)
  * aliasing ERROR count by asker site, WARN categories, stalls over 1 s

Usage:  python tools/perf_log.py <play.log> [--json]
"""
import json
import re
import statistics as st
import sys
from collections import Counter

FRAME = re.compile(
    r"INFO larp_gpu::host: (?P<fps>[0-9.]+) fps, (?P<ms>[0-9.]+) ms/frame \((?P<prep>[0-9.]+) ms preparing: "
    r"copies (?P<copy_ms>[0-9.]+) ms (?P<copy_mb>[0-9.]+) MB; (?P<gpu>[0-9.]+) ms on the GPU; "
    r"(?P<back>[0-9.]+) ms copying back (?P<back_mb>[0-9.]+) MB\), (?P<draws>[0-9,]+) draws/frame")
IDLE = re.compile(
    r"idle estimate over (?P<frames>\d+) frames, ms/frame: total (?P<total>[0-9.]+), "
    r"awaiting next title submission \(residual\) (?P<residual>[0-9.]+), layer preparing (?P<prep>[0-9.]+), "
    r"copy queue (?P<copy>[0-9.]+), Present (?P<present>[0-9.]+), compute queue (?P<compute>[0-9.]+)")
PIPEWAIT = re.compile(r"waited for its pipeline in play.*(longest_ms|from_blob_longest_ms)[= ](?P<ms>[0-9.]+)")
HOTWAIT = re.compile(r"hot_list_waits[= ](?P<n>\d+)")
BUDGET = re.compile(r"budget[^0-9]{0,20}(?P<mb>\d[\d,]*) MB")
PRESSURE = re.compile(r"pressure", re.I)
SWEEP = re.compile(r"spare heap|sweep", re.I)
DROP = re.compile(r"dropped per frame: (?P<n>\d+) without a host pipeline( \[(?P<making>\d+) being made\])?")
NUM = re.compile(r"([a-z_][a-z0-9_]*)=(-?\d+(?:\.\d+)?)")


def med(vals):
    return round(st.median(vals), 3) if vals else 0.0


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    return round(s[min(len(s) - 1, int(len(s) * p))], 2)


def read(path):
    frames, idle, warns, errs, extras = [], [], Counter(), Counter(), {}
    pres = swep = 0
    for line in open(path, encoding="utf-8", errors="replace"):
        m = FRAME.search(line)
        if m:
            g = m.groupdict()
            d = DROP.search(line)
            frames.append(dict(t=line[11:19], fps=float(g["fps"]), ms=float(g["ms"]), prep=float(g["prep"]),
                               copy_ms=float(g["copy_ms"]), copy_mb=float(g["copy_mb"]), gpu=float(g["gpu"]),
                               back=float(g["back"]), draws=int(g["draws"].replace(",", "")),
                               dropped=int(d.group("n")) if d else 0))
            continue
        m = IDLE.search(line)
        if m:
            idle.append({k: float(v.rstrip(".")) for k, v in m.groupdict().items() if k != "frames"})
            continue
        m = PIPEWAIT.search(line)
        if m:
            extras.setdefault("pipeline_wait_ms", []).append(float(m.group("ms")))
        m = HOTWAIT.search(line)
        if m:
            extras["hot_list_waits"] = max(extras.get("hot_list_waits", 0), int(m.group("n")))
        if PRESSURE.search(line):
            pres += 1
            nums = NUM.findall(line)
            if nums:
                extras.setdefault("pressure_values", []).append(nums[:4])
        if SWEEP.search(line):
            swep += 1
        for m in BUDGET.finditer(line):
            extras.setdefault("budget_mb", []).append(int(m.group("mb").replace(",", "")))
        if " ERROR " in line:
            asker = re.search(r"asker=(\S+)", line)
            mod = re.search(r"ERROR ([a-z_.:]+):", line)
            errs[(mod.group(1) if mod else "?", asker.group(1) if asker else "")] += 1
        elif " WARN " in line:
            m = re.search(r"WARN ([a-z_.:]+):\s*(.*)", line)
            txt = (m.group(1) + ": " + m.group(2)[:56]) if m else line[:60]
            warns[re.sub(r"\d{2,}", "N", txt)] += 1
    extras["pressure_lines"] = pres
    extras["sweep_lines"] = swep
    return frames, idle, warns, errs, extras


def report(path):
    frames, idle, warns, errs, extras = read(path)
    out = {"log": path, "frame_lines": len(frames), "idle_windows": len(idle)}
    if not frames:
        print(f"{path}: no `larp_gpu::host` frame lines (run with LARP_PERF_LOG=1?)")
        return out
    play = [f for f in frames if f["draws"] >= 3000]
    other = [f for f in frames if f["draws"] < 3000]
    def block(name, s):
        if not s:
            return None
        ms = [f["ms"] for f in s]
        d = [f["draws"] for f in s]
        b = {
            "n": len(s), "fps": med([f["fps"] for f in s]), "ms_frame": med(ms),
            "fps_p10": pct([f["fps"] for f in s], 0.10), "fps_lowest": round(min(f["fps"] for f in s), 2),
            "ms_p90": pct(ms, 0.90),
            "preparing_ms": med([f["prep"] for f in s]), "copies_ms": med([f["copy_ms"] for f in s]),
            "copies_mb": med([f["copy_mb"] for f in s]), "on_gpu_ms": med([f["gpu"] for f in s]),
            "copying_back_ms": med([f["back"] for f in s]),
            "draws": med(d), "us_per_frame_total": round(med(ms) * 1000 / max(med(d), 1), 2),
            "us_per_draw_layer": round(med([f["prep"] for f in s]) * 1000 / max(med(d), 1), 3),
            "dropped_per_frame": med([f["dropped"] for f in s]),
        }
        b["unaccounted_ms"] = round(b["ms_frame"] - b["preparing_ms"] - b["copies_ms"] - b["on_gpu_ms"]
                                    - b["copying_back_ms"], 2)
        print(f"\n[{name}] n={b['n']}  {b['fps']} fps (p10 {b['fps_p10']}, lowest {b['fps_lowest']})  "
              f"{b['ms_frame']} ms/frame (p90 {b['ms_p90']})  {b['draws']:.0f} draws/frame")
        print(f"   layer preparing {b['preparing_ms']} ms ({b['us_per_draw_layer']} us/draw) | "
              f"copies {b['copies_ms']} ms {b['copies_mb']} MB | on the GPU {b['on_gpu_ms']} ms | "
              f"copying back {b['copying_back_ms']} ms")
        print(f"   unaccounted (title CPU record+submit+waits) {b['unaccounted_ms']} ms = "
              f"{b['unaccounted_ms'] * 1000 / max(b['draws'], 1):.2f} us/draw | dropped {b['dropped_per_frame']}/frame")
        return b
    out["play"] = block("play (>=3000 draws)", play)
    out["menus"] = block("menus/light (<3000 draws)", other)
    if idle:
        keys = ["total", "residual", "prep", "copy", "present", "compute"]
        m = {k: med([w[k] for w in idle]) for k in keys}
        hi = [w for w in idle if w["total"] > 12]
        print("\n[queue idle estimate, ms/frame medians over " + str(len(idle)) + " windows] "
              + "  ".join(f"{k} {m[k]}" for k in keys))
        print(f"   windows over 12 ms/frame idle: {len(hi)} of {len(idle)}"
              + (f"  residual share {m['residual'] / max(m['total'], .001) * 100:.0f}%" if m["total"] else ""))
        out["idle"] = m | {"over12": len(hi)}
    if extras:
        print("\n[larp_gpu/host events]")
        for k in ("pipeline_wait_ms", "hot_list_waits", "budget_mb", "pressure_lines", "sweep_lines"):
            v = extras.get(k)
            if k.endswith("_ms") and v:
                print(f"   {k}: n={len(v)} median {med(v)} max {max(v)}")
            elif k == "budget_mb" and v:
                print(f"   card budget MB: low {min(v)} high {max(v)} (fall {max(v) - min(v)} MB)")
            elif isinstance(v, int) and v:
                print(f"   {k}: {v}")
        for k, v in extras.items():
            if k in ("pipeline_wait_ms", "hot_list_waits", "budget_mb", "pressure_lines", "sweep_lines"):
                continue
            print(f"   {k}: {str(v)[:110]}")
    if errs:
        print("\n[ERRORs by module, asker]")
        for (mod, asker), n in errs.most_common(8):
            print(f"   {n:>6}  {mod}  {asker}")
    if warns:
        print("\n[WARN categories, top 6]")
        for txt, n in warns.most_common(6):
            print(f"   {n:>6}  {txt}")
    out["errors"] = {f"{m}|{a}": n for (m, a), n in errs.most_common()}
    return out


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if not args:
        print(__doc__)
        raise SystemExit(2)
    data = [report(a) for a in args]
    if "--json" in sys.argv:
        print(json.dumps(data, indent=1)[:4000])
