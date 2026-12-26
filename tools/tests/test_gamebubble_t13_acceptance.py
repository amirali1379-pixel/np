from __future__ import annotations

import csv
import hashlib
import json
import struct
import tempfile
import unittest
from pathlib import Path

from tools.gamebubble_t13_acceptance import (
    AcceptanceError, TECHNIQUE_LOGICS, read_gbtr_packet_identity, run_acceptance,
)


REPLAY_FIELDS = [
    "session", "flow", "dir", "logic", "pos_in_burst", "timestamp_us",
    "actual_interval_us", "next_arrival_us", "eligible_deadline_us", "window_us",
]
TIMING_FIELDS = [
    "session", "flow", "dir", "logic", "process_us", "spin_mode",
    "previous_forecast", "prearrival_coverage_us",
]


class T13AcceptanceTests(unittest.TestCase):
    def write_gbtr(self, path: Path, session_number: int) -> None:
        header = struct.pack("<IHHIIQQ", 0x52544247, 1, 32, 20, 0, 0, 0)
        records = []
        for direction in (0, 1):
            flow_id = 100 + session_number * 100 + direction
            for timestamp in (1000, 2000, 3000):
                records.append(struct.pack(
                    "<QIIBBH", timestamp, flow_id, 64, direction, 17, 0
                ))
        footer = struct.pack("<IIQQ", 0x46544247, 24, len(records), 0)
        path.write_bytes(header + b"".join(records) + footer)

    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        self.write_gbtr(self.root / "train.gbtr", 0)
        self.write_gbtr(self.root / "test-a.gbtr", 1)
        self.write_gbtr(self.root / "test-b.gbtr", 2)
        (self.root / "pm-train.bin").write_bytes(b"pattern-memory-train")
        (self.root / "pm-test-a.bin").write_bytes(b"pattern-memory-test-a")
        (self.root / "pm-test-b.bin").write_bytes(b"pattern-memory-test-b")

    def tearDown(self) -> None:
        self.temp.cleanup()

    def write_runs(self, *, active_regression: bool = False,
                   no_improvement: bool = False,
                   shadow_mismatch: bool = False,
                   slow_logic2: bool = False,
                   omit_group: tuple[int, str] | None = None) -> Path:
        off_rows: list[dict[str, int | str]] = []
        shadow_rows: list[dict[str, int | str]] = []
        for session in (1, 2):
            for logic in range(4):
                for direction in ("OUT", "IN"):
                    if omit_group == (logic, direction):
                        continue
                    for position, timestamp in enumerate((1000, 2000, 3000), 1):
                        actual_interval = 0 if position == 1 else 1000
                        predicted = 1100 if position < 3 else 1000
                        next_off = timestamp + predicted if position < 3 else 0
                        base = {
                            "session": session,
                            "flow": str(100 + session * 100 + (direction == "IN")),
                            "dir": direction, "logic": logic, "pos_in_burst": position,
                            "timestamp_us": timestamp, "actual_interval_us": actual_interval,
                            "eligible_deadline_us": 0, "window_us": 10,
                        }
                        off_rows.append({**base, "next_arrival_us": next_off})
                        shadow_rows.append({**base, "next_arrival_us": next_off})
        if shadow_mismatch:
            shadow_rows[0]["next_arrival_us"] = int(shadow_rows[0]["next_arrival_us"]) + 1

        def write_replay(name: str, rows: list[dict[str, int | str]]) -> str:
            path = self.root / name
            with path.open("w", newline="", encoding="utf-8") as stream:
                writer = csv.DictWriter(stream, fieldnames=REPLAY_FIELDS)
                writer.writeheader()
                writer.writerows(rows)
            return name

        def write_timing(name: str, rows: list[dict[str, int | str]],
                         *, technique: str | None = None, mode: str = "off") -> str:
            path = self.root / name
            with path.open("w", newline="", encoding="utf-8") as stream:
                writer = csv.DictWriter(stream, fieldnames=TIMING_FIELDS)
                writer.writeheader()
                for row in rows:
                    logic = int(row["logic"])
                    process = 2000 if slow_logic2 and logic == 2 else 10
                    coverage = 100
                    if mode == "active" and technique == "N3" and not no_improvement:
                        coverage = 80
                    elif (mode == "active" and technique == "SoftBlend" and
                          logic in (0, 1, 3) and not no_improvement):
                        coverage = 80
                    writer.writerow({
                        "session": row["session"], "flow": row["flow"],
                        "dir": row["dir"], "logic": row["logic"],
                        "process_us": process, "spin_mode": 1,
                        "previous_forecast": 1, "prearrival_coverage_us": coverage,
                    })
            return name

        off_path = write_replay("off.csv", off_rows)
        shadow_path = write_replay("shadow.csv", shadow_rows)
        off_timing_path = write_timing("off-timings.csv", off_rows, mode="off")
        shadow_timing_path = write_timing("shadow-timings.csv", shadow_rows, mode="shadow")
        techniques = {}
        for technique, logics in TECHNIQUE_LOGICS.items():
            applicable = set(logics)
            active_rows: list[dict[str, int | str]] = []
            for row in off_rows:
                logic = int(row["logic"])
                direction = str(row["dir"])
                position = int(row["pos_in_burst"])
                timestamp = int(row["timestamp_us"])
                next_off = int(row["next_arrival_us"])
                active_row = dict(row)
                if technique in ("PatternMemory", "N3", "SoftBlend") or no_improvement or logic not in applicable:
                    next_active = next_off
                elif technique == "N2":
                    next_active = next_off
                    active_row["window_us"] = 100
                elif active_regression and logic == 2 and direction == "IN" and position < 3:
                    next_active = timestamp + 1200
                else:
                    next_active = timestamp + 1000 if position < 3 else 0
                if technique in ("PatternMemory", "SoftBlend") and not no_improvement and logic in applicable and position < 3:
                    active_row["eligible_deadline_us"] = timestamp + 990
                active_row["next_arrival_us"] = next_active
                active_rows.append(active_row)

            active_path = write_replay(f"active-{technique}.csv", active_rows)
            timing_path = write_timing(
                f"active-{technique}-timings.csv", active_rows,
                technique=technique, mode="active"
            )
            techniques[technique] = {
                "off": {"csv": off_path, "timings": off_timing_path},
                "shadow": {"csv": shadow_path, "timings": shadow_timing_path},
                "active": {"csv": active_path, "timings": timing_path},
            }

        pm_train = [self.root / "pm-train.bin"]
        pm_test = [self.root / "pm-test-a.bin", self.root / "pm-test-b.bin"]
        pm_hash = lambda path: hashlib.sha256(path.read_bytes()).hexdigest()
        pm_sidecars = []
        for trace in pm_test:
            sidecar = self.root / f"{trace.stem}-baseline.csv"
            sidecar.write_text(
                "session_id,flow_id,direction,logic,timestamp_us,baseline_deadline_us\n"
                f"{trace.name},00000001,OUT,0,1000,2000\n"
                "#GBPM_BASELINE_FOOTER,1,0\n",
                encoding="utf-8",
            )
            pm_sidecars.append(sidecar)
        aggregate_keys = [
            f"{direction}_logic{logic}"
            for logic in range(4) for direction in ("out", "in")
        ]
        good_stats = {
            "promotion_eligible": True,
            "paired_samples": 120,
            "memory_p50_abs_error_us": 100,
            "baseline_p50_abs_error_us": 200,
            "memory_p95_abs_error_us": 150,
            "baseline_p95_abs_error_us": 300,
            "memory_misses": 1,
            "baseline_misses": 2,
            "memory_false_arms": 0,
            "baseline_false_arms": 1,
        }
        node_key = "out_logic0_node0"
        rejected_node_key = "out_logic0_node1"
        rejected_stats = {
            **good_stats,
            "promotion_eligible": False,
            "memory_p50_abs_error_us": 300,
            "baseline_p50_abs_error_us": 200,
            "memory_p95_abs_error_us": 400,
            "baseline_p95_abs_error_us": 300,
        }
        pm_report = {
            "format": "gbmem-replay-v1",
            "sessions_disjoint": True,
            "min_samples": 100,
            "training_sessions": ["pm-train.bin"],
            "training_session_order": ["pm-train.bin"],
            "test_sessions": ["pm-test-a.bin", "pm-test-b.bin"],
            "training_session_sha256": {"pm-train.bin": pm_hash(pm_train[0])},
            "test_session_sha256": {path.name: pm_hash(path) for path in pm_test},
            "baseline_sidecar_sha256": {path.name: pm_hash(path) for path in pm_sidecars},
            "promotion_eligible": {key: True for key in aggregate_keys},
            "node_promotion_eligible": {
                node_key: True, rejected_node_key: False,
            },
            "results": {key: dict(good_stats) for key in aggregate_keys},
            "node_results": {
                node_key: dict(good_stats), rejected_node_key: rejected_stats,
            },
        }
        (self.root / "pattern-memory-report.json").write_text(
            json.dumps(pm_report), encoding="utf-8"
        )
        manifest = {
            "train_traces": ["train.gbtr"],
            "test_traces": ["test-a.gbtr", "test-b.gbtr"],
            "pattern_memory": {
                "train_traces": ["pm-train.bin"],
                "test_traces": ["pm-test-a.bin", "pm-test-b.bin"],
                "baseline_sidecars": [path.name for path in pm_sidecars],
                "report": "pattern-memory-report.json",
            },
            "techniques": techniques,
        }
        manifest_path = self.root / "manifest.json"
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        return manifest_path

    def test_example_manifest_uses_complete_acceptance_schema(self) -> None:
        example_path = Path(__file__).resolve().parents[1] / "gamebubble_t13_manifest.example.json"
        example = json.loads(example_path.read_text(encoding="utf-8"))
        self.assertEqual(set(example["techniques"]), set(TECHNIQUE_LOGICS))
        self.assertIn("pattern_memory", example)
        self.assertTrue(example["pattern_memory"]["baseline_sidecars"])
        self.assertEqual(
            len(example["pattern_memory"]["baseline_sidecars"]),
            len(example["pattern_memory"]["test_traces"]),
        )
        for technique, modes in example["techniques"].items():
            self.assertEqual(set(modes), {"off", "shadow", "active"}, technique)
            for mode, entry in modes.items():
                self.assertIn("csv", entry, f"{technique}/{mode}")
                self.assertIn("timings", entry, f"{technique}/{mode}")

    def test_acceptance_passes_held_out_sessions(self) -> None:
        report = run_acceptance(self.write_runs())
        self.assertTrue(report["passed"], report["failures"])
        self.assertEqual(report["held_out_test_sessions"], 2)
        self.assertEqual(len(report["train_trace_sha256"]), 1)
        self.assertEqual(len(report["test_trace_sha256"]), 2)
        self.assertTrue(report["techniques"]["N1"]["off_shadow_bit_identical"])
        self.assertTrue(report["techniques"]["N1"]["strict_improvement"])
        self.assertTrue(report["techniques"]["N3"]["strict_improvement"])
        self.assertTrue(report["techniques"]["N3"]["spin_groups"]["logic0_out"]["improved"])
        self.assertTrue(report["techniques"]["SoftBlend"]["strict_improvement"])
        self.assertTrue(report["techniques"]["SoftBlend"]["spin_groups"]["logic0_out"]["improved"])
        self.assertGreater(
            report["techniques"]["N2"]["groups"]["logic0_out"]["active"]["hit_inside_window_pct"],
            report["techniques"]["N2"]["groups"]["logic0_out"]["off"]["hit_inside_window_pct"],
        )
        for direction in ("out", "in"):
            timing = report["techniques"]["N1"]["logic2_timing"][direction]
            self.assertLess(
                timing["processing_p99_us"],
                timing["minimum_prediction_lead_us"],
            )

    def test_rejects_fractional_pattern_memory_min_samples(self) -> None:
        manifest_path = self.write_runs()
        report_path = self.root / "pattern-memory-report.json"
        report = json.loads(report_path.read_text(encoding="utf-8"))
        report["min_samples"] = 100.9
        report_path.write_text(json.dumps(report), encoding="utf-8")

        with self.assertRaisesRegex(AcceptanceError, "min_samples must be an integer"):
            run_acceptance(manifest_path)

    def test_rejects_nonfinite_aggregate_pattern_memory_metrics(self) -> None:
        manifest_path = self.write_runs()
        report_path = self.root / "pattern-memory-report.json"
        report = json.loads(report_path.read_text(encoding="utf-8"))
        report["results"]["out_logic0"]["memory_p50_abs_error_us"] = float("nan")
        report_path.write_text(json.dumps(report), encoding="utf-8")

        result = run_acceptance(manifest_path)
        self.assertFalse(result["passed"])
        self.assertTrue(any(
            "memory_p50_abs_error_us must be a finite non-negative number" in failure
            for failure in result["failures"]
        ))

    def test_rejects_nonfinite_metrics_in_unpromoted_pattern_memory_node(self) -> None:
        manifest_path = self.write_runs()
        report_path = self.root / "pattern-memory-report.json"
        report = json.loads(report_path.read_text(encoding="utf-8"))
        report["node_results"]["out_logic0_node1"]["memory_p95_abs_error_us"] = float("nan")
        report_path.write_text(json.dumps(report), encoding="utf-8")

        result = run_acceptance(manifest_path)
        self.assertFalse(result["passed"])
        self.assertTrue(any(
            "out_logic0_node1: memory_p95_abs_error_us must be a finite non-negative number"
            in failure for failure in result["failures"]
        ))

    def test_acceptance_accepts_per_logic_replay_csv_sets(self) -> None:
        manifest_path = self.write_runs()
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))

        def split_csv(source_name: str, prefix: str, fieldnames: list[str]) -> list[str]:
            source = self.root / source_name
            with source.open("r", newline="", encoding="utf-8") as stream:
                rows = list(csv.DictReader(stream))
            outputs = []
            for logic in range(4):
                name = f"{prefix}-logic{logic}.csv"
                with (self.root / name).open("w", newline="", encoding="utf-8") as stream:
                    writer = csv.DictWriter(stream, fieldnames=fieldnames)
                    writer.writeheader()
                    writer.writerows(row for row in rows if int(row["logic"]) == logic)
                outputs.append(name)
            return outputs

        off_parts = split_csv("off.csv", "off", REPLAY_FIELDS)
        shadow_parts = split_csv("shadow.csv", "shadow", REPLAY_FIELDS)
        off_timing_parts = split_csv("off-timings.csv", "off-timing", TIMING_FIELDS)
        shadow_timing_parts = split_csv("shadow-timings.csv", "shadow-timing", TIMING_FIELDS)
        for technique in TECHNIQUE_LOGICS:
            manifest["techniques"][technique]["off"]["csv"] = off_parts
            manifest["techniques"][technique]["off"]["timings"] = off_timing_parts
            manifest["techniques"][technique]["shadow"]["csv"] = shadow_parts
            manifest["techniques"][technique]["shadow"]["timings"] = shadow_timing_parts
            manifest["techniques"][technique]["active"]["csv"] = split_csv(
                f"active-{technique}.csv", f"{technique}-active", REPLAY_FIELDS
            )
            manifest["techniques"][technique]["active"]["timings"] = split_csv(
                f"active-{technique}-timings.csv",
                f"{technique}-active-timing", TIMING_FIELDS
            )
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        report = run_acceptance(manifest_path)
        self.assertTrue(report["passed"], report["failures"])
        self.assertTrue(report["techniques"]["N1"]["off_shadow_bit_identical"])

    def test_acceptance_accepts_combined_replay_with_per_logic_timings(self) -> None:
        manifest_path = self.write_runs()
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))

        def split_timing(source_name: str, prefix: str) -> list[str]:
            with (self.root / source_name).open("r", newline="", encoding="utf-8") as stream:
                rows = list(csv.DictReader(stream))
            outputs = []
            for logic in range(4):
                name = f"{prefix}-logic{logic}.csv"
                with (self.root / name).open("w", newline="", encoding="utf-8") as stream:
                    writer = csv.DictWriter(stream, fieldnames=TIMING_FIELDS)
                    writer.writeheader()
                    writer.writerows(row for row in rows if int(row["logic"]) == logic)
                outputs.append(name)
            return outputs

        for technique in TECHNIQUE_LOGICS:
            manifest["techniques"][technique]["off"]["timings"] = split_timing(
                "off-timings.csv", f"{technique}-off-timing"
            )
            manifest["techniques"][technique]["shadow"]["timings"] = split_timing(
                "shadow-timings.csv", f"{technique}-shadow-timing"
            )
            manifest["techniques"][technique]["active"]["timings"] = split_timing(
                f"active-{technique}-timings.csv", f"{technique}-active-timing"
            )
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        report = run_acceptance(manifest_path)
        self.assertTrue(report["passed"])

    def test_reports_off_shadow_difference(self) -> None:
        report = run_acceptance(self.write_runs(shadow_mismatch=True))
        self.assertFalse(report["passed"])
        self.assertTrue(any("Off and Shadow" in failure for failure in report["failures"]))

    def test_reports_active_without_any_strict_improvement(self) -> None:
        report = run_acceptance(self.write_runs(no_improvement=True))
        self.assertFalse(report["passed"])
        self.assertTrue(any("did not improve" in failure for failure in report["failures"]))

    def test_reports_active_regression_with_metrics(self) -> None:
        report = run_acceptance(self.write_runs(active_regression=True))
        self.assertFalse(report["passed"])
        self.assertTrue(any("Active regressed" in failure for failure in report["failures"]))
        self.assertIn("logic2_in", report["techniques"]["N1"]["groups"])

    def test_reports_logic2_processing_at_or_above_prediction_lead(self) -> None:
        report = run_acceptance(self.write_runs(slow_logic2=True))
        self.assertFalse(report["passed"])
        self.assertTrue(any("processing p99" in failure for failure in report["failures"]))
        self.assertIn("error", report["techniques"]["N1"]["logic2_timing"])

    def test_rejects_pattern_memory_report_below_100_min_samples(self) -> None:
        manifest_path = self.write_runs()
        report_path = self.root / "pattern-memory-report.json"
        pm_report = json.loads(report_path.read_text(encoding="utf-8"))
        pm_report["min_samples"] = 99
        report_path.write_text(json.dumps(pm_report), encoding="utf-8")
        with self.assertRaisesRegex(AcceptanceError, "min_samples must be at least 100"):
            run_acceptance(manifest_path)

    def test_rejects_pattern_memory_aggregate_with_insufficient_paired_samples(self) -> None:
        manifest_path = self.write_runs()
        report_path = self.root / "pattern-memory-report.json"
        pm_report = json.loads(report_path.read_text(encoding="utf-8"))
        pm_report["results"]["out_logic0"]["paired_samples"] = 99
        report_path.write_text(json.dumps(pm_report), encoding="utf-8")
        report = run_acceptance(manifest_path)
        self.assertFalse(report["passed"])
        self.assertTrue(any("paired_samples below min_samples" in failure
                            for failure in report["failures"]))

    def test_rejects_eligible_prefix_node_with_insufficient_paired_samples(self) -> None:
        manifest_path = self.write_runs()
        report_path = self.root / "pattern-memory-report.json"
        pm_report = json.loads(report_path.read_text(encoding="utf-8"))
        pm_report["node_results"]["out_logic0_node0"]["paired_samples"] = 99
        report_path.write_text(json.dumps(pm_report), encoding="utf-8")
        report = run_acceptance(manifest_path)
        self.assertFalse(report["passed"])
        self.assertTrue(any("paired_samples below min_samples" in failure
                            for failure in report["failures"]))

    def test_accepts_unpromoted_prefix_nodes_without_regression(self) -> None:
        report = run_acceptance(self.write_runs())
        self.assertTrue(report["passed"], report["failures"])
        self.assertEqual(report["pattern_memory"]["eligible_prefix_node_count"], 1)
        self.assertEqual(report["pattern_memory"]["unpromoted_prefix_node_count"], 1)

    def test_rejects_pattern_memory_report_with_no_eligible_prefix_nodes(self) -> None:
        manifest_path = self.write_runs()
        report_path = self.root / "pattern-memory-report.json"
        pm_report = json.loads(report_path.read_text(encoding="utf-8"))
        for key in pm_report["node_promotion_eligible"]:
            pm_report["node_promotion_eligible"][key] = False
            pm_report["node_results"][key]["promotion_eligible"] = False
        report_path.write_text(json.dumps(pm_report), encoding="utf-8")
        report = run_acceptance(manifest_path)
        self.assertFalse(report["passed"])
        self.assertTrue(any("no eligible prefix node" in failure for failure in report["failures"]))

    def test_pattern_memory_active_must_change_production_deadline(self) -> None:
        manifest_path = self.write_runs()
        path = self.root / "active-PatternMemory.csv"
        with path.open("r", newline="", encoding="utf-8") as stream:
            rows = list(csv.DictReader(stream))
        for row in rows:
            row["eligible_deadline_us"] = "0"
        with path.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=REPLAY_FIELDS)
            writer.writeheader()
            writer.writerows(rows)
        report = run_acceptance(manifest_path)
        self.assertFalse(report["passed"])
        self.assertTrue(any(
            "PatternMemory: Active did not change Deadline" in failure
            for failure in report["failures"]
        ))

    def test_reports_active_change_in_non_applicable_logic(self) -> None:
        manifest_path = self.write_runs()
        active_path = self.root / "active-N5.csv"
        with active_path.open("r", newline="", encoding="utf-8") as stream:
            rows = list(csv.DictReader(stream))
        target = next(row for row in rows if row["logic"] == "0" and row["dir"] == "OUT")
        target["next_arrival_us"] = str(int(target["next_arrival_us"]) + 50)
        with active_path.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=REPLAY_FIELDS)
            writer.writeheader()
            writer.writerows(rows)

        timing_path = self.root / "active-N5-timings.csv"
        with timing_path.open("r", newline="", encoding="utf-8") as stream:
            timing_rows = list(csv.DictReader(stream))
        timing_target = next(
            row for row in timing_rows if row["logic"] == "0" and row["dir"] == "OUT"
        )
        timing_target["prearrival_coverage_us"] = "150"
        with timing_path.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=TIMING_FIELDS)
            writer.writeheader()
            writer.writerows(timing_rows)

        report = run_acceptance(manifest_path)
        self.assertFalse(report["passed"])
        self.assertTrue(any(
            "Active changed non-applicable Logic 0 OUT output" in failure
            for failure in report["failures"]
        ))
        self.assertTrue(any(
            "Active changed non-applicable Logic 0 OUT Spin Poll coverage" in failure
            for failure in report["failures"]
        ))

    def test_reports_active_spin_poll_suppression(self) -> None:
        manifest_path = self.write_runs()
        timing_path = self.root / "active-N3-timings.csv"
        with timing_path.open("r", newline="", encoding="utf-8") as stream:
            rows = list(csv.DictReader(stream))
        rows[0]["previous_forecast"] = "0"
        with timing_path.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=TIMING_FIELDS)
            writer.writeheader()
            writer.writerows(rows)
        report = run_acceptance(manifest_path)
        self.assertFalse(report["passed"])
        self.assertTrue(any(
            "Active changed Spin mode or forecast availability" in failure
            for failure in report["failures"]
        ))

    def test_reports_pattern_memory_replay_promotion_failure(self) -> None:
        manifest_path = self.write_runs()
        report_path = self.root / "pattern-memory-report.json"
        pm_report = json.loads(report_path.read_text(encoding="utf-8"))
        pm_report["promotion_eligible"]["out_logic0"] = False
        pm_report["results"]["out_logic0"]["memory_p95_abs_error_us"] = 400
        report_path.write_text(json.dumps(pm_report), encoding="utf-8")
        report = run_acceptance(manifest_path)
        self.assertFalse(report["passed"])
        self.assertTrue(any("Pattern Memory" in failure for failure in report["failures"]))
        self.assertIn("out_logic0", report["pattern_memory"]["aggregate_promotion_eligible"])
        self.assertEqual(
            report["pattern_memory"]["aggregate_results"]["out_logic0"]["memory_p95_abs_error_us"],
            400,
        )

    def test_rejects_pattern_memory_report_training_order_mismatch(self) -> None:
        manifest_path = self.write_runs()
        report_path = self.root / "pattern-memory-report.json"
        pm_report = json.loads(report_path.read_text(encoding="utf-8"))
        pm_report["training_session_order"] = ["other-order.bin"]
        report_path.write_text(json.dumps(pm_report), encoding="utf-8")
        with self.assertRaisesRegex(AcceptanceError, "training session order"):
            run_acceptance(manifest_path)

    def test_rejects_pattern_memory_baseline_sidecar_hash_mismatch(self) -> None:
        manifest_path = self.write_runs()
        (self.root / "pm-test-a-baseline.csv").write_text(
            "changed after replay", encoding="utf-8"
        )
        with self.assertRaisesRegex(AcceptanceError, "baseline sidecar SHA-256"):
            run_acceptance(manifest_path)

    def test_rejects_pattern_memory_report_hash_mismatch(self) -> None:
        manifest_path = self.write_runs()
        (self.root / "pm-test-a.bin").write_bytes(b"changed-after-replay")
        with self.assertRaisesRegex(AcceptanceError, "test SHA-256"):
            run_acceptance(manifest_path)

    def test_rejects_duplicate_pattern_memory_training_trace_content(self) -> None:
        manifest_path = self.write_runs()
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        (self.root / "pm-train-copy.bin").write_bytes(
            (self.root / "pm-train.bin").read_bytes()
        )
        manifest["pattern_memory"]["train_traces"].append("pm-train-copy.bin")
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        with self.assertRaisesRegex(AcceptanceError, "train_traces contains duplicate"):
            run_acceptance(manifest_path)

    def test_rejects_duplicate_pattern_memory_test_trace_content(self) -> None:
        manifest_path = self.write_runs()
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        (self.root / "pm-test-copy.bin").write_bytes(
            (self.root / "pm-test-a.bin").read_bytes()
        )
        duplicate_sidecar = self.root / "pm-test-copy-baseline.csv"
        duplicate_sidecar.write_text(
            "session_id,flow_id,direction,logic,timestamp_us,baseline_deadline_us\\n"
            "pm-test-copy.bin,00000001,OUT,0,1000,2000\\n"
            "#GBPM_BASELINE_FOOTER,1,0\\n",
            encoding="utf-8",
        )
        manifest["pattern_memory"]["test_traces"].append("pm-test-copy.bin")
        manifest["pattern_memory"]["baseline_sidecars"].append(duplicate_sidecar.name)
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        with self.assertRaisesRegex(AcceptanceError, "test_traces contains duplicate"):
            run_acceptance(manifest_path)

    def test_rejects_missing_logic_direction(self) -> None:
        with self.assertRaisesRegex(AcceptanceError, "missing Logic/direction groups"):
            run_acceptance(self.write_runs(omit_group=(3, "IN")))

    def test_n2_active_may_change_window_but_not_forecast(self) -> None:
        manifest_path = self.write_runs()
        path = self.root / "active-N2.csv"
        with path.open("r", newline="", encoding="utf-8") as stream:
            rows = list(csv.DictReader(stream))
        rows[0]["next_arrival_us"] = str(int(rows[0]["next_arrival_us"]) + 1)
        with path.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=REPLAY_FIELDS)
            writer.writeheader()
            writer.writerows(rows)
        report = run_acceptance(manifest_path)
        self.assertFalse(report["passed"])
        self.assertTrue(any("N2 may adjust Window only" in failure for failure in report["failures"]))

    def test_n3_active_may_change_spin_end_not_forecast_or_window(self) -> None:
        manifest_path = self.write_runs()
        path = self.root / "active-N3.csv"
        with path.open("r", newline="", encoding="utf-8") as stream:
            rows = list(csv.DictReader(stream))
        rows[0]["window_us"] = str(int(rows[0]["window_us"]) + 1)
        with path.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=REPLAY_FIELDS)
            writer.writeheader()
            writer.writerows(rows)
        report = run_acceptance(manifest_path)
        self.assertFalse(report["passed"])
        self.assertTrue(any("N3 is Spin-End only" in failure for failure in report["failures"]))

    def test_rejects_timing_csv_without_spin_poll_columns(self) -> None:
        manifest_path = self.write_runs()
        path = self.root / "off-timings.csv"
        with path.open("r", newline="", encoding="utf-8") as stream:
            rows = list(csv.DictReader(stream))
        legacy_fields = ["session", "flow", "dir", "logic", "process_us"]
        with path.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=legacy_fields)
            writer.writeheader()
            writer.writerows({key: row[key] for key in legacy_fields} for row in rows)
        report = run_acceptance(manifest_path)
        self.assertFalse(report["passed"])
        self.assertTrue(any("missing timing columns" in failure for failure in report["failures"]))

    def test_gbtr_source_identity_matches_replay_nonmonotonic_drop_policy(self) -> None:
        path = self.root / "tracker-policy.gbtr"
        header = struct.pack("<IHHIIQQ", 0x52544247, 1, 32, 20, 0, 0, 0)
        timestamps = (1000, 1000, 900, 1100)
        records = [
            struct.pack("<QIIBBH", timestamp, 77, 64, 0, 17, 0)
            for timestamp in timestamps
        ]
        footer = struct.pack("<IIQQ", 0x46544247, 24, len(records), 0)
        path.write_bytes(header + b"".join(records) + footer)

        identities = read_gbtr_packet_identity(path)
        self.assertEqual(identities, {(77, 0, 1000): 1, (77, 0, 1100): 1})

    def test_accepts_gbtr_v1_extended_header_and_record_bytes(self) -> None:
        manifest_path = self.write_runs()
        path = self.root / "test-a.gbtr"
        header = struct.pack("<IHHIIQQ", 0x52544247, 1, 40, 24, 0, 0, 0)
        records = []
        for direction in (0, 1):
            flow_id = 100 + 1 * 100 + direction
            for timestamp in (1000, 2000, 3000):
                records.append(
                    struct.pack("<QIIBBH", timestamp, flow_id, 64, direction, 17, 0)
                    + b"RECD"
                )
        footer = struct.pack("<IIQQ", 0x46544247, 24, len(records), 0)
        path.write_bytes(header + b"HEADER!!" + b"".join(records) + footer)
        report = run_acceptance(manifest_path)
        self.assertTrue(report["passed"], report["failures"])

    def test_rejects_non_gbtr_bytes_in_session_manifest(self) -> None:
        (self.root / "test-a.gbtr").write_bytes(b"not-a-production-trace")
        with self.assertRaisesRegex(AcceptanceError, "GBTR header"):
            run_acceptance(self.write_runs())

    def test_rejects_gbtr_capture_with_dropped_records(self) -> None:
        path = self.root / "test-a.gbtr"
        raw = path.read_bytes()
        footer = struct.pack("<IIQQ", 0x46544247, 24, 6, 1)
        path.write_bytes(raw[:-24] + footer)
        with self.assertRaisesRegex(AcceptanceError, "dropped records"):
            run_acceptance(self.write_runs())

    def test_rejects_replay_rows_not_present_in_source_gbtr(self) -> None:
        manifest_path = self.write_runs()
        path = self.root / "off.csv"
        with path.open("r", newline="", encoding="utf-8") as stream:
            rows = list(csv.DictReader(stream))
        rows[0]["timestamp_us"] = str(int(rows[0]["timestamp_us"]) + 7)
        with path.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=REPLAY_FIELDS)
            writer.writeheader()
            writer.writerows(rows)
        with self.assertRaisesRegex(AcceptanceError, "does not match its GBTR source"):
            run_acceptance(manifest_path)

    def test_rejects_train_test_hash_overlap(self) -> None:
        manifest_path = self.write_runs()
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        manifest["test_traces"][0] = manifest["train_traces"][0]
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        with self.assertRaisesRegex(AcceptanceError, "overlap"):
            run_acceptance(manifest_path)

    def test_rejects_duplicate_training_session_hash(self) -> None:
        manifest_path = self.write_runs()
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        manifest["train_traces"] = ["train.gbtr", "train.gbtr"]
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        with self.assertRaisesRegex(AcceptanceError, "train_traces contains duplicate"):
            run_acceptance(manifest_path)

    def test_rejects_fewer_than_two_unseen_sessions(self) -> None:
        manifest_path = self.write_runs()
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        manifest["test_traces"] = ["test-a.gbtr"]
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        with self.assertRaisesRegex(AcceptanceError, "at least two"):
            run_acceptance(manifest_path)


if __name__ == "__main__":
    unittest.main()
