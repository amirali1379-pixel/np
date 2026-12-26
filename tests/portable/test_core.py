#!/usr/bin/env python3
"""GCC differential test against tools/gbmem_format.py (Ubuntu CI entry point)."""
import importlib.util
import hashlib
import pathlib
import re
import subprocess
import sys
import tempfile
from collections import Counter

REPO = pathlib.Path(__file__).resolve().parents[2]
CORE = REPO / "dll" / "np"
INCLUDE = REPO / "include" / "np"
spec = importlib.util.spec_from_file_location("gbmem_format", REPO / "tools" / "gbmem_format.py")
gb = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = gb
spec.loader.exec_module(gb)


def write_trace(path, session, footer=True):
    rows = []
    for burst in range(10):
        base = 1_000_000 + burst * 500_000 + session * 100
        for offset, size in ((0, 100), (1000, 120), (2000, 100)):
            rows.append((base + offset, 7, size, 0, 17, 0))
        # A lone packet after a burst-breaking gap is not a burst.
        rows.append((base + 250_000, 7, 130, 0, 17, 0))
    with path.open("wb") as stream:
        stream.write(gb.GBTR_HEADER.pack(gb.GBTR_MAGIC, 1, 32, 20, 0, 0, 0))
        for row in rows:
            stream.write(gb.GBTR_RECORD.pack(*row))
        if footer:
            stream.write(gb.GBTR_FOOTER.pack(gb.GBTR_FOOTER_MAGIC, 24, len(rows), 0))
        else:
            stream.write(b"\xAA\xBB\xCC")  # incomplete final record is recovered


