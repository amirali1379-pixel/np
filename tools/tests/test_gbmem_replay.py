from __future__ import annotations

import csv
import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from tools.tests.test_gbmem_format import write_trace
from tools.gbmem_replay import main


class PatternMemoryReplayTests(unittest.TestCase):
    def test_replay_requires_disjoint_sessions_and_real_baseline_sidecar(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            train_a = root / "train-a.bin"
            train_b = root / "train-b.bin"
            test_trace = root / "test-c.bin"
            write_trace(train_a, 0)
            write_trace(train_b, 1)
            write_trace(test_trace, 2)

            sidecar = root / "test-c-baseline.csv"
            rows = []
            for flow in range(1, 4):
                base = 1_000_000 + 2 * 10_000_000 + flow * 100_000
                rows.extend([
                    ["test-c.bin", f"{flow:08x}", "OUT", "0", str(base), str(base + 1_000)],
                    ["test-c.bin", f"{flow:08x}", "OUT", "0", str(base + 1_000), str(base + 3_000)],
                    ["test-c.bin", f"{flow:08x}", "OUT", "0", str(base + 3_000), ""],
                ])
            with sidecar.open("w", newline="", encoding="utf-8") as stream:
                writer = csv.writer(stream)
                writer.writerow(["session_id", "flow_id", "direction", "logic",
                                 "timestamp_us", "baseline_deadline_us"])
                writer.writerows(rows)
                writer.writerow(["#GBPM_BASELINE_FOOTER", len(rows), 0])

            report_path = root / "replay.json"
            argv = [
                "gbmem_replay.py", "--train", str(train_a), str(train_b),
                "--test", str(test_trace), "--baseline-csv", str(sidecar),
                "--report", str(report_path), "--min-samples", "100",
            ]
            with patch("sys.argv", argv):
                self.assertEqual(main(), 0)
            report = json.loads(report_path.read_text(encoding="utf-8"))
            self.assertTrue(report["sessions_disjoint"])
            self.assertEqual(report["training_sessions"], ["train-a.bin", "train-b.bin"])
            self.assertEqual(report["test_sessions"], ["test-c.bin"])
            self.assertEqual(report["training_session_order"], ["train-a.bin", "train-b.bin"])
            self.assertEqual(set(report["training_session_sha256"]), {"train-a.bin", "train-b.bin"})
            self.assertEqual(set(report["test_session_sha256"]), {"test-c.bin"})
            self.assertEqual(
                report["baseline_sidecar_sha256"],
                {"test-c-baseline.csv": hashlib.sha256(sidecar.read_bytes()).hexdigest()},
            )
            self.assertFalse(report["promotion_eligible"]["out_logic0"])

    def test_unpaired_memory_misses_are_counted_and_block_promotion(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            train_a, train_b = root / "train-a.bin", root / "train-b.bin"
            test_trace = root / "test-slow.bin"
            def write_training_pattern(path, session_offset):
                training_records = []
                for flow in range(1, 4):
                    base = 2_000_000 + session_offset * 1_000_000 + flow * 100_000
                    training_records.extend([
                        (base, flow, 100, 0, 17, 0),
                        (base + 5_000, flow, 100, 0, 17, 0),
                        (base + 15_000, flow, 100, 0, 17, 0),
                    ])
                with path.open("wb") as stream:
                    from tools.tests.test_gbmem_format import (
                        GBTR_HEADER, GBTR_RECORD, GBTR_FOOTER,
                        GBTR_MAGIC, GBTR_FOOTER_MAGIC,
                    )
                    training_records.sort()
                    stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                                  GBTR_RECORD.size, 0, 0, 0))
                    for record in training_records:
                        stream.write(GBTR_RECORD.pack(*record))
                    stream.write(GBTR_FOOTER.pack(GBTR_FOOTER_MAGIC,
                                                  GBTR_FOOTER.size, len(training_records), 0))

            write_training_pattern(train_a, 0)
            write_training_pattern(train_b, 1)
            records = []
            for flow in range(1, 4):
                base = 4_000_000 + flow * 100_000
                records.extend([
                    (base, flow, 100, 0, 17, 0),
                    (base + 5_000, flow, 100, 0, 17, 0),
                    (base + 25_000, flow, 100, 0, 17, 0),
                ])
            with test_trace.open("wb") as stream:
                from tools.tests.test_gbmem_format import (
                    GBTR_HEADER, GBTR_RECORD, GBTR_FOOTER,
                    GBTR_MAGIC, GBTR_FOOTER_MAGIC,
                )
                records.sort()
                stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                              GBTR_RECORD.size, 0, 0, 0))
                for record in records:
                    stream.write(GBTR_RECORD.pack(*record))
                stream.write(GBTR_FOOTER.pack(GBTR_FOOTER_MAGIC,
                                              GBTR_FOOTER.size, len(records), 0))
            sidecar = root / "test-slow-baseline.csv"
            with sidecar.open("w", newline="", encoding="utf-8") as stream:
                writer = csv.writer(stream)
                writer.writerow(["session_id", "flow_id", "direction", "logic",
                                 "timestamp_us", "baseline_deadline_us"])
                for timestamp, flow, *_ in records:
                    writer.writerow(["test-slow.bin", f"{flow:08x}", "OUT",
                                     "0", str(timestamp), ""])
                writer.writerow(["#GBPM_BASELINE_FOOTER", len(records), 0])
            report_path = root / "replay.json"
            argv = [
                "gbmem_replay.py", "--train", str(train_a), str(train_b),
                "--test", str(test_trace), "--baseline-csv", str(sidecar),
                "--report", str(report_path), "--min-samples", "1",
                "--tolerance-us", "1000",
            ]
            with patch("sys.argv", argv):
                self.assertEqual(main(), 0)
            report = json.loads(report_path.read_text(encoding="utf-8"))
            result = report["results"]["out_logic0"]
            self.assertGreater(result["memory_misses"], result["baseline_misses"])
            self.assertFalse(result["promotion_eligible"])

    def test_replay_aggregates_all_logic_direction_groups_across_sessions(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            from tools.tests.test_gbmem_format import (
                GBTR_HEADER, GBTR_RECORD, GBTR_FOOTER,
                GBTR_MAGIC, GBTR_FOOTER_MAGIC,
            )

            def write_stable_duplex_trace(path, session_index):
                records = []
                for direction in (0, 1):
                    for flow in range(1, 101):
                        base = 1_000_000 + session_index * 10_000_000 + flow * 100_000
                        for timestamp in (base, base + 1_000):
                            records.append((timestamp, flow, 100, direction, 17, 0))
                records.sort()
                with path.open("wb") as stream:
                    stream.write(GBTR_HEADER.pack(
                        GBTR_MAGIC, 1, GBTR_HEADER.size, GBTR_RECORD.size, 0, 0, 0
                    ))
                    for record in records:
                        stream.write(GBTR_RECORD.pack(*record))
                    stream.write(GBTR_FOOTER.pack(
                        GBTR_FOOTER_MAGIC, GBTR_FOOTER.size, len(records), 0
                    ))

            train_a, train_b = root / "train-a.bin", root / "train-b.bin"
            write_stable_duplex_trace(train_a, 0)
            write_stable_duplex_trace(train_b, 1)
            test_traces = []
            sidecars = []
            for logic in range(4):
                session_index = logic + 2
                trace = root / f"heldout-logic{logic}.bin"
                write_stable_duplex_trace(trace, session_index)
                test_traces.append(trace)
                sidecar = root / f"heldout-logic{logic}-baseline.csv"
                rows = []
                for direction in (0, 1):
                    direction_name = "OUT" if direction == 0 else "IN"
                    for flow in range(1, 101):
                        base = 1_000_000 + session_index * 10_000_000 + flow * 100_000
                        for timestamp in (base, base + 1_000):
                            rows.append([
                                trace.name, f"{flow:08x}", direction_name,
                                str(logic), str(timestamp), str(timestamp - 5_000),
                            ])
                with sidecar.open("w", newline="", encoding="utf-8") as stream:
                    writer = csv.writer(stream)
                    writer.writerow(["session_id", "flow_id", "direction", "logic",
                                     "timestamp_us", "baseline_deadline_us"])
                    writer.writerows(rows)
                    writer.writerow(["#GBPM_BASELINE_FOOTER", len(rows), 0])
                sidecars.append(sidecar)

            report_path = root / "all-logic-replay.json"
            argv = [
                "gbmem_replay.py", "--train", str(train_a), str(train_b),
                "--test", *[str(path) for path in test_traces],
                "--baseline-csv", *[str(path) for path in sidecars],
                "--report", str(report_path), "--min-samples", "100",
            ]
            with patch("sys.argv", argv):
                self.assertEqual(main(), 0)
            report = json.loads(report_path.read_text(encoding="utf-8"))
            self.assertEqual(set(report["promotion_eligible"]), {
                "out_logic0", "in_logic0", "out_logic1", "in_logic1",
                "out_logic2", "in_logic2", "out_logic3", "in_logic3",
            })
            self.assertTrue(
                all(report["promotion_eligible"].values()),
                report["promotion_eligible"],
            )
            self.assertEqual(len(report["test_session_sha256"]), 4)
            self.assertEqual(len(report["baseline_sidecar_sha256"]), 4)
            self.assertEqual(report["min_samples"], 100)
            self.assertTrue(any(report["node_promotion_eligible"].values()))
            self.assertTrue(all(
                result["paired_samples"] >= 100
                for result in report["results"].values()
            ))

    def test_replay_rejects_multiple_logic_rows_for_one_packet(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            train_a, train_b, test_trace = root / "a.bin", root / "b.bin", root / "c.bin"
            write_trace(train_a, 0)
            write_trace(train_b, 1)
            write_trace(test_trace, 2)
            sidecar = root / "c-baseline.csv"
            with sidecar.open("w", newline="", encoding="utf-8") as stream:
                writer = csv.writer(stream)
                writer.writerow(["session_id", "flow_id", "direction", "logic",
                                 "timestamp_us", "baseline_deadline_us"])
                writer.writerow(["c.bin", "00000001", "OUT", "0", "1100000", "1101000"])
                writer.writerow(["c.bin", "00000001", "OUT", "1", "1100000", "1101000"])
                writer.writerow(["#GBPM_BASELINE_FOOTER", 2, 0])
            argv = [
                "gbmem_replay.py", "--train", str(train_a), str(train_b),
                "--test", str(test_trace), "--baseline-csv", str(sidecar),
                "--report", str(root / "replay.json"),
            ]
            with patch("sys.argv", argv), self.assertRaises(SystemExit):
                main()

    def test_replay_rejects_incomplete_baseline_packet_coverage(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            train_a, train_b, test_trace = root / "a.bin", root / "b.bin", root / "c.bin"
            write_trace(train_a, 0)
            write_trace(train_b, 1)
            write_trace(test_trace, 2)
            sidecar = root / "c-baseline.csv"
            with sidecar.open("w", newline="", encoding="utf-8") as stream:
                writer = csv.writer(stream)
                writer.writerow(["session_id", "flow_id", "direction", "logic",
                                 "timestamp_us", "baseline_deadline_us"])
                writer.writerow(["c.bin", "00000001", "OUT", "0", "1100000", "1101000"])
                writer.writerow(["#GBPM_BASELINE_FOOTER", 1, 0])
            argv = [
                "gbmem_replay.py", "--train", str(train_a), str(train_b),
                "--test", str(test_trace), "--baseline-csv", str(sidecar),
                "--report", str(root / "replay.json"),
            ]
            with patch("sys.argv", argv), self.assertRaises(SystemExit):
                main()

    def test_replay_rejects_missing_sidecar_footer(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            train_a, train_b, test_trace = (root / "a.bin", root / "b.bin", root / "c.bin")
            for i, path in enumerate((train_a, train_b, test_trace)):
                write_trace(path, i)
            sidecar = root / "c-baseline.csv"
            sidecar.write_text(
                "session_id,flow_id,direction,logic,timestamp_us,baseline_deadline_us\n"
                "c.bin,00000001,OUT,0,1000,2000\n", encoding="utf-8"
            )
            argv = [
                "gbmem_replay.py", "--train", str(train_a), str(train_b),
                "--test", str(test_trace), "--baseline-csv", str(sidecar),
                "--report", str(root / "out.json"),
            ]
            with patch("sys.argv", argv), self.assertRaises(SystemExit):
                main()


if __name__ == "__main__":
    unittest.main()
