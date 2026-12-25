from __future__ import annotations

import csv
import json
import tempfile
import unittest
from pathlib import Path

from tools.gamebubble_t13_acceptance import AcceptanceError, run_acceptance


REPLAY_FIELDS = [
    "session", "flow", "dir", "logic", "pos_in_burst", "timestamp_us",
    "actual_interval_us", "next_arrival_us", "eligible_deadline_us", "window_us",
]
TIMING_FIELDS = [
    "session", "flow", "dir", "logic", "process_us", "spin_mode",
    "previous_forecast", "prearrival_coverage_us",
]


class T13AcceptanceTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)
        (self.root / "train.gbtr").write_bytes(b"train-session")
        (self.root / "test-a.gbtr").write_bytes(b"unseen-session-a")
        (self.root / "test-b.gbtr").write_bytes(b"unseen-session-b")

    def tearDown(self) -> None:
        self.temp.cleanup()

    def write_runs(self, *, active_regression: bool = False,
                   no_improvement: bool = False,
                   shadow_mismatch: bool = False,
                   slow_logic2: bool = False,
                   omit_group: tuple[int, str] | None = None) -> Path:
        off_rows: list[dict[str, int | str]] = []
        shadow_rows: list[dict[str, int | str]] = []
        active_rows: list[dict[str, int | str]] = []
        for session in (1, 2):
            for logic in range(4):
                for direction in ("OUT", "IN"):
                    if omit_group == (logic, direction):
                        continue
                    for position, timestamp in enumerate((1000, 2000, 3000), 1):
                        actual_interval = 0 if position == 1 else 1000
                        predicted = 1000
                        if logic == 0 and direction == "OUT" and position < 3:
                            predicted = 1100
                        if no_improvement:
                            active_predicted = predicted
                        elif active_regression and logic == 1 and direction == "IN" and position < 3:
                            active_predicted = 1200
                        elif logic == 0 and direction == "OUT" and position < 3:
                            active_predicted = 1000
                        else:
                            active_predicted = predicted
                        next_off = timestamp + predicted if position < 3 else 0
                        next_active = timestamp + active_predicted if position < 3 else 0
                        base = {
                            "session": session,
                            "flow": str(100 + logic * 2 + (direction == "IN")),
                            "dir": direction, "logic": logic, "pos_in_burst": position,
                            "timestamp_us": timestamp, "actual_interval_us": actual_interval,
                            "eligible_deadline_us": 0, "window_us": 10,
                        }
                        off_rows.append({**base, "next_arrival_us": next_off})
                        shadow_rows.append({**base, "next_arrival_us": next_off})
                        active_rows.append({**base, "next_arrival_us": next_active})
        if shadow_mismatch:
            shadow_rows[0]["next_arrival_us"] = int(shadow_rows[0]["next_arrival_us"]) + 1

        def write_replay(name: str, rows: list[dict[str, int | str]]) -> str:
            path = self.root / name
            with path.open("w", newline="", encoding="utf-8") as stream:
                writer = csv.DictWriter(stream, fieldnames=REPLAY_FIELDS)
                writer.writeheader()
                writer.writerows(rows)
            return name

        off_path = write_replay("off.csv", off_rows)
        shadow_path = write_replay("shadow.csv", shadow_rows)
        active_path = write_replay("active.csv", active_rows)
        timing_path = self.root / "active-timings.csv"
        with timing_path.open("w", newline="", encoding="utf-8") as stream:
            writer = csv.DictWriter(stream, fieldnames=TIMING_FIELDS)
            writer.writeheader()
            for row in active_rows:
                process = 2000 if slow_logic2 and int(row["logic"]) == 2 else 10
                writer.writerow({
                    "session": row["session"], "flow": row["flow"],
                    "dir": row["dir"], "logic": row["logic"],
                    "process_us": process, "spin_mode": 0,
                    "previous_forecast": 0, "prearrival_coverage_us": 0,
                })
        manifest = {
            "train_traces": ["train.gbtr"],
            "test_traces": ["test-a.gbtr", "test-b.gbtr"],
            "techniques": {
                "N1": {
                    "off": {"csv": off_path},
                    "shadow": {"csv": shadow_path},
                    "active": {"csv": active_path, "timings": "active-timings.csv"},
                }
            },
        }
        manifest_path = self.root / "manifest.json"
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        return manifest_path

    def test_acceptance_passes_held_out_sessions(self) -> None:
        report = run_acceptance(self.write_runs())
        self.assertTrue(report["passed"])
        self.assertEqual(report["held_out_test_sessions"], 2)
        self.assertTrue(report["techniques"]["N1"]["off_shadow_bit_identical"])
        self.assertTrue(report["techniques"]["N1"]["strict_improvement"])
        for direction in ("out", "in"):
            timing = report["techniques"]["N1"]["logic2_timing"][direction]
            self.assertLess(
                timing["processing_p99_us"],
                timing["minimum_prediction_lead_us"],
            )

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

        for mode in ("off", "shadow", "active"):
            manifest["techniques"]["N1"][mode]["csv"] = split_csv(
                f"{mode}.csv", mode, REPLAY_FIELDS
            )
        manifest["techniques"]["N1"]["active"]["timings"] = split_csv(
            "active-timings.csv", "active-timing", TIMING_FIELDS
        )
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        report = run_acceptance(manifest_path)
        self.assertTrue(report["passed"])
        self.assertTrue(report["techniques"]["N1"]["off_shadow_bit_identical"])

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
        self.assertIn("logic1_in", report["techniques"]["N1"]["groups"])

    def test_reports_logic2_processing_at_or_above_prediction_lead(self) -> None:
        report = run_acceptance(self.write_runs(slow_logic2=True))
        self.assertFalse(report["passed"])
        self.assertTrue(any("processing p99" in failure for failure in report["failures"]))
        self.assertIn("error", report["techniques"]["N1"]["logic2_timing"])

    def test_rejects_missing_logic_direction(self) -> None:
        with self.assertRaisesRegex(AcceptanceError, "no scored predictions"):
            run_acceptance(self.write_runs(omit_group=(3, "IN")))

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
