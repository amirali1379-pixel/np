from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

import tools.gbmem_format as gbmem_format
from tools.gbmem_format import (
    ACTIVE_SHIFT,
    GBPM_NODE_V5,
    GAP_EDGES_US,
    GBTR_HEADER, GBTR_RECORD, GBTR_FOOTER, GBTR_MAGIC, GBTR_FOOTER_MAGIC,
    FLAG_ELIGIBLE,
    SIZE_BUCKETS,
    build_database,
    gap_bucket,
    size_bucket,
    load_database,
    save_database,
    set_active_masks,
)
from tools.tests.test_gbmem_format import write_trace


ROOT = Path(__file__).resolve().parents[2]


def _write_primary_fixture_trace(path: Path, session_index: int) -> None:
    records = []
    for flow in range(1, 7):
        base = 1_000_000 + session_index * 100_000_000 + flow * 1_000_000
        first_gap = 1_000 if flow <= 4 else 10_000
        records.extend([
            (base, flow, 100, 0, 17, 0),
            (base + first_gap, flow, 100, 0, 17, 0),
            (base + first_gap + 1_000, flow, 100, 0, 17, 0),
        ])
    _write_packet_trace(path, records)


def _write_fixture(path: Path, active_logic: int, traces: list[Path]) -> None:
    db = build_database(
        traces,
        gap_split_us=200_000,
        min_bursts=5,
        min_sessions=2,
        max_cv_permille=500,
    )
    db.processed_trace_hashes = sorted(
        hashlib.sha256(path.read_bytes()).hexdigest() for path in traces
    )
    root_slot = ((0 * 256 + 17) * SIZE_BUCKETS) + size_bucket(100)
    root_index = db.roots[root_slot]
    if not root_index:
        raise AssertionError("fixture did not create the expected outbound root")
    edge = gap_bucket(1000) * SIZE_BUCKETS + size_bucket(100)
    node_index = db.nodes[root_index].children[edge]
    if not node_index:
        raise AssertionError("fixture did not create the expected outbound child context")
    if not (db.nodes[node_index].flags & FLAG_ELIGIBLE):
        raise AssertionError("fixture outbound child context is not eligible")
    set_active_masks(
        db,
        {
            "node_promotion_eligible": {
                f"out_logic{active_logic}_node{node_index}": True
            }
        },
    )
    if not (db.nodes[node_index].flags & (1 << (ACTIVE_SHIFT + active_logic))):
        raise AssertionError("fixture active Logic mask was not promoted")
    save_database(db, path)


def _write_legacy_database(db, path: Path, version: int) -> None:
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


def _write_packet_trace(path: Path, records: list[tuple[int, int, int, int, int, int]]) -> None:
    records.sort()
    with path.open("wb") as stream:
        stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                      GBTR_RECORD.size, 0, 0, 0))
        for record in records:
            stream.write(GBTR_RECORD.pack(*record))
        stream.write(GBTR_FOOTER.pack(GBTR_FOOTER_MAGIC,
                                      GBTR_FOOTER.size, len(records), 0))


def _write_legacy_compatibility_fixture(path: Path) -> None:
    traces = []
    for session_index in range(2):
        trace = path.parent / f"legacy-session-{session_index}.gbtr"
        records = []
        for flow in range(1, 7):
            base = 1_000_000 + session_index * 100_000_000 + flow * 1_000_000
            first_gap = 1_000 if flow <= 4 else 10_000
            records.extend([
                (base, flow, 100, 0, 17, 0),
                (base + first_gap, flow, 100, 0, 17, 0),
                (base + first_gap + 1_000, flow, 100, 0, 17, 0),
            ])
        _write_packet_trace(trace, records)
        traces.append(trace)
    return build_database(traces, gap_split_us=200_000,
                          min_bursts=5, min_sessions=2,
                          max_cv_permille=500)


