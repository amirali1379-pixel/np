from __future__ import annotations

import hashlib
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from tools.gbmem_rebuild import main
from tools.gbmem_format import build_database, load_database, save_database
from tools.tests.test_gbmem_format import write_trace


class PatternMemoryRebuildTests(unittest.TestCase):
    def test_rebuild_can_retrain_from_persisted_raw_samples(self):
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
            with patch("sys.argv", argv):
                self.assertEqual(main(), 0)
            rebuilt = load_database(output)
            self.assertGreater(len(rebuilt.raw_records), 0)
            self.assertGreater(len(rebuilt.nodes), 1)
            self.assertEqual(rebuilt.training_session_count, 2)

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
            self.assertEqual(database.raw_records[0][2], 64)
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
