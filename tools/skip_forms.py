#!/usr/bin/env python3
"""skip_forms.py - harvest compute program hashes from a Neo log for LARP_SKIP_COMPUTE.

Run the `emit_forms` audit leg (config/audit/emit_forms.txt), then:

    python tools/skip_forms.py audit-results/emit_forms/play.log --top 20

Lists every shader hash the log mentions with what the log said about it (stage, emit rule, form, replace file,
dispatch drops), so the passes the title runs for shading/denoise post-processes can be picked out. A candidate
is a COMPUTE program whose work Ray Reconstruction already replaces. The script does not decide that: skipping a
pass moves pixels, so each pick is checked in the game (the in-game A/B gate) before it goes in the switches file.

    python tools/skip_forms.py <log> --switch 8     # print LARP_SKIP_COMPUTE= lines for the top 8 compute-only
"""
import argparse
import re
from collections import defaultdict

HASH = re.compile(r"\b(?:hash=|forms? hash=)([0-9a-f]{16})\b")
STAGE = re.compile(r"\bstage=(\w+)")
RULE = re.compile(r"\brule=(\S+)")
FORM = re.compile(r"\bform=(\S+)")
SIZES = re.compile(r"\bsize=(\d+)")


def harvest(path):
    seen = defaultdict(lambda: {"count": 0, "stages": set(), "rules": set(), "forms": set(),
                                "compute_evidence": [], "first": "", "modules": set()})
    for line in open(path, encoding="utf-8", errors="replace"):
        for h in HASH.findall(line):
            e = seen[h]
            e["count"] += 1
            if not e["first"]:
                e["first"] = line[11:19]
            m = re.search(r"\b([a-z_]+::[a-z_]+):", line)
            if m:
                e["modules"].add(m.group(1))
            if (m := STAGE.search(line)):
                e["stages"].add(m.group(1))
            if (m := RULE.search(line)):
                e["rules"].add(m.group(1)[:20])
            if (m := FORM.search(line)):
                e["forms"].add(m.group(1)[:20])
            if (m := SIZES.search(line)):
                e["compute_evidence"].append(f"file {m.group(1)} B")
            low = line.lower()
            for kw in ("compute pass", "dispatch", "shader replaced", "denoise", "ssao", "shadow", "reflections",
                       "ambient", "bloom", "dof", "depth of field", "contact"):
                if kw in low:
                    e["compute_evidence"].append(kw)
    return seen


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--top", type=int, default=20)
    ap.add_argument("--switch", type=int, default=0, help="print LARP_SKIP_COMPUTE= for the top N compute-only")
    a = ap.parse_args()
    seen = harvest(a.log)
    rows = sorted(seen.items(), key=lambda kv: -kv[1]["count"])
    print(f"{len(seen)} distinct shader hashes in {a.log}\n")
    print(f"{'hash':<17}{'lines':>6}  {'stages':<22}{'evidence (modules, rules, files)':<58}")
    compute_only = []
    for h, e in rows[:a.top]:
        stages = ",".join(sorted(e["stages"])) or "-"
        ev = ",".join(sorted(set(e["compute_evidence"]))[:4]) + " | " + ",".join(sorted(e["modules"]))[:28]
        rules = ",".join(sorted(e["rules"]))[:24]
        print(f"{h:<17}{e['count']:>6}  {stages:<22}{(ev + ' | ' + rules)[:58]:<58}")
        if "compute" in e["stages"] and len(compute_only) < a.switch:
            compute_only.append(h)
    if a.switch:
        print("\n; candidates only - each one changes pixels unless Ray Reconstruction replaces it. A/B in game.")
        print("LARP_SKIP_COMPUTE=" + ",".join(compute_only))


if __name__ == "__main__":
    main()
