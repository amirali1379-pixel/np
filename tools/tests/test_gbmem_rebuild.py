from __future__ import annotations

import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from tools.gbmem_rebuild import main
import tools.gbmem_format as gbmem_format
from tools.gbmem_format import GBPM_NODE_V5, GBTR_FOOTER, build_database, load_database, save_database
from tools.tests.test_gbmem_format import write_trace, write_trace_with_drops


def _write_legacy_database(db, path: Path, version: int = 5) -> None:
    original_version = gbmem_format.GBPM_VERSION
    original_node = gbmem_format.GBPM_NODE
    original_writer = gbmem_format._node_to_bytes
    try:
        gbmem_format.GBPM_VERSION = version
        gbmem_format.GBPM_NODE = GBPM_NODE_V5
        gbmem_format._node_to_bytes = lambda node: GBPM_NODE_V5.pack(
            *node.children, node.p10, node.p50, node.p90,
            node.bursts, node.sessions, node.sample_count, node.flags,
        )
        gbmem_format.save_database(db, path)
    finally:
        gbmem_format.GBPM_VERSION = original_version
        gbmem_format.GBPM_NODE = original_node
        gbmem_format._node_to_bytes = original_writer


class PatternMemoryRebuildTests(unittest.TestCase):
    def test_incremental_batch_merge_and_retry_are_idempotent(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            old_traces = [root / "old-a.bin", root / "old-b.bin"]
            for index, path in enumerate(old_traces):
                write_trace(path, index)
            old_db = build_database(old_traces, min_bursts=5, min_sessions=2)
            old_db.processed_trace_hashes = sorted(
                hashlib.sha256(path.read_bytes()).hexdigest()
                for path in old_traces
            )
            database_path = root / "traffic-memory.gbpm"
            _write_legacy_database(old_db, database_path, 5)
            legacy_bytes = database_path.read_bytes()

            new_trace = root / "cycle-0003.bin"
            write_trace(new_trace, 2)
            manifest = root / "cycle.consumed.tsv"
            argv = [
                "gbmem_rebuild.py", str(new_trace),
                "--merge-database", str(database_path),
                "--output", str(database_path),
                "--consumed-manifest", str(manifest),
                "--require-complete-traces", "--require-training-data",
            ]
            with patch("sys.argv", argv):
                self.assertEqual(main(), 0)
            merged = load_database(database_path)
            self.assertEqual(merged.training_session_count, 3)
            backup = database_path.with_name(database_path.name + ".v5.bak")
            self.assertEqual(backup.read_bytes(), legacy_bytes)
            self.assertEqual(len(merged.processed_trace_hashes), 3)
            manifest_lines = manifest.read_text(encoding="utf-8").splitlines()
            self.assertEqual(manifest_lines[0], "GBPM-CONSUMED-V1")
            self.assertIn(
                f"consumed\t{new_trace.resolve()}\t{hashlib.sha256(new_trace.read_bytes()).hexdigest()}",
                manifest_lines,
            )
            root_slot = ((0 * 256 + 17) * 16) + 6
            self.assertEqual(merged.nodes[merged.roots[root_slot]].sample_count, 16)

            before_retry = database_path.read_bytes()
            node_count_before = len(load_database(database_path).nodes)
            file_size_before = database_path.stat().st_size
            for retry_index in range(5):
                duplicate = root / f"retry-after-crash-{retry_index}.bin"
                duplicate.write_bytes(new_trace.read_bytes())
                retry_manifest = root / f"retry-{retry_index}.consumed.tsv"
                retry_argv = [
                    "gbmem_rebuild.py", str(duplicate),
                    "--merge-database", str(database_path),
                    "--output", str(database_path),
                    "--consumed-manifest", str(retry_manifest),
                    "--require-complete-traces", "--require-training-data",
                ]
                with patch("sys.argv", retry_argv):
                    self.assertEqual(main(), 0)
                self.assertEqual(database_path.read_bytes(), before_retry)
                self.assertEqual(database_path.stat().st_size, file_size_before)
                retried = load_database(database_path)
                self.assertEqual(len(retried.nodes), node_count_before)
                self.assertEqual(retried.training_session_count, 3)
                self.assertEqual(backup.read_bytes(), legacy_bytes)
                retry_lines = retry_manifest.read_text(encoding="utf-8").splitlines()
                self.assertEqual(len(retry_lines), 2)
                self.assertTrue(retry_lines[1].startswith("duplicate\t"))
                self.assertIn(
                    hashlib.sha256(duplicate.read_bytes()).hexdigest(),
                    retry_lines[1],
                )

    def test_footerless_capture_is_recovered_and_incrementally_merged(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            previous_traces = [root / "old-a.bin", root / "old-b.bin"]
            for index, path in enumerate(previous_traces):
                write_trace(path, index)
            previous = build_database(previous_traces, min_bursts=5, min_sessions=2)
            previous.processed_trace_hashes = sorted(
                hashlib.sha256(path.read_bytes()).hexdigest()
                for path in previous_traces
            )
            database = root / "memory.gbpm"
            save_database(previous, database)

            interrupted = root / "traffic-trace-cycle-0004.bin"
            write_trace(interrupted, 2)
            interrupted.write_bytes(interrupted.read_bytes()[:-GBTR_FOOTER.size])
            archive = root / "archive"
            archive.mkdir()
            quota_overflow = archive / "traffic-trace-quota-overflow.bin"
            with quota_overflow.open("wb") as stream:
                stream.truncate(513 * 1024 * 1024)
            candidate = root / "memory.gbpm.training-candidate"
            manifest = root / "consumed.tsv"
            quarantine = root / "quarantine"
            argv = [
                "gbmem_rebuild.py",
                "--output", str(candidate),
                "--gap-split-us", "200000",
                "--min-bursts", "5",
                "--min-sessions", "2",
                "--max-cv-permille", "500",
                "--decay-permille", "500",
                "--require-training-data",
                "--consumed-manifest", str(manifest),
                "--quarantine-directory", str(quarantine),
                "--merge-database", str(database),
                str(quota_overflow), str(interrupted),
            ]
            with patch("sys.argv", argv):
                self.assertEqual(main(), 0)
            merged = load_database(candidate)
            self.assertEqual(len(merged.processed_trace_hashes), 3)
            self.assertEqual(merged.training_session_count, 3)
            recovery_path = candidate.with_suffix(candidate.suffix + ".recovered.json")
            recovery = json.loads(recovery_path.read_text(encoding="utf-8"))
            self.assertEqual(recovery["recovered_sessions"], [interrupted.name])
            self.assertEqual(len(recovery["rejected_sessions"]), 1)
            self.assertEqual(recovery["rejected_sessions"][0]["trace"],
                             quota_overflow.name)
            self.assertFalse(quota_overflow.exists())
            self.assertTrue((quarantine / quota_overflow.name).exists())
            self.assertTrue(interrupted.exists())

    def test_unreadable_trace_is_quarantined_and_valid_traces_train(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            good = [root / "good-a.bin", root / "good-b.bin"]
            for index, path in enumerate(good):
                write_trace(path, index)
            corrupt = root / "corrupt.bin"
            corrupt.write_bytes(b"not-a-GBTR-file")
            dropped = root / "dropped-over-one-percent.bin"
            write_trace_with_drops(dropped, 9, 1)
            quarantine = root / "quarantine"
            output = root / "memory.gbpm"
            manifest = root / "consumed.tsv"
            argv = [
                "gbmem_rebuild.py", *(str(path) for path in [*good, corrupt, dropped]),
                "--output", str(output),
                "--consumed-manifest", str(manifest),
                "--quarantine-directory", str(quarantine),
                "--require-training-data",
            ]
            with patch("sys.argv", argv):
                self.assertEqual(main(), 0)
            self.assertFalse(corrupt.exists())
            self.assertFalse(dropped.exists())
            self.assertTrue((quarantine / corrupt.name).is_file())
            self.assertTrue((quarantine / dropped.name).is_file())
            lines = manifest.read_text(encoding="utf-8").splitlines()
            self.assertEqual(len(lines), 3)
            self.assertTrue(all(line.startswith("consumed\t") for line in lines[1:]))
            recovery_path = output.with_suffix(output.suffix + ".recovered.json")
            recovery = json.loads(recovery_path.read_text(encoding="utf-8"))
            dropped_status = [
                item for item in recovery["rejected_sessions"]
                if item["trace"] == dropped.name
            ]
            self.assertEqual(len(dropped_status), 1)
            self.assertIn("exceeds 1.000%", dropped_status[0]["reason"])

    def test_compact_database_does_not_claim_to_contain_raw_retraining_samples(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = [root / "session-a.bin", root / "session-b.bin"]
            for index, path in enumerate(traces):
                write_trace(path, index)
            source_db = build_database(traces, min_bursts=5, min_sessions=2)
            source_path = root / "source.gbpm"
            save_database(source_db, source_path)
            output = root / "rebuilt.gbpm"
            argv = [
                "gbmem_rebuild.py", "--from-database", str(source_path),
                "--output", str(output),
            ]
            with patch("sys.argv", argv), self.assertRaises(SystemExit):
                main()
            self.assertFalse(output.exists())

    def test_rebuild_writes_valid_empty_database_when_no_burst_is_eligible(self):
        from tools.gbmem_format import (
            GBTR_HEADER, GBTR_RECORD, GBTR_FOOTER,
            GBTR_MAGIC, GBTR_FOOTER_MAGIC,
        )
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            trace = root / "single-packet-session.bin"
            with trace.open("wb") as stream:
                stream.write(GBTR_HEADER.pack(
                    GBTR_MAGIC, 1, GBTR_HEADER.size, GBTR_RECORD.size, 0, 0, 0))
                stream.write(GBTR_RECORD.pack(1000000, 123, 64, 0, 17, 0))
                stream.write(GBTR_FOOTER.pack(
                    GBTR_FOOTER_MAGIC, GBTR_FOOTER.size, 1, 0))
            output = root / "empty.gbpm"
            argv = ["gbmem_rebuild.py", str(trace), "--output", str(output)]
            with patch("sys.argv", argv):
                self.assertEqual(main(), 0)
            database = load_database(output)
            self.assertEqual(len(database.nodes), 2)  # reserved node + inert sentinel
            self.assertEqual(database.raw_records, [])
            self.assertFalse(any(node.flags & 1 for node in database.nodes[1:]))

    def test_require_eligible_preserves_existing_database_when_training_is_empty(self):
        from tools.gbmem_format import (
            GBTR_HEADER, GBTR_RECORD, GBTR_FOOTER,
            GBTR_MAGIC, GBTR_FOOTER_MAGIC,
        )
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            trace = root / "single-packet-session.bin"
            with trace.open("wb") as stream:
                stream.write(GBTR_HEADER.pack(
                    GBTR_MAGIC, 1, GBTR_HEADER.size, GBTR_RECORD.size, 0, 0, 0))
                stream.write(GBTR_RECORD.pack(1000000, 123, 64, 0, 17, 0))
                stream.write(GBTR_FOOTER.pack(
                    GBTR_FOOTER_MAGIC, GBTR_FOOTER.size, 1, 0))
            output = root / "existing.gbpm"
            original = b"previous-valid-database-must-survive"
            output.write_bytes(original)
            argv = [
                "gbmem_rebuild.py", str(trace), "--output", str(output),
                "--require-eligible",
            ]
            with patch("sys.argv", argv), self.assertRaises(SystemExit):
                main()
            self.assertEqual(output.read_bytes(), original)
            self.assertFalse(output.with_suffix(".gbpm.tmp").exists())

    def test_rebuild_marks_recovered_sessions_in_sidecar(self):
        import warnings

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            trace = root / "interrupted-session.bin"
            write_trace(trace, 0)
            trace.write_bytes(trace.read_bytes()[:-24] + b"tail!")
            output = root / "recovered.gbpm"
            argv = ["gbmem_rebuild.py", str(trace), "--output", str(output)]
            with patch("sys.argv", argv), warnings.catch_warnings():
                warnings.simplefilter("ignore")
                self.assertEqual(main(), 0)
            metadata = json.loads(
                (root / "recovered.gbpm.recovered.json").read_text(encoding="utf-8")
            )
            self.assertTrue(metadata["recovered"])
            self.assertEqual(metadata["recovered_sessions"], [trace.name])
            self.assertTrue(output.is_file())

    def test_promotion_rejects_changed_training_trace_content(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = [root / "train-a.bin", root / "train-b.bin"]
            for index, path in enumerate(traces):
                write_trace(path, index)
            report = {
                "sessions_disjoint": True,
                "training_session_order": [p.name for p in traces],
                "training_session_sha256": {
                    p.name: "0" * 64 for p in traces
                },
                "node_promotion_eligible": {},
            }
            report_path = root / "replay.json"
            report_path.write_text(json.dumps(report), encoding="utf-8")
            argv = [
                "gbmem_rebuild.py", str(traces[0]), str(traces[1]),
                "--output", str(root / "memory.gbpm"),
                "--promotion-report", str(report_path),
            ]
            with patch("sys.argv", argv), self.assertRaises(SystemExit):
                main()
            self.assertFalse((root / "memory.gbpm").exists())

    def test_promotion_accepts_exact_ordered_training_trace_content(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = [root / "train-a.bin", root / "train-b.bin"]
            for index, path in enumerate(traces):
                write_trace(path, index)
            hashes = {}
            for path in traces:
                digest = hashlib.sha256(path.read_bytes()).hexdigest()
                hashes[path.name] = digest
            report = {
                "sessions_disjoint": True,
                "training_session_order": [p.name for p in traces],
                "training_session_sha256": hashes,
                "node_promotion_eligible": {},
            }
            report_path = root / "replay.json"
            report_path.write_text(json.dumps(report), encoding="utf-8")
            output = root / "memory.gbpm"
            argv = [
                "gbmem_rebuild.py", str(traces[0]), str(traces[1]),
                "--output", str(output),
                "--promotion-report", str(report_path),
            ]
            with patch("sys.argv", argv):
                self.assertEqual(main(), 0)
            self.assertTrue(output.is_file())


if __name__ == "__main__":
    unittest.main()