def _write_suffix_fixture(path: Path) -> None:
    traces = []
    for session_index in range(2):
        trace = path.parent / f"suffix-session-{session_index}.gbtr"
        records = []
        for flow in range(1, 14):
            gaps = ((1000, 2000, 1000, 1000) if flow <= 10 else
                    (7000, 2000, 40000, 6000))
            sizes = (64, 128, 256, 512, 1024)
            timestamp = 1_000_000 + session_index * 100_000_000 + flow * 1_000_000
            records.append((timestamp, flow, sizes[0], 0, 17, 0))
            for gap, packet_size in zip(gaps, sizes[1:]):
                timestamp += gap
                records.append((timestamp, flow, packet_size, 0, 17, 0))
        _write_packet_trace(trace, records)
        traces.append(trace)
    db = build_database(traces, gap_split_us=200_000,
                        min_bursts=5, min_sessions=2, max_cv_permille=500)
    save_database(db, path)


def _write_stable_fixture(path: Path) -> None:
    traces = []
    for session_index in range(2):
        trace = path.parent / f"stable-session-{session_index}.gbtr"
        records = []
        for flow in range(1, 4):
            base = 1_000_000 + session_index * 10_000_000 + flow * 100_000
            for packet in range(4):
                records.append((base + packet * 1000, flow, 100, 0, 17, 0))
        _write_packet_trace(trace, records)
        traces.append(trace)
    db = build_database(traces, gap_split_us=200_000,
                        min_bursts=5, min_sessions=2, max_cv_permille=500)
    save_database(db, path)