def main():
    with tempfile.TemporaryDirectory(prefix="gbt-portable-") as temp:
        temp = pathlib.Path(temp)
        traces = [temp / f"session-{i}.gbtr" for i in range(3)]
        for i, path in enumerate(traces):
            write_trace(path, i, footer=(i != 2))
        exe = temp / "gbt-core-test"
        subprocess.run([
            "gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I", str(INCLUDE), str(CORE / "windivert_np_gamebubble_trainer_core.c"),
            str(REPO / "tests" / "portable" / "core_test.c"), "-lm", "-o", str(exe),
        ], check=True)
        actual = subprocess.check_output([str(exe), *map(str, traces)], text=True).splitlines()
        db = gb.build_database(traces, gap_split_us=200_000, min_bursts=5,
                               min_sessions=2, max_cv_permille=500)
        expected = []

        def visit(index, root_slot, path):
            if not index:
                return
            node = db.nodes[index]
            gaps = ".".join(f"{gap}:{count}" for gap, count in sorted(node.gaps.items()))
            expected.append((root_slot, len(path), int(bool(node.flags & gb.FLAG_DIRECTION_IN)),
                             node.sample_count, node.bursts, node.sessions,
                             node.p10, node.p50, node.p90, node.mode2_us, node.mode2_permille,
                             int(bool(node.flags & gb.FLAG_ELIGIBLE)), node.suffix_link,
                             ".".join(map(str, path)), gaps,
                             ".".join(str(edge) for edge, child in enumerate(node.children) if child)))
            for edge, child in enumerate(node.children):
                if child:
                    visit(child, root_slot, path + (edge,))

        for root_slot, root in enumerate(db.roots):
            visit(root, root_slot, ())
        parsed = []
        for line in actual[1:]:
            fields = line.split(",")
            parsed.append((int(fields[0]), int(fields[1]), int(fields[2]),
                           *map(int, fields[3:13]), fields[13], fields[14], ".".join(part.split(":")[0] for part in fields[15].split(".") if part)))
        assert len(parsed) == len(expected), (len(parsed), len(expected))
        assert sorted(parsed) == sorted(expected), (parsed, expected)
        assert all(not row[15].startswith('.') and not row[15].endswith('.') for row in parsed), 'bad child separator'
        eligible = sum(bool(node.flags & gb.FLAG_ELIGIBLE) for node in db.nodes[1:])
        samples = sum(node.sample_count for node in db.nodes[1:])
        summary = f"nodes={len(db.nodes)-1} eligible={eligible} samples={samples} blocks={db.training_block_count}"
        assert actual[0] == summary, (actual[0], summary)
        print("PASS: GCC C core == Python build_database; 3 traces, including missing-footer recovery")
        print(actual[0])


        # Native incremental merge must match the Python GBPM reference,
        # including independent histogram decay and support-counter decay.
        merge_exe = temp / "gbt-merge-test"
        subprocess.run([
            "gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I", str(INCLUDE), str(CORE / "windivert_np_gamebubble_trainer_core.c"),
            str(REPO / "tests" / "portable" / "merge_test.c"), "-lm", "-o", str(merge_exe),
        ], check=True)
        merged_actual = subprocess.check_output(
            [str(merge_exe), *map(str, traces)], text=True
        ).splitlines()
        old_db = gb.build_database([traces[0]], gap_split_us=200_000,
                                   min_bursts=5, min_sessions=2, max_cv_permille=500)
        new_db = gb.build_database(traces[1:], gap_split_us=200_000,
                                   min_bursts=5, min_sessions=2, max_cv_permille=500)
        old_db.processed_trace_hashes = [hashlib.sha256(p.read_bytes()).hexdigest() for p in traces[:1]]
        new_db.processed_trace_hashes = [hashlib.sha256(p.read_bytes()).hexdigest() for p in traces[1:]]
        python_merged = gb.merge_databases(old_db, new_db, decay_permille=900)

        def parse_nodes(lines):
            parsed = []
            for line in lines[1:]:
                f = line.split(",")
                parsed.append((int(f[0]), int(f[1]), int(f[2]),
                               *map(int, f[3:13]), f[13], f[14], ".".join(part.split(":")[0] for part in f[15].split(".") if part)))
            return sorted(parsed)

        def expected_nodes(database):
            result = []
            def visit(index, root_slot, path):
                if not index:
                    return
                node = database.nodes[index]
                gaps = ".".join(f"{gap}:{count}" for gap, count in sorted(node.gaps.items()))
                result.append((root_slot, len(path),
                    int(bool(node.flags & gb.FLAG_DIRECTION_IN)), node.sample_count,
                    node.bursts, node.sessions, node.p10, node.p50, node.p90,
                    node.mode2_us, node.mode2_permille,
                    int(bool(node.flags & gb.FLAG_ELIGIBLE)), node.suffix_link,
                    ".".join(map(str, path)), gaps,
                    ".".join(str(edge) for edge, child in enumerate(node.children) if child)))
                for edge, child in enumerate(node.children):
                    if child:
                        visit(child, root_slot, path + (edge,))
            for root_slot, root in enumerate(database.roots):
                visit(root, root_slot, ())
            return sorted(result)

        assert parse_nodes(merged_actual) == expected_nodes(python_merged), (
            "native merge differs from Python merge_databases",
            parse_nodes(merged_actual), expected_nodes(python_merged))
        print("PASS: GCC native merge == Python merge_databases; decay=900, 3 traces")

        # Full-capacity regression: each source has exactly 8,192 nodes
        # (4,096 per direction). Disjoint roots make the first union exceed
        # the old 8,193-node merge ceiling; subsequent rounds exercise
        # parent/suffix closure after save/reload.
        def full_database(first_slot, seed):
            roots = [0] * gb.ROOT_COUNT
            nodes = [gb.Node()]
            for direction in (0, 1):
                for slot in range(direction * 4096 + first_slot,
                                  direction * 4096 + first_slot + 2048):
                    root_index = len(nodes)
                    edge = slot % gb.SIZE_BUCKETS
                    flags = gb.FLAG_ELIGIBLE | (
                        gb.FLAG_DIRECTION_IN if direction else 0
                    )
                    root = gb.Node(
                        gaps={1000: 100}, sample_count=100, bursts=10,
                        sessions=10, p10=1000, p50=1000, p90=1000,
                        flags=flags,
                    )
                    child = gb.Node(
                        gaps={1000: 100}, sample_count=100, bursts=10,
                        sessions=10, p10=1000, p50=1000, p90=1000,
                        flags=flags, suffix_link=root_index,
                    )
                    root.children[edge] = root_index + 1
                    roots[slot] = root_index
                    nodes.extend((root, child))
            return gb.Database(
                200_000, 5, 2, 500, 1, roots, nodes, [],
                [f"{seed:064x}"], None,
            )

        python_full = full_database(0, 101)
        assert len(python_full.nodes) - 1 == 8192
        full_path = temp / "full-merge-python.gbpm"
        for round_index in range(3):
            incoming_full = full_database(2048, 200 + round_index)
            assert len(incoming_full.nodes) - 1 == 8192
            python_full = gb.merge_databases(
                python_full, incoming_full, decay_permille=900
            )
            gb.save_database(python_full, full_path)
            python_full = gb.load_database(full_path)
            eligible_full = sum(
                bool(node.flags & gb.FLAG_ELIGIBLE)
                for node in python_full.nodes[1:]
            )
            assert len(python_full.nodes) - 1 == 8192, (
                "Python full merge changed the capped node count",
                round_index, len(python_full.nodes) - 1,
            )
            assert eligible_full > 0, (
                "Python full merge lost every eligible node", round_index
            )
        print("PASS: Python full-capacity merge x3 + GBPM save/reload; eligible_nodes>0")

        full_merge_exe = temp / "gbt-full-merge-test"
        subprocess.run([
            "gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I", str(INCLUDE), str(CORE / "windivert_np_gamebubble_trainer_core.c"),
            str(REPO / "tests" / "portable" / "full_merge_test.c"),
            "-lm", "-o", str(full_merge_exe),
        ], check=True)
        full_merge_output = subprocess.check_output(
            [str(full_merge_exe), str(temp / "full-merge-native.gbpm")],
            text=True,
        )
        assert full_merge_output.count("FULL_MERGE_PASS") == 3, full_merge_output
        print(full_merge_output, end="")

        # 3 x 500k records: force candidate replacement while measuring native
        # peak RSS. Also verify build and merge cancellation callbacks return <1s.
        stress_dir = temp / "stress"
        stress_dir.mkdir()
        stress_paths = [stress_dir / f"stress-{i}.gbtr" for i in range(3)]
        gaps = (50, 75, 100, 150, 200, 300, 400, 600, 800, 1200, 1600, 2400,
                3200, 4800, 6400, 9600, 12800, 19200, 25600, 38400, 51200,
                76800, 102400, 153600)
        for session, path in enumerate(stress_paths):
            with path.open("wb") as stream:
                stream.write(gb.GBTR_HEADER.pack(gb.GBTR_MAGIC, 1, 32, 20, 0, 0, 0))
                for flow in range(1, 50_001):
                    state = (flow * 747796405 + session * 2891336453) & 0xFFFFFFFF
                    timestamp = 1_000_000 + flow * 2_000_000 + session * 100
                    direction = flow & 1
                    for packet in range(10):
                        state = (state * 1664525 + 1013904223) & 0xFFFFFFFF
                        if packet:
                            timestamp += gaps[state % len(gaps)]
                        size = 64 << ((state >> 27) % 5)
                        stream.write(gb.GBTR_RECORD.pack(
                            timestamp, flow, size, direction, 17, 0
                        ))
                stream.write(gb.GBTR_FOOTER.pack(
                    gb.GBTR_FOOTER_MAGIC, 24, 500_000, 0
                ))
        stress_exe = temp / "gbt-stress-test"
        subprocess.run([
            "gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I", str(INCLUDE), str(CORE / "windivert_np_gamebubble_trainer_core.c"),
            str(REPO / "tests" / "portable" / "stress_test.c"), "-lm", "-o", str(stress_exe),
        ], check=True)
        stress_output = subprocess.check_output(
            [str(stress_exe), *map(str, stress_paths)], text=True
        ).strip()
        assert "PASS records=1500000" in stress_output, stress_output
        rss_match = re.search(r"peak_rss_kb=(\d+)", stress_output)
        assert rss_match and int(rss_match.group(1)) < 256 * 1024, stress_output
        print(stress_output)

        # Jitter regression: three 500k-record sessions with a 10ms nominal
        # cadence and deterministic +/-1500us noise. Raw timestamps create
        # thousands of distinct gaps; the bounded 64us histogram must train.
        jitter_paths = [stress_dir / f"jitter-{i}.gbtr" for i in range(3)]
        for session, path in enumerate(jitter_paths):
            with path.open("wb") as stream:
                stream.write(gb.GBTR_HEADER.pack(gb.GBTR_MAGIC, 1, 32, 20, 0, 0, 0))
                for flow in range(1, 50_001):
                    state = (flow * 747796405 + session * 2891336453) & 0xFFFFFFFF
                    timestamp = 1_000_000 + flow * 20_000_000 + session * 100
                    for packet in range(10):
                        state = (state * 1664525 + 1013904223) & 0xFFFFFFFF
                        if packet:
                            jitter = int(state % 3001) - 1500
                            timestamp += 10_000 + jitter
                        size = 64 << ((state >> 27) % 5)
                        stream.write(gb.GBTR_RECORD.pack(
                            timestamp, flow, size, flow & 1, 17, 0
                        ))
                stream.write(gb.GBTR_FOOTER.pack(
                    gb.GBTR_FOOTER_MAGIC, 24, 500_000, 0
                ))
        jitter_output = subprocess.check_output(
            [str(stress_exe), *map(str, jitter_paths)], text=True
        ).strip()
        assert "PASS records=1500000" in jitter_output, jitter_output
        jitter_rss = re.search(r"peak_rss_kb=(\d+)", jitter_output)
        assert jitter_rss and int(jitter_rss.group(1)) < 256 * 1024, jitter_output
        print("JITTER_" + jitter_output)

        # Backlog regression: one sealed 4M-record trace exceeds the 1.5M
        # in-memory chunk limit. The core must drain all chunks without
        # rejecting the source file or retaining all records at once.
        backlog_path = stress_dir / "backlog-4m.gbtr"
        with backlog_path.open("wb") as stream:
            stream.write(gb.GBTR_HEADER.pack(gb.GBTR_MAGIC, 1, 32, 20, 0, 0, 0))
            for flow in range(1, 400_001):
                timestamp = 1_000_000 + flow * 20_000_000
                for packet in range(10):
                    timestamp += 10_000 + ((flow * 17 + packet * 31) % 101)
                    size = 64 << ((flow + packet) % 5)
                    stream.write(gb.GBTR_RECORD.pack(
                        timestamp, flow, size, flow & 1, 17, 0
                    ))
            stream.write(gb.GBTR_FOOTER.pack(
                gb.GBTR_FOOTER_MAGIC, 24, 4_000_000, 0
            ))
        backlog_output = subprocess.check_output(
            [str(stress_exe), str(backlog_path)], text=True
        ).strip()
        assert "PASS records=4000000" in backlog_output, backlog_output
        backlog_rss = re.search(r"peak_rss_kb=(\d+)", backlog_output)
        assert backlog_rss and int(backlog_rss.group(1)) < 256 * 1024, backlog_output
        print("BACKLOG_" + backlog_output)

        # Measure the approximation introduced by bounded online Space-Saving
        # against the previous exact global Top-K selector. Native and Python
        # must still serialize the same bounded candidate trie.
        overflow_dir = temp / "overflow"
        overflow_dir.mkdir()
        overflow_paths = [overflow_dir / f"overflow-{i}.gbtr" for i in range(3)]
        gaps = (50, 75, 100, 150, 200, 300, 400, 600, 800, 1200, 1600, 2400,
                3200, 4800, 6400, 9600, 12800, 19200, 25600, 38400, 51200,
                76800, 102400, 153600)
        overflow_gaps = (50, 75, 100, 150, 200, 300, 400, 600, 800, 1200, 1600, 2400,
                         3200, 4800, 6400, 9600, 12800, 19200, 25600, 38400, 51200,
                         76800, 102400, 153600)
        for session, path in enumerate(overflow_paths):
            with path.open("wb") as stream:
                stream.write(gb.GBTR_HEADER.pack(gb.GBTR_MAGIC, 1, 32, 20, 0, 0, 0))
                for flow in range(1, 12_001):
                    state = (flow * 747796405 + session * 2891336453) & 0xFFFFFFFF
                    timestamp = 1_000_000 + flow * 2_000_000 + session * 100
                    direction = flow & 1
                    for packet in range(10):
                        state = (state * 1664525 + 1013904223) & 0xFFFFFFFF
                        if packet:
                            timestamp += overflow_gaps[state % len(overflow_gaps)]
                        size = 64 << ((state >> 27) % 5)
                        stream.write(gb.GBTR_RECORD.pack(
                            timestamp, flow, size, direction, 17, 0
                        ))
                stream.write(gb.GBTR_FOOTER.pack(
                    gb.GBTR_FOOTER_MAGIC, 24, 120_000, 0
                ))
        overflow_db = gb.build_database(
            overflow_paths, gap_split_us=200_000, min_bursts=5,
            min_sessions=2, max_cv_permille=500
        )
        overflow_actual = subprocess.check_output(
            [str(exe), *map(str, overflow_paths)], text=True
        ).splitlines()
        overflow_native_nodes = parse_nodes(overflow_actual)
        overflow_python_nodes = expected_nodes(overflow_db)
        if overflow_native_nodes != overflow_python_nodes:
            print("OVERFLOW_NODE_COUNTS native=%d python=%d" %
                  (len(overflow_native_nodes), len(overflow_python_nodes)))
            shown = 0
            for index, (native_node, python_node) in enumerate(
                    zip(overflow_native_nodes, overflow_python_nodes)):
                if native_node != python_node:
                    print("OVERFLOW_NODE_DIFF index=%d native=%r python=%r" %
                          (index, native_node, python_node))
                    shown += 1
                    if shown >= 8:
                        break
            raise AssertionError("native/Python bounded Space-Saving differential mismatch")

        exact_counts = Counter()
        for _burst_id, _session_id, direction, protocol, rows in gb._collect_bursts(
                overflow_paths, 200_000):
            for start in range(len(rows) - 1):
                root_slot = ((direction * 256 + protocol) * gb.SIZE_BUCKETS) + gb.size_bucket(
                    rows[start]["packet_size"]
                )
                path = ()
                for depth in range(1, gb.MAX_DEPTH + 1):
                    i = start + depth - 1
                    if i + 1 >= len(rows):
                        break
                    gap = rows[i + 1]["timestamp_us"] - rows[i]["timestamp_us"]
                    if gap <= 0 or gap > 200_000:
                        break
                    exact_counts[(root_slot, path)] += 1
                    if depth >= gb.MAX_DEPTH:
                        break
                    edge = (gb.gap_bucket(gap) * gb.SIZE_BUCKETS +
                            gb.size_bucket(rows[i + 1]["packet_size"]))
                    path = path + (edge,)

        exact_topk = set()
        for direction in (0, 1):
            ranked = sorted(
                ((-count, len(path), root_slot, path)
                 for (root_slot, path), count in exact_counts.items()
                 if root_slot // (256 * gb.SIZE_BUCKETS) == direction)
            )[:gb.MAX_NODES_PER_DIRECTION]
            exact_topk.update((root_slot, path)
                              for _neg_count, _depth, root_slot, path in ranked)
        for key in sorted(tuple(exact_topk), key=lambda item: len(item[1])):
            root_slot, path = key
            if path and (root_slot, path[:-1]) not in exact_topk:
                exact_topk.remove(key)

        online_keys = set()
        stack = [(root_index, root_slot, ())
                 for root_slot, root_index in enumerate(overflow_db.roots)
                 if root_index]
        while stack:
            node_index, root_slot, path = stack.pop()
            online_keys.add((root_slot, path))
            for edge, child in enumerate(overflow_db.nodes[node_index].children):
                if child:
                    stack.append((child, root_slot, path + (edge,)))
        overlap = len(exact_topk & online_keys)
        missed = len(exact_topk - online_keys)
        extra = len(online_keys - exact_topk)
        precision = overlap / len(online_keys) if online_keys else 1.0
        recall = overlap / len(exact_topk) if exact_topk else 1.0
        assert len(exact_topk) >= 4096 and len(online_keys) >= 4096
        print(
            "TOPK_DELTA exact=%d online=%d overlap=%d missed=%d extra=%d "
            "precision=%.4f recall=%.4f" %
            (len(exact_topk), len(online_keys), overlap, missed, extra,
             precision, recall)
        )



if __name__ == "__main__":
    main()
