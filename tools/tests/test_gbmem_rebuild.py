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