@unittest.skipUnless(
    os.name == "nt" and shutil.which("cl.exe"),
    "Windows MSVC runtime test requires cl.exe in the configured developer environment",
)
class GameBubbleMemoryCRuntimeTests(unittest.TestCase):
    def test_load_fail_closed_logic_masks_reload_and_concurrency(self) -> None:
        with tempfile.TemporaryDirectory(prefix="gbpm-c-runtime-") as temporary:
            temp = Path(temporary)
            trace_paths = [temp / "session-a.gbtr", temp / "session-b.gbtr"]
            for session_index, trace_path in enumerate(trace_paths):
                _write_primary_fixture_trace(trace_path, session_index)

            database_a = temp / "valid-a.gbpm"
            database_b = temp / "valid-b.gbpm"
            database_bad = temp / "corrupt.gbpm"
            database_v4 = temp / "legacy-v4.gbpm"
            database_v5 = temp / "legacy-v5.gbpm"
            suffix_database = temp / "suffix.gbpm"
            cooldown_database = temp / "cooldown.gbpm"
            _write_fixture(database_a, 0, trace_paths)
            _write_fixture(database_b, 1, trace_paths)
            legacy_source = _write_legacy_compatibility_fixture(database_v4)
            _write_legacy_database(legacy_source, database_v4, 4)
            _write_legacy_database(legacy_source, database_v5, 5)
            _write_suffix_fixture(suffix_database)
            _write_stable_fixture(cooldown_database)
            corrupt = bytearray(database_b.read_bytes())
            corrupt[-1] ^= 0x01
            database_bad.write_bytes(corrupt)

            shim_root = temp / "shim"
            shim_config = shim_root / "config"
            shim_config.mkdir(parents=True)
            (shim_config / "windivert_control_center.h").write_text(
                "#pragma once\n"
                "#define CC_LOG_INFO 1\n"
                "#define CC_LOG_ERROR 2\n"
                "#define WdxControlLogAt(...) ((void)0)\n",
                encoding="ascii",
            )
            training_directory = temp / "ten-minute-training"
            training_directory.mkdir()
            write_trace(training_directory / "traffic-trace-cycle-0003.bin", 2)
            builder_script = ROOT / "tools" / "gbmem_rebuild.py"

            executable = temp / "gamebubble_memory_runtime_test.exe"
            command = [
                "cl.exe",
                "/nologo",
                "/W4",
                "/WX",
                "/TC",
                "/DWDNP_GB_TEST_HOOKS",
                f"/I{shim_root}",
                f"/I{ROOT / 'include' / 'np'}",
                str(ROOT / "tests" / "gamebubble_memory_runtime_test.c"),
                str(ROOT / "dll" / "np" / "windivert_np_gamebubble_memory.c"),
                f"/Fe{executable}",
            ]
            compiled = subprocess.run(
                command,
                cwd=temp,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(
                compiled.returncode,
                0,
                msg=f"MSVC C runtime test compile failed:\n{compiled.stdout}\n{compiled.stderr}",
            )

            gap_values = {0, 1, 0xFFFFFFFFFFFFFFFF}
            for edge in GAP_EDGES_US:
                gap_values.update((max(0, edge - 1), edge, edge + 1))
            size_values = {0, 1, 0xFFFFFFFF}
            for bit in range(32):
                boundary = 1 << bit
                size_values.update((max(0, boundary - 1), boundary,
                                    min(0xFFFFFFFF, boundary + 1)))
            bucket_args = (
                [f"G:{value}" for value in sorted(gap_values)] +
                [f"S:{value}" for value in sorted(size_values)]
            )
            bucket_run = subprocess.run(
                [str(executable), "--bucket-table", *bucket_args],
                cwd=temp, capture_output=True, text=True, check=False,
            )
            self.assertEqual(
                bucket_run.returncode, 0,
                msg=f"C bucket table failed:\n{bucket_run.stdout}\n{bucket_run.stderr}",
            )
            bucket_lines = bucket_run.stdout.splitlines()
            self.assertEqual(len(bucket_lines), len(gap_values) + len(size_values))
            for line in bucket_lines:
                kind, value_text, bucket_text = line.split(":")
                value = int(value_text)
                expected = gap_bucket(value) if kind == "G" else size_bucket(value)
                self.assertEqual(
                    int(bucket_text), expected,
                    msg=f"C/Python {kind} bucket mismatch at boundary value {value}",
                )

            executed = subprocess.run(
                [
                    str(executable),
                    str(database_a),
                    str(database_b),
                    str(database_bad),
                    str(builder_script),
                    str(training_directory),
                    str(database_v4),
                    str(database_v5),
                    str(suffix_database),
                    str(cooldown_database),
                ],
                cwd=temp,
                capture_output=True,
                text=True,
                check=False,
                timeout=45,
            )
            self.assertEqual(
                executed.returncode,
                0,
                msg=(
                    f"GameBubble C runtime test failed:\n{executed.stdout}\n{executed.stderr}\n"
                    + ((training_directory / "gbmem-builder-stderr.txt").read_text(
                        encoding="utf-8", errors="replace")
                       if (training_directory / "gbmem-builder-stderr.txt").exists()
                       else "builder stderr file missing")
                    + ((training_directory / "gbmem-status.txt").read_text(
                        encoding="utf-8", errors="replace")
                       if (training_directory / "gbmem-status.txt").exists()
                       else "status file missing")
                ),
            )
            self.assertIn("PASS GameBubble Pattern Memory C runtime", executed.stdout)
            trained_database = Path(str(database_a) + ".training")
            self.assertTrue(trained_database.is_file(),
                            "native 10-minute trainer did not publish its GBPM")
            trained = load_database(trained_database)
            self.assertEqual(trained.training_session_count, 4)
            self.assertEqual(len(trained.processed_trace_hashes), 4)
            junk_log = training_directory / "traffic-trace-junk.log"
            self.assertTrue(junk_log.is_file(),
                            "native trainer did not create the junk manifest")
            junk_contents = junk_log.read_text(encoding="utf-8")
            self.assertEqual(
                junk_contents.count("traffic-trace-cycle-0003.bin\t"), 1,
                f"duplicate retry counted the first trace more than once: {junk_contents!r}",
            )
            self.assertEqual(
                junk_contents.count("traffic-trace-cycle-0004.bin"), 1,
                f"killed-capture trace was not retired exactly once: {junk_contents!r}",
            )
            status = (training_directory / "gbmem-status.txt").read_text(encoding="utf-8")
            self.assertIn("python=", status)
            self.assertIn("builder=", status)
            self.assertIn("exit_code=0", status)
            self.assertIn("eligible_nodes=", status)
            self.assertIn("consumed_files=1", status)
            self.assertIn("deleted_files=2", status)
            self.assertIn("quota_forced_delete=", status)
            for trace_name in ("traffic-trace-cycle-0003.bin",
                               "traffic-trace-cycle-0004.bin",
                               "traffic-trace-cycle-0003-baseline.csv",
                               "traffic-trace-cycle-0004-baseline.csv"):
                self.assertFalse(
                    (training_directory / trace_name).exists(),
                    f"native trainer left processed file {trace_name}",
                )


if __name__ == "__main__":
    unittest.main()
