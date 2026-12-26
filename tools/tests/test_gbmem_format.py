from __future__ import annotations

import hashlib
import struct
import tempfile
import warnings
import unittest
from pathlib import Path

from tools.gbmem_rebuild import _filter_trainable_traces
import tools.gbmem_format as gbmem_format
import tools.gbmem_format as gbmem_format
from tools.gbmem_format import (
    GBPM_HEADER, GBPM_NODE_V5, GBPM_VERSION,
    GBTR_HEADER, GBTR_RECORD, GBTR_FOOTER, GBTR_MAGIC, GBTR_FOOTER_MAGIC,
    FLAG_DIRECTION_IN, FLAG_ELIGIBLE, MAX_DEPTH, MAX_NODES_PER_DIRECTION,
    ROOT_COUNT, SIZE_BUCKETS,
    GAP_EDGES_US, Database, Node, _prune_database_nodes, build_database,
    gap_bucket, size_bucket, iter_trace, load_database, merge_databases,
    predict_rows, save_database, set_active_masks,
)


def write_trace(path: Path, session_index: int,
                direction: int | tuple[int, ...] = 0) -> None:
    records = []
    directions = direction if isinstance(direction, tuple) else (direction,)
    for direction_value in directions:
        for flow in range(1, 4):
            base = 1_000_000 + session_index * 10_000_000 + flow * 100_000
            for ts in (base, base + 1_000, base + 3_000):
                records.append((ts, flow, 100, direction_value, 17, 0))
    records.sort()
    with path.open("wb") as stream:
        stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                      GBTR_RECORD.size, 0, 0, 0))
        for row in records:
            stream.write(GBTR_RECORD.pack(*row))
        stream.write(GBTR_FOOTER.pack(GBTR_FOOTER_MAGIC,
                                      GBTR_FOOTER.size, len(records), 0))


def write_trace_with_drops(path: Path, record_count: int, dropped_count: int) -> None:
    records = [
        (1_000_000 + index * 1_000, 1, 100, 0, 17, 0)
        for index in range(record_count)
    ]
    with path.open("wb") as stream:
        stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                      GBTR_RECORD.size, 0, 0, 0))
        for record in records:
            stream.write(GBTR_RECORD.pack(*record))
        stream.write(GBTR_FOOTER.pack(
            GBTR_FOOTER_MAGIC, GBTR_FOOTER.size, len(records), dropped_count))


