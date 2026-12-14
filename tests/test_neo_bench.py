"""Regression cases for the standalone Neo / LarpBench reporter."""
import csv
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import neo_bench as b


def line(t, text, day=1):
    return f"2026-10-{day:02d}T{t}Z  INFO larp_gpu::host: {text}\n"


def host(t, fps=40, draws=3000, day=1):
    return line(t, f"{fps} fps, {1000/fps} ms/frame (2.0 ms preparing: copies 0.0 ms), "
                   f"{draws} draws/frame; 0 without a host pipeline (1 being made); the card about 88% busy", day)


def present(t, peak=350, count=200):
    return line(t, f"times between presents over {count} frames: shortest 8.5 ms, median 25, "
                   f"95th percentile 27, 99th 35, longest {peak}; change from one to the next: median 1")


def fg(t):
    return line(t, "XeSS frame generation: 22.5 presents a second, 45.0 pictures shown; between presents longest 70.0 ms")


class Bench(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.log = self.root / "play.log"
        self.report = self.root / "bench-20261001-235950.txt"

    def write(self, s):
        self.log.write_text(s, encoding="utf8")

    def routes(self, status="complete"):
        self.report.write_text(f"LarpBench 20261001-235950 ({status})\n"
                               "Settings: route speed 75%, repeats 2, time of day 14, weather 3.\n"
                               "=== Segment 1/2 (route-1.txt run 1/2) ===  23:59:50 -> 00:00:10 (local time)\n"
                               "=== Segment 2/2 (route-1.txt run 2/2) ===  00:00:10 -> 00:00:30 (local time)\n", encoding="utf8")
        self.write("".join(host(f"03:00:{t:02}", 40 if t < 10 else 44, day=2) for t in (1, 6, 10, 11, 16, 21, 26, 30)) +
                   host("02:59:56", day=2))

    def analyze(self):
        return b.analyze([self.log], self.report, "-03:00")

    def test_midnight_repeats_boundaries_and_offset(self):
        self.routes()
        d = self.analyze()
        self.assertEqual([r["windows"] for r in d["segments"]], [4, 4])
        self.assertEqual([r["coverage_pct"] for r in d["segments"]], [95, 95])
        self.assertEqual(d["segments"][1]["end"], "2026-10-02T03:00:30Z")
        self.assertEqual(len(d["groups"]), 1)
        self.assertTrue(d["complete"])
        self.assertAlmostEqual(d["groups"][0]["spread"], 3)
        with self.assertRaisesRegex(ValueError, "No matching"):
            b.analyze([self.log], self.report, "Z")

    def test_overlapping_windows_cannot_fill_a_gap(self):
        self.routes()
        self.write("".join(host(f"03:00:{t:02}", day=2) for t in (1, 2, 3)))
        d = b.analyze([self.log], self.report, "-03:00")
        self.assertFalse(d["complete"])
        self.assertEqual(d["segments"][0]["coverage_pct"], 35)

    def test_wait_is_correlated_once_and_budget_uses_same_window(self):
        wait = "a draw or dispatch waited for its pipeline in play"
        self.write(line("00:00:01", wait + " ms=42") + line("00:00:09", wait + " ms=389") +
                   line("00:00:09", wait + " (created in play) nth=1") +
                   present("00:00:10") + host("00:00:10") +
                   line("00:00:10.01", "card memory, the system's count: the card's own in use 905 MB of a budget of 800 MB"))
        d = b.analyze([self.log])
        self.assertEqual(d["logged_waits"], 1)
        self.assertEqual(d["windows"][0]["max_wait_ms"], 389)
        self.assertEqual(d["summary"]["host"]["over_budget_peak_mb"], 105)
        self.assertIn("Largest host gaps", b.html_report(d))

    def test_split_duplicate_and_matching_pacing(self):
        self.write(host("00:00:05", draws=50) + host("00:00:10"))
        other = self.root / "play.log.err"
        other.write_text(present("00:00:04.999", 500) + present("00:00:09.995", 101) +
                         line("00:00:10.001", "card memory, the system's count: the card's own in use 501 MB of a budget of 999 MB"),
                         encoding="utf-16")
        d = b.analyze([self.log, self.log, other])
        summary = d["summary"]["host"]
        self.assertEqual(summary["windows"], 1)
        self.assertEqual(summary["vram_peak_mb"], 501)
        self.assertEqual(summary["over_100ms"], 1)
        self.assertEqual(summary["worst_present_ms"], 101)
        self.assertEqual(summary["p99_window_median_ms"], 35)

    def test_inclusive_draw_filter_and_missing_pacing(self):
        self.write("".join(host("00:00:%02d" % (5*i), draws=n) for i,n in enumerate((1499,1500,3000,3001),1)))
        d = b.analyze([self.log], min_draws=1500, max_draws=3000)
        self.assertEqual(d["summary"]["host"]["windows"], 2)
        self.assertIsNone(d["summary"]["host"]["over_100ms"])

    def test_fg_and_host_never_average_together(self):
        self.write(fg("00:00:06") + host("00:00:06"))
        d = b.analyze([self.log])
        self.assertEqual(d["summary"]["host"]["rate_mean"], 40)
        self.assertEqual(d["summary"]["fg"]["rate_mean"], 22.5)
        self.assertEqual(d["summary"]["fg"]["pictures_mean"], 45)
        self.assertNotIn("pictures", d["windows"][1] if d["windows"][1]["source"] == "host" else d["windows"][0])

    def test_worker_time_is_not_cpu_and_samples_are_scoped(self):
        self.write(line("00:00:00", "host pipeline workers: started workers=4 while_held=4 logical=8") +
                   line("00:00:10", "pipeline warmup complete=true elapsed_ms=10000 shader_hits=0 shader_misses=25") +
                   line("00:00:10.01", "pipeline warmup counts complete=true elapsed_ms=10000 cached_psos=1 new_psos=45") +
                   line("00:00:10.02", "the makers workers_making_s=38.0") +
                   line("00:00:20", "render phases are built, held queued_at_its_start=7 ms=4000") + host("00:00:25"))
        initial = b.analyze([self.log])["phases"]["warmup"]
        self.assertEqual(initial["worker_occupancy_pct"], 95)
        self.assertIsNone(initial["process_cpu_pct"])
        self.assertEqual(initial["new_psos"], 45)
        samples = self.root / "cpu.csv"
        samples.write_text("timestamp_utc,pid,process_cpu_pct,system_cpu_pct,available_ram_bytes,commit_headroom_bytes\n"
                           "2026-10-01T00:00:05Z,44,72,90,1048576,2097152\n"
                           "2026-10-01T00:00:18Z,44,51,71,0,0\n"
                           "2026-10-01T00:00:23Z,44,42,53,0,0\n", encoding="utf8")
        d = b.analyze([self.log], load=samples)
        self.assertEqual(d["phases"]["warmup"]["process_cpu_pct"], 72)
        self.assertEqual(d["phases"]["warmup"]["commit_min_mib"], 2)
        self.assertEqual(d["phases"]["render_hold"]["process_cpu_pct"], 51)
        self.assertEqual(d["segments"][0]["process_cpu_pct"], 42)
        samples.write_text(samples.read_text().replace("23Z,44,", "23Z,55,"))
        with self.assertRaisesRegex(ValueError, "process IDs"):
            b.analyze([self.log], load=samples)

    def test_existing_sampler_and_estimated_legacy_warmup(self):
        self.write(line("00:00:01", "creations in earlier runs are queued listed=10") +
                   line("00:00:10", "every queued one is made, the title gets its input created_without_blob=5") +
                   host("00:00:20"))
        csv_path = self.root / "cpu.csv"
        csv_path.write_text("utc,total_pct,neo_pct,neo_instances,available_mb,commit_limit_bytes,committed_bytes\n"
                            "2026-10-01T00:00:08Z,93,71,1,104,3145728,1048576\n", encoding="utf8")
        d = b.analyze([self.log], load=csv_path)
        self.assertEqual(d["phases"]["warmup"]["commit_min_mib"], 2)
        self.assertTrue(d["phases"]["warmup"]["estimated"])

    def test_partial_and_unsupported_sensor_fields(self):
        self.routes("partial")
        self.report.with_suffix(".csv").write_text(
            "segment,t_s,vram_mb,budget_mb,temp_c,clock_mhz,power_w,load_pct\n"
            "1,1.0,1200,4000,0,0,0,0\n2,1.0,1400,4000,60,1900,45,90\n", encoding="utf8")
        d = self.analyze()
        self.assertFalse(d["complete"])
        self.assertIsNone(d["segments"][0]["gpu_load_pct"])
        self.assertEqual(d["segments"][1]["gpu_load_pct"], 90)
        with self.assertRaisesRegex(ValueError, "incomplete"):
            b.compare(d, d)

    def test_compare_and_missing_windows(self):
        self.routes()
        d = self.analyze()
        b.compare(d, self.analyze())
        self.assertEqual(d["groups"][0]["delta_pct"], 0)
        d["settings"]["speed_pct"] = 100
        with self.assertRaisesRegex(ValueError, "settings"):
            b.compare(d, self.analyze())
        self.write(host("03:00:05", day=2))
        partial = self.analyze()
        self.assertEqual(partial["segments"][1]["source"], "missing")
        self.assertFalse(partial["complete"])

    def test_report_export_escaping_and_no_overwrite(self):
        self.routes()
        d = self.analyze()
        d["groups"][0]["route"] = "=<script>"
        output = self.root / "out"
        b.write_outputs(output, d)
        self.assertEqual(d, json.loads((output / "summary.json").read_text(encoding="utf8")))
        self.assertNotIn("<script>", (output / "report.html").read_text(encoding="utf8"))
        with (output / "groups.csv").open(encoding="utf-8-sig") as f:
            self.assertTrue(next(csv.DictReader(f))["route"].startswith("'="))
        with self.assertRaises(FileExistsError):
            b.write_outputs(output, d)

    def test_conflicting_logs(self):
        self.write(host("00:00:05") + host("00:00:05", 50))
        with self.assertRaisesRegex(ValueError, "Conflicting"):
            b.analyze([self.log])


if __name__ == "__main__":
    unittest.main()