class PatternMemoryFormatTests(unittest.TestCase):
    def test_python_builder_streams_single_trace_across_record_chunks(self):
        with tempfile.TemporaryDirectory() as td:
            trace = Path(td) / "oversized-session.gbtr"
            rows = [(1_000_000 + i * 1_000, 77, 100 + (i % 3) * 10, 0, 17, 0)
                    for i in range(12)]
            with trace.open("wb") as stream:
                stream.write(GBTR_HEADER.pack(
                    GBTR_MAGIC, 1, GBTR_HEADER.size, GBTR_RECORD.size, 0, 0, 0
                ))
                for row in rows:
                    stream.write(GBTR_RECORD.pack(*row))
                stream.write(GBTR_FOOTER.pack(
                    GBTR_FOOTER_MAGIC, GBTR_FOOTER.size, len(rows), 0
                ))
            original_limit = gbmem_format.MAX_TOTAL_TRAINING_RECORDS
            gbmem_format.MAX_TOTAL_TRAINING_RECORDS = 5
            try:
                db = build_database([trace], min_bursts=1, min_sessions=1,
                                    max_cv_permille=1000)
            finally:
                gbmem_format.MAX_TOTAL_TRAINING_RECORDS = original_limit
            self.assertEqual(db.training_session_count, 1)
            self.assertGreater(sum(node.sample_count for node in db.nodes[1:]), 0)

    def test_training_interval_and_storage_contract_are_wired(self):
        root = Path(__file__).resolve().parents[2]
        header = (root / "include/np/windivert_np_config.h").read_text(encoding="utf-8")
        config_loader = (root / "dll/np/windivert_np_config.c").read_text(encoding="utf-8")
        worker = (root / "dll/np/windivert_np_gamebubble.c").read_text(encoding="utf-8")
        memory = (root / "dll/np/windivert_np_gamebubble_memory.c").read_text(encoding="utf-8")
        self.assertIn("PatternMemoryTrainingIntervalSeconds", header)
        self.assertIn('"PatternMemoryTrainingIntervalSeconds", 600', config_loader)
        self.assertIn("PatternMemoryTrainingIntervalSeconds * 1000u", worker)
        self.assertIn("GBM_STORAGE_CAP_BYTES (512ULL * 1024ULL * 1024ULL)", memory)
        self.assertIn("#define GBM_TRAIN_RETURN", memory)
        self.assertIn('gbm_enforce_storage_cap(trace_directory, m->Path, L"")', memory)

    def test_wide_printf_literals_never_use_narrow_percent_s(self):
        import re
        root = Path(__file__).resolve().parents[2]
        sources = (
            sorted((root / "dll/np").glob("windivert_np_gamebubble*.c"))
            + sorted((root / "np-c").glob("windivert_np_gamebubble*.c"))
            + [root / "tests/gamebubble_memory_runtime_test.c"]
        )
        literal = re.compile(r'L"(?:\\.|[^"\\])*"')
        for source_path in sources:
            relative = source_path.relative_to(root).as_posix()
            source = source_path.read_text(encoding="utf-8")
            for match in literal.finditer(source):
                self.assertNotRegex(
                    match.group(0), r"(?<!%)%s",
                    f"{relative}: narrow %s in wide literal {match.group(0)!r}",
                )

    def test_multisession_trie_roundtrip_and_active_promotion(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = [root / "session-a.bin", root / "session-b.bin"]
            for i, path in enumerate(traces):
                write_trace(path, i, direction=(0, 1))
            db = build_database(traces, min_bursts=5, min_sessions=2)
            self.assertGreater(sum(bool(n.flags & FLAG_ELIGIBLE)
                                   for n in db.nodes[1:]), 0)
            output = root / "memory.gbpm"
            save_database(db, output)
            loaded = load_database(output)
            self.assertEqual(len(loaded.nodes), len(db.nodes))
            self.assertEqual(loaded.roots, db.roots)
            out_root = ((0 * 256 + 17) * 16) + 6
            in_root = ((1 * 256 + 17) * 16) + 6
            edge = gap_bucket(1000) * SIZE_BUCKETS + size_bucket(100)
            out_node = loaded.nodes[loaded.roots[out_root]].children[edge]
            in_node = loaded.nodes[loaded.roots[in_root]].children[edge]
            self.assertNotEqual(out_node, 0)
            self.assertNotEqual(in_node, 0)
            self.assertTrue(loaded.nodes[out_node].flags & FLAG_ELIGIBLE)
            report = {"node_promotion_eligible": {
                f"out_logic0_node{out_node}": True,
                f"in_logic0_node{in_node}": False,
            }}
            set_active_masks(loaded, report)
            self.assertTrue(loaded.nodes[out_node].flags & (1 << 8))
            self.assertFalse(loaded.nodes[in_node].flags & (1 << 8))
            save_database(loaded, output)
            self.assertEqual(load_database(output).nodes[1].flags,
                             loaded.nodes[1].flags)

    def test_gbpm_persists_compact_patterns_without_packet_records(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = [root / "raw-a.bin", root / "raw-b.bin"]
            for index, path in enumerate(traces):
                write_trace(path, index)
            db = build_database(traces)
            self.assertEqual(db.raw_records, [])
            self.assertEqual(db.training_session_count, 2)
            self.assertGreater(sum(node.sample_count for node in db.nodes), 0)
            output = root / "compact.gbpm"
            save_database(db, output)
            loaded = load_database(output)
            self.assertEqual(loaded.raw_records, [])
            self.assertEqual(loaded.training_session_count, 2)
            self.assertLess(output.stat().st_size, 1024 * 1024)

    def test_continuous_60s_stream_learns_every_position_and_10s_blocks(self):
        with tempfile.TemporaryDirectory() as td:
            trace = Path(td) / "continuous-60s.gbtr"
            start = 1_000_000
            timestamps = [start]
            pattern = (7800, 7800, 16000)
            position = 0
            while timestamps[-1] - start < 60_000_000:
                timestamps.append(timestamps[-1] + pattern[position % len(pattern)])
                position += 1
            records = [(ts, 77, 100, 0, 17, 0) for ts in timestamps]
            with trace.open("wb") as stream:
                stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                              GBTR_RECORD.size, 0, 0, 0))
                for record in records:
                    stream.write(GBTR_RECORD.pack(*record))
                stream.write(GBTR_FOOTER.pack(GBTR_FOOTER_MAGIC,
                                              GBTR_FOOTER.size, len(records), 0))

            db = build_database([trace], gap_split_us=200_000,
                                min_bursts=5, min_sessions=1,
                                max_cv_permille=500)
            root_slot = ((0 * 256 + 17) * SIZE_BUCKETS) + size_bucket(100)
            root_node = db.nodes[db.roots[root_slot]]
            expected_samples = sum(
                min(MAX_DEPTH, len(timestamps) - start_index - 1)
                for start_index in range(len(timestamps) - 1)
            )
            self.assertEqual(root_node.sample_count, len(timestamps) - 1)
            self.assertEqual(sum(node.sample_count for node in db.nodes[1:]),
                             expected_samples)
            self.assertEqual(root_node.bursts, 6)
            self.assertTrue(any(node.flags & FLAG_ELIGIBLE for node in db.nodes[1:]))

    def test_builder_completes_observations_before_directional_node_cap(self):
        import random
        with tempfile.TemporaryDirectory() as td:
            trace = Path(td) / "high-cardinality.gbtr"
            rng = random.Random(20261225)
            timestamp = 1_000_000
            records = []
            for _ in range(6000):
                records.append((timestamp, 88, 100, 0, 17, 0))
                timestamp += rng.choice(GAP_EDGES_US)
            records.append((timestamp, 88, 100, 0, 17, 0))
            with trace.open("wb") as stream:
                stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                              GBTR_RECORD.size, 0, 0, 0))
                for record in records:
                    stream.write(GBTR_RECORD.pack(*record))
                stream.write(GBTR_FOOTER.pack(GBTR_FOOTER_MAGIC,
                                              GBTR_FOOTER.size, len(records), 0))

            db = build_database([trace], min_bursts=1, min_sessions=1,
                                max_cv_permille=1000)
            root_slot = ((0 * 256 + 17) * 16) + size_bucket(100)
            root_node = db.nodes[db.roots[root_slot]]
            self.assertEqual(root_node.sample_count, len(records) - 1)
            self.assertEqual(len(db.nodes) - 1, MAX_NODES_PER_DIRECTION)

            visited = set()
            stack = [db.roots[root_slot]]
            while stack:
                index = stack.pop()
                if not index:
                    continue
                self.assertNotIn(index, visited)
                visited.add(index)
                stack.extend(child for child in db.nodes[index].children if child)
            self.assertEqual(len(visited), len(db.nodes) - 1)

    def test_pruning_caps_each_direction_and_drops_deeper_ties_without_orphans(self):
        cap = 16
        nodes = [Node()]
        roots = [0] * ROOT_COUNT
        root_slots = (0, 256 * SIZE_BUCKETS)
        for direction, root_slot in enumerate(root_slots):
            first = len(nodes)
            for _ in range(cap + 1):
                nodes.append(Node(
                    gaps={1000: 1}, sample_count=1,
                    bursts=1, sessions=1,
                    p10=1000, p50=1000, p90=1000,
                    flags=FLAG_DIRECTION_IN if direction else 0,
                ))
            roots[root_slot] = first
            for offset in range(cap):
                nodes[first + offset].children[0] = first + offset + 1

        db = Database(200_000, 1, 1, 500, 2, roots, nodes, [])
        pruned = _prune_database_nodes(db, max_nodes_per_direction=cap)
        self.assertEqual(len(pruned.nodes) - 1, 2 * cap)
        for root_slot in root_slots:
            visited = 0
            index = pruned.roots[root_slot]
            while index:
                visited += 1
                child = pruned.nodes[index].children[0]
                if visited == cap:
                    self.assertEqual(child, 0)
                index = child
            self.assertEqual(visited, cap)

    def test_suffix_link_recovers_prediction_after_unseen_middle_context(self):
        with tempfile.TemporaryDirectory() as td:
            traces = [Path(td) / "suffix-a.gbtr", Path(td) / "suffix-b.gbtr"]
            for session_index, path in enumerate(traces):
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
                records.sort()
                with path.open("wb") as stream:
                    stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                                  GBTR_RECORD.size, 0, 0, 0))
                    for record in records:
                        stream.write(GBTR_RECORD.pack(*record))
                    stream.write(GBTR_FOOTER.pack(GBTR_FOOTER_MAGIC,
                                                  GBTR_FOOTER.size, len(records), 0))

            db = build_database(traces, min_bursts=5, min_sessions=2,
                                max_cv_permille=500)
            suffix_database = Path(td) / "suffix.gbpm"
            save_database(db, suffix_database)
            db = load_database(suffix_database)
            root64 = ((0 * 256 + 17) * SIZE_BUCKETS) + size_bucket(64)
            root128 = ((0 * 256 + 17) * SIZE_BUCKETS) + size_bucket(128)
            edge_a = gap_bucket(1000) * SIZE_BUCKETS + size_bucket(128)
            edge_b = gap_bucket(2000) * SIZE_BUCKETS + size_bucket(256)
            edge_x = gap_bucket(40000) * SIZE_BUCKETS + size_bucket(512)
            node_a = db.nodes[db.roots[root64]].children[edge_a]
            node_ab = db.nodes[node_a].children[edge_b]
            node_b = db.nodes[db.roots[root128]].children[edge_b]
            node_bx = db.nodes[node_b].children[edge_x]
            self.assertTrue(node_a and node_ab and node_b and node_bx)
            self.assertEqual(db.nodes[node_ab].suffix_link, node_b)
            self.assertFalse(db.nodes[node_b].flags & FLAG_ELIGIBLE)
            self.assertTrue(db.nodes[node_bx].flags & FLAG_ELIGIBLE)

            root512 = ((0 * 256 + 17) * SIZE_BUCKETS) + size_bucket(512)
            edge_x_from_512 = gap_bucket(4000) * SIZE_BUCKETS + size_bucket(1024)
            self.assertEqual(db.nodes[db.roots[root512]].children[edge_x_from_512], 0)
            self.assertFalse(db.nodes[db.roots[root512]].flags & FLAG_ELIGIBLE)

            rows = []
            timestamp = 10_000_000
            for packet_size, delta in ((64, 0), (128, 1000), (256, 3000),
                                       (512, 43000), (1024, 49000)):
                rows.append({
                    "session_id": 99, "flow_id": 99, "direction": 0,
                    "protocol": 17, "packet_size": packet_size,
                    "timestamp_us": timestamp + delta,
                })
            replay = list(predict_rows(db, rows))
            self.assertEqual(replay[3]["node_index"], node_bx)
            self.assertEqual(replay[3]["memory_deadline_us"], 10_049_000)

    def test_predict_reenables_after_exactly_32_cooldown_packets(self):
        with tempfile.TemporaryDirectory() as td:
            traces = [Path(td) / "stable-a.gbtr", Path(td) / "stable-b.gbtr"]
            for session_index, path in enumerate(traces):
                records = []
                for flow in range(1, 4):
                    base = 1_000_000 + session_index * 10_000_000 + flow * 100_000
                    records.extend([
                        (base, flow, 100, 0, 17, 0),
                        (base + 1000, flow, 100, 0, 17, 0),
                        (base + 2000, flow, 100, 0, 17, 0),
                        (base + 3000, flow, 100, 0, 17, 0),
                    ])
                records.sort()
                with path.open("wb") as stream:
                    stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                                  GBTR_RECORD.size, 0, 0, 0))
                    for record in records:
                        stream.write(GBTR_RECORD.pack(*record))
                    stream.write(GBTR_FOOTER.pack(GBTR_FOOTER_MAGIC,
                                                  GBTR_FOOTER.size, len(records), 0))
            db = build_database(traces, min_bursts=5, min_sessions=2,
                                max_cv_permille=500)
            rows = []
            timestamp = 50_000_000
            for index in range(37):
                if index == 0:
                    pass
                elif index == 1:
                    timestamp += 1000
                else:
                    timestamp += 5000
                rows.append({
                    "session_id": 7, "flow_id": 7, "direction": 0,
                    "protocol": 17, "packet_size": 100,
                    "timestamp_us": timestamp,
                })
            replay = list(predict_rows(db, rows))
            self.assertIsNotNone(replay[0]["memory_deadline_us"])
            self.assertIsNotNone(replay[1]["memory_deadline_us"])
            self.assertIsNone(replay[3]["memory_deadline_us"])
            self.assertTrue(all(replay[i]["memory_deadline_us"] is None
                                for i in range(4, 36)))
            self.assertIsNotNone(replay[36]["memory_deadline_us"])

    def test_v4_v5_load_as_suffix_zero_and_backup_before_v6_write(self):
        with tempfile.TemporaryDirectory() as td:
            trace = Path(td) / "legacy-source.gbtr"
            write_trace(trace, 0)
            db = build_database([trace], min_bursts=1, min_sessions=1)
            for legacy_version in (4, 5):
                path = Path(td) / f"legacy-v{legacy_version}.gbpm"
                original_version = gbmem_format.GBPM_VERSION
                original_node = gbmem_format.GBPM_NODE
                original_writer = gbmem_format._node_to_bytes
                try:
                    gbmem_format.GBPM_VERSION = legacy_version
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

                legacy_bytes = path.read_bytes()
                loaded = load_database(path)
                self.assertTrue(all(node.suffix_link == 0 and node.mode2_us == 0 and
                                    node.mode2_permille == 0 for node in loaded.nodes[1:]))
                self.assertEqual(loaded.nodes[1].bursts, db.nodes[1].bursts)

                save_database(loaded, path)
                backup = path.with_name(path.name + ".v5.bak")
                self.assertEqual(backup.read_bytes(), legacy_bytes)
                self.assertEqual(GBPM_HEADER.unpack_from(path.read_bytes())[1], GBPM_VERSION)
                upgraded = load_database(path)
                self.assertTrue(all(node.suffix_link == 0 and node.mode2_us == 0 and
                                    node.mode2_permille == 0 for node in upgraded.nodes[1:]))

    def test_crc_and_truncation_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = [root / "one.bin", root / "two.bin"]
            for i, path in enumerate(traces):
                write_trace(path, i)
            output = root / "memory.gbpm"
            save_database(build_database(traces, min_bursts=5, min_sessions=2), output)
            raw = bytearray(output.read_bytes())
            raw[-1] ^= 0x80
            output.write_bytes(raw)
            with self.assertRaisesRegex(ValueError, "CRC"):
                load_database(output)
            output.write_bytes(raw[:-3])
            with self.assertRaisesRegex(ValueError, "length or CRC"):
                load_database(output)

    def test_rejects_cyclic_prefix_trie_child_graph(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = [root / "one.bin", root / "two.bin"]
            for index, path in enumerate(traces):
                write_trace(path, index)
            db = build_database(traces, min_bursts=5, min_sessions=2)
            self.assertGreater(len(db.nodes), 1)
            db.nodes[1].children[0] = 1
            output = root / "cyclic.gbpm"
            save_database(db, output)
            with self.assertRaisesRegex(ValueError, "parent-before-child"):
                load_database(output)

    def test_direction_isolation(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = []
            for session in range(2):
                out = root / f"out-{session}.bin"
                inn = root / f"in-{session}.bin"
                write_trace(out, session, 0)
                write_trace(inn, session, 1)
                traces.extend((out, inn))
            db = build_database(traces, min_bursts=5, min_sessions=2)
            out_root = ((0 * 256 + 17) * 16) + 6
            in_root = ((1 * 256 + 17) * 16) + 6
            self.assertNotEqual(db.roots[out_root], 0)
            self.assertNotEqual(db.roots[in_root], 0)
            self.assertNotEqual(db.roots[out_root], db.roots[in_root])

    def test_single_session_cannot_create_eligible_pattern(self):
        with tempfile.TemporaryDirectory() as td:
            trace = Path(td) / "only-session.bin"
            write_trace(trace, 0)
            db = build_database([trace], min_bursts=1, min_sessions=2)
            self.assertFalse(any(n.flags & FLAG_ELIGIBLE for n in db.nodes[1:]))

    def test_trace_rejects_nonzero_salt_and_reserved_record_fields(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            header_path = root / "salted.bin"
            write_trace(header_path, 0)
            raw = bytearray(header_path.read_bytes())
            raw[:GBTR_HEADER.size] = GBTR_HEADER.pack(
                GBTR_MAGIC, 1, GBTR_HEADER.size, GBTR_RECORD.size, 0, 123, 0)
            header_path.write_bytes(raw)
            with self.assertRaisesRegex(ValueError, "privacy-unsafe"):
                list(iter_trace(header_path))

            record_path = root / "reserved.bin"
            records = [(1000, 1, 100, 0, 17, 1)]
            with record_path.open("wb") as stream:
                stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                              GBTR_RECORD.size, 0, 0, 0))
                stream.write(GBTR_RECORD.pack(*records[0]))
                stream.write(GBTR_FOOTER.pack(GBTR_FOOTER_MAGIC,
                                              GBTR_FOOTER.size, 1, 0))
            with self.assertRaisesRegex(ValueError, "reserved GBTR record"):
                list(iter_trace(record_path))

    def test_bad_trace_does_not_block_other_valid_training_sessions(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            valid_a, valid_b, dropped = (
                root / "valid-a.bin", root / "valid-b.bin", root / "dropped.bin")
            write_trace(valid_a, 0)
            write_trace(valid_b, 1)
            write_trace(dropped, 2)
            raw = bytearray(dropped.read_bytes())
            footer_offset = len(raw) - GBTR_FOOTER.size
            fields = list(GBTR_FOOTER.unpack_from(raw, footer_offset))
            fields[3] = 1
            GBTR_FOOTER.pack_into(raw, footer_offset, *fields)
            dropped.write_bytes(raw)

            accepted, recovered, rejected = _filter_trainable_traces(
                [valid_a, dropped, valid_b], require_complete=False)
            self.assertEqual(accepted, [valid_a, valid_b])
            self.assertEqual(recovered, ["dropped.bin"])
            self.assertEqual(rejected, [(
                "dropped.bin",
                "reported drop rate 10.000% exceeds 1.000% (1/10 records)",
            )])
            db = build_database(accepted, min_bursts=5, min_sessions=2)
            self.assertGreater(sum(node.sample_count for node in db.nodes), 0)

    def test_trainer_rejects_only_sessions_over_one_percent_drop_rate(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            exact = root / "exact-one-percent.gbtr"
            under = root / "under-one-percent.gbtr"
            over = root / "over-one-percent.gbtr"
            write_trace_with_drops(exact, 99, 1)
            write_trace_with_drops(under, 199, 2)
            write_trace_with_drops(over, 199, 3)

            accepted, recovered, rejected = _filter_trainable_traces(
                [exact, under, over], require_complete=False)

            self.assertEqual(accepted, [exact, under])
            self.assertEqual(
                recovered,
                ["exact-one-percent.gbtr", "under-one-percent.gbtr",
                 "over-one-percent.gbtr"],
            )
            self.assertEqual(len(rejected), 1)
            self.assertEqual(rejected[0][0], "over-one-percent.gbtr")
            self.assertIn("1.485%", rejected[0][1])
            self.assertIn("(3/202 records)", rejected[0][1])
            with self.assertRaisesRegex(ValueError, "exceeds 1.000%"):
                build_database([over])

    def test_dropped_trace_recovers_complete_records_for_training(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            dropped = root / "dropped.bin"
            write_trace(dropped, 0)
            raw = bytearray(dropped.read_bytes())
            footer_offset = len(raw) - GBTR_FOOTER.size
            fields = list(GBTR_FOOTER.unpack_from(raw, footer_offset))
            fields[3] = 2
            GBTR_FOOTER.pack_into(raw, footer_offset, *fields)
            dropped.write_bytes(raw)
            with warnings.catch_warnings(record=True) as caught:
                warnings.simplefilter("always")
                recovered_rows = list(iter_trace(dropped))
            self.assertTrue(recovered_rows)
            self.assertTrue(all(row["recovered"] for row in recovered_rows))
            self.assertTrue(any("2 dropped records" in str(w.message)
                                for w in caught))

            incomplete = root / "incomplete.bin"
            write_trace(incomplete, 1)
            complete_bytes = incomplete.read_bytes()[:-GBTR_FOOTER.size]
            incomplete.write_bytes(complete_bytes + b"partial")
            with warnings.catch_warnings(record=True) as caught:
                warnings.simplefilter("always")
                recovered_rows = list(iter_trace(incomplete))
            self.assertTrue(recovered_rows)
            self.assertTrue(all(row["recovered"] for row in recovered_rows))
            self.assertTrue(any("missing GBTR footer" in str(w.message)
                                for w in caught))
            self.assertTrue(any("discarding 7 trailing bytes" in str(w.message)
                                for w in caught))

    def test_child_prefix_key_includes_current_packet_size(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = []
            for session in range(2):
                path = root / f"size-session-{session}.bin"
                records = []
                for flow in range(1, 7):
                    base = 2_000_000 + flow * 100_000
                    second_size = 100 if flow <= 3 else 1400
                    next_gap = 1000 if flow <= 3 else 3000
                    records.extend([
                        (base, flow, 100, 0, 17, 0),
                        (base + 1000, flow, second_size, 0, 17, 0),
                        (base + 1000 + next_gap, flow, second_size, 0, 17, 0),
                    ])
                records.sort()
                with path.open("wb") as stream:
                    stream.write(GBTR_HEADER.pack(GBTR_MAGIC, 1, GBTR_HEADER.size,
                                                  GBTR_RECORD.size, 0, 0, 0))
                    for record in records:
                        stream.write(GBTR_RECORD.pack(*record))
                    stream.write(GBTR_FOOTER.pack(GBTR_FOOTER_MAGIC,
                                                  GBTR_FOOTER.size, len(records), 0))
                traces.append(path)
            db = build_database(traces, min_bursts=5, min_sessions=2)
            root_slot = ((0 * 256 + 17) * 16) + 6
            root_node = db.nodes[db.roots[root_slot]]
            from tools.gbmem_format import gap_bucket, size_bucket, SIZE_BUCKETS
            gap_edge = gap_bucket(1000)
            child_small = root_node.children[gap_edge * SIZE_BUCKETS + size_bucket(100)]
            child_large = root_node.children[gap_edge * SIZE_BUCKETS + size_bucket(1400)]
            self.assertNotEqual(child_small, 0)
            self.assertNotEqual(child_large, 0)
            self.assertNotEqual(child_small, child_large)

    def test_prefix_replay_starts_at_root_then_descends(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = [root / "a.bin", root / "b.bin"]
            for i, path in enumerate(traces):
                write_trace(path, i)
            db = build_database(traces, min_bursts=5, min_sessions=2)
            rows = [
                {"session_id": "heldout", "flow_id": 55, "direction": 0,
                 "protocol": 17, "timestamp_us": 10_000, "packet_size": 100},
                {"session_id": "heldout", "flow_id": 55, "direction": 0,
                 "protocol": 17, "timestamp_us": 11_000, "packet_size": 100},
                {"session_id": "heldout", "flow_id": 55, "direction": 0,
                 "protocol": 17, "timestamp_us": 13_000, "packet_size": 100},
            ]
            replay = list(predict_rows(db, rows))
            self.assertEqual(replay[0]["memory_deadline_us"], 11_000)
            self.assertIsNotNone(replay[1]["memory_deadline_us"])
            self.assertEqual(replay[1]["memory_deadline_us"], 13_000)


    def test_repeated_packet_observations_are_aggregated_into_pattern_counts(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            traces = [root / "session-a.bin", root / "session-b.bin"]
            for index, path in enumerate(traces):
                write_trace(path, index)
            db = build_database(traces, min_bursts=5, min_sessions=2)
            self.assertEqual(db.raw_records, [])
            self.assertEqual(db.training_session_count, 2)
            root_index = ((0 * 256 + 17) * 16) + 6
            root_node = db.nodes[db.roots[root_index]]
            self.assertEqual(root_node.sample_count, 12)

    def test_two_mode_summary_requires_separation_share_and_cluster_stability(self):
        p10, p50, p90, mode2, share, stable = (
            gbmem_format._distribution_summary({1000: 60, 5000: 40}, 500)
        )
        self.assertEqual((p10, p50, p90, mode2, share, stable),
                         (1000, 1000, 1000, 5000, 400, True))

        p10, p50, p90, mode2, share, stable = (
            gbmem_format._distribution_summary({1000: 50, 5000: 50}, 500)
        )
        self.assertEqual((p10, p50, p90, mode2, share, stable),
                         (1000, 1000, 1000, 5000, 500, True))

        _, _, _, mode2, share, _ = (
            gbmem_format._distribution_summary({1000: 50, 1200: 50}, 500)
        )
        self.assertEqual((mode2, share), (0, 0))
        _, _, _, mode2, share, _ = (
            gbmem_format._distribution_summary({1000: 80, 5000: 20}, 500)
        )
        self.assertEqual((mode2, share), (0, 0))

        p10, p50, p90, mode2, share, stable = (
            gbmem_format._distribution_summary(
                {1000: 60, 5000: 20, 20000: 20}, 500
            )
        )
        self.assertEqual((p10, p50, p90, mode2, share),
                         (1000, 1000, 1000, 10000, 400))
        self.assertFalse(stable)

    def test_merge_decay_scales_old_histogram_and_removes_zero_nodes(self):
        with tempfile.TemporaryDirectory() as td:
            old_paths = [Path(td) / "old-a.gbtr", Path(td) / "old-b.gbtr"]
            new_path = Path(td) / "new.gbtr"
            for index, path in enumerate(old_paths):
                write_trace(path, index)
            write_trace(new_path, 2)
            old = build_database(old_paths, min_bursts=5, min_sessions=2)
            incoming = build_database([new_path], min_bursts=5, min_sessions=2)
            old.processed_trace_hashes = sorted(
                hashlib.sha256(path.read_bytes()).hexdigest() for path in old_paths
            )
            incoming.processed_trace_hashes = [
                hashlib.sha256(new_path.read_bytes()).hexdigest()
            ]
            root_slot = ((0 * 256 + 17) * SIZE_BUCKETS) + size_bucket(100)
            old_root = old.nodes[old.roots[root_slot]]
            new_root = incoming.nodes[incoming.roots[root_slot]]

            merged = merge_databases(old, incoming, decay_permille=500)
            merged_root = merged.nodes[merged.roots[root_slot]]
            expected_samples = old_root.sample_count * 500 // 1000 + new_root.sample_count
            expected_bursts = min(
                old_root.bursts * 500 // 1000 + new_root.bursts,
                expected_samples,
            )
            expected_sessions = min(
                old_root.sessions * 500 // 1000 + new_root.sessions,
                expected_bursts,
            )
            self.assertEqual(merged_root.sample_count, expected_samples)
            self.assertEqual(merged_root.bursts, expected_bursts)
            self.assertEqual(merged_root.sessions, expected_sessions)
            self.assertEqual(
                merged.training_session_count,
                old.training_session_count + incoming.training_session_count,
            )

            forgotten = merge_databases(old, incoming, decay_permille=0)
            forgotten_root = forgotten.nodes[forgotten.roots[root_slot]]
            self.assertEqual(forgotten_root.sample_count, new_root.sample_count)
            self.assertEqual(forgotten_root.bursts, new_root.bursts)
            self.assertEqual(forgotten_root.sessions, new_root.sessions)
            self.assertTrue(all(node.sample_count > 0 for node in forgotten.nodes[1:]))

    def test_decay_900_preserves_single_session_support(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            old_trace = root / "old.gbtr"
            new_trace = root / "new.gbtr"
            write_trace(old_trace, 0)
            write_trace(new_trace, 1)
            previous = build_database([old_trace], min_bursts=1, min_sessions=1)
            incoming = build_database([new_trace], min_bursts=1, min_sessions=1)
            previous.processed_trace_hashes = [
                hashlib.sha256(old_trace.read_bytes()).hexdigest()
            ]
            incoming.processed_trace_hashes = [
                hashlib.sha256(new_trace.read_bytes()).hexdigest()
            ]
            root_slot = ((0 * 256 + 17) * SIZE_BUCKETS) + size_bucket(100)
            previous.nodes[previous.roots[root_slot]].sessions = 1
            merged = merge_databases(previous, incoming, decay_permille=900)
            merged_root = merged.nodes[merged.roots[root_slot]]
            self.assertGreaterEqual(merged_root.sessions, 1)
            self.assertGreaterEqual(
                merged_root.sessions,
                incoming.nodes[incoming.roots[root_slot]].sessions,
            )

    def test_incremental_merge_preserves_exact_histograms_and_matches_full_rebuild(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            old_traces = [root / "old-a.bin", root / "old-b.bin"]
            new_traces = [root / "new-a.bin", root / "new-b.bin"]
            all_traces = old_traces + new_traces
            for index, path in enumerate(all_traces):
                write_trace(path, index)
            previous = build_database(old_traces, min_bursts=5, min_sessions=2)
            incoming = build_database(new_traces, min_bursts=5, min_sessions=2)
            previous.processed_trace_hashes = ["a" * 64, "b" * 64]
            incoming.processed_trace_hashes = ["c" * 64, "d" * 64]
            previous_path = root / "previous.gbpm"
            save_database(previous, previous_path)
            restored = load_database(previous_path)
            self.assertTrue(any(node.gaps for node in restored.nodes[1:]))
            merged = merge_databases(restored, incoming, decay_permille=1000)
            full = build_database(all_traces, min_bursts=5, min_sessions=2)
            merged_path = root / "merged.gbpm"
            save_database(merged, merged_path)
            merged = load_database(merged_path)
            self.assertEqual(merged.training_session_count, 4)
            self.assertEqual(merged.processed_trace_hashes,
                             ["a" * 64, "b" * 64, "c" * 64, "d" * 64])

            def by_prefix(db):
                result = {}
                def visit(index, root_slot, prefix):
                    if not index:
                        return
                    node = db.nodes[index]
                    result[(root_slot, prefix)] = (
                        dict(node.gaps), node.sample_count, node.bursts,
                        node.sessions, node.p10, node.p50, node.p90,
                        node.flags & FLAG_ELIGIBLE,
                    )
                    for edge, child in enumerate(node.children):
                        if child:
                            visit(child, root_slot, prefix + (edge,))
                for slot, index in enumerate(db.roots):
                    if index:
                        visit(index, slot, ())
                return result

            self.assertEqual(by_prefix(merged), by_prefix(full))

    def test_identical_capture_content_does_not_create_packet_record_copies(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            first = root / "session-a.bin"
            duplicate = root / "copied-session.bin"
            write_trace(first, 0)
            duplicate.write_bytes(first.read_bytes())
            db = build_database([first, duplicate], min_bursts=5, min_sessions=2)
            self.assertEqual(db.raw_records, [])
            self.assertEqual(db.training_session_count, 2)
            root_index = ((0 * 256 + 17) * 16) + 6
            self.assertEqual(db.nodes[db.roots[root_index]].sample_count, 12)

if __name__ == "__main__":
    unittest.main()
