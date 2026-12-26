#!/usr/bin/env python3
"""GBPM v6 C/Python codec, idempotence, decay and large-trace acceptance tests."""
import hashlib
import importlib.util
import pathlib
import random
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
CORE = ROOT / "dll" / "np" / "windivert_np_gamebubble_trainer_core.c"
INCLUDE = ROOT / "include" / "np"
spec = importlib.util.spec_from_file_location("gbmem_format", ROOT / "tools" / "gbmem_format.py")
gb = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = gb
spec.loader.exec_module(gb)


def make_trace(path, session, count=40, random_mode=False):
    rng = random.Random(0xBEEF + session)
    rows = []
    ts = 1_000_000 + session * 100
    for i in range(count):
        if random_mode:
            ts += rng.randint(850, 1150)
            flow = 100 + (i % 4)
            size = rng.choice((96, 100, 104, 112, 120, 128))
        else:
            ts += 1000 if i % 4 else 250_000
            flow = 7
            size = (100, 120, 100, 130)[i % 4]
        rows.append((ts, flow, size, 0, 17, 0))
    with path.open("wb") as f:
        f.write(gb.GBTR_HEADER.pack(gb.GBTR_MAGIC, 1, 32, 20, 0, 0, 0))
        for row in rows:
            f.write(gb.GBTR_RECORD.pack(*row))
        f.write(gb.GBTR_FOOTER.pack(gb.GBTR_FOOTER_MAGIC, 24, len(rows), 0))
    return len(rows)


def make_db(trace):
    db = gb.build_database([trace], gap_split_us=200_000, min_bursts=1,
                           min_sessions=1, max_cv_permille=500)
    db.processed_trace_hashes = [hashlib.sha256(trace.read_bytes()).hexdigest()]
    return db


def assert_equivalent(a, b):
    assert a.gap_split_us == b.gap_split_us
    assert a.min_bursts == b.min_bursts
    assert a.min_sessions == b.min_sessions
    assert a.max_cv_permille == b.max_cv_permille
    assert a.training_session_count == b.training_session_count
    assert set(a.processed_trace_hashes) == set(b.processed_trace_hashes)
    assert a.roots == b.roots
    assert a.raw_records == b.raw_records
    assert len(a.nodes) == len(b.nodes)
    for x, y in zip(a.nodes, b.nodes):
        assert x.children == y.children
        assert x.gaps == y.gaps
        assert (x.sample_count, x.bursts, x.sessions, x.p10, x.p50, x.p90,
                x.flags, x.suffix_link, x.mode2_us, x.mode2_permille) == (
                y.sample_count, y.bursts, y.sessions, y.p10, y.p50, y.p90,
                y.flags, y.suffix_link, y.mode2_us, y.mode2_permille)


def main():
    with tempfile.TemporaryDirectory(prefix="gbpm-v6-") as td:
        td = pathlib.Path(td)
        exe = td / "gbpm-codec-test"
        subprocess.run([
            "gcc", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I", str(INCLUDE), str(CORE),
            str(ROOT / "tests" / "portable" / "gbpm_codec_test.c"),
            "-lm", "-o", str(exe),
        ], check=True)

        traces = [td / f"session-{i}.gbtr" for i in range(4)]
        for i, p in enumerate(traces):
            make_trace(p, i)

        # C-produced GBPM v6 must be readable by the Python reference loader.
        c_file = td / "c-built.gbpm"
        subprocess.run([str(exe), "build-save", str(c_file), str(traces[0])], check=True)
        c_db = gb.load_database(c_file)
        assert c_db.training_session_count == 1
        assert c_db.processed_trace_hashes == [hashlib.sha256(traces[0].read_bytes()).hexdigest()]
        assert any(n.flags & gb.FLAG_ELIGIBLE for n in c_db.nodes[1:])

        # Python-produced GBPM v6 must be read and rewritten by the C codec.
        py_file = td / "python-built.gbpm"
        py_db = make_db(traces[0])
        gb.save_database(py_db, py_file)
        subprocess.run([str(exe), "load-save", str(py_file)], check=True)
        assert_equivalent(py_db, gb.load_database(py_file))

        # Python v6 also permits a database without trace-hash extension.
        # The C reader/writer must preserve that valid non-mergeable form.
        no_hash = td / "python-no-hash.gbpm"
        no_hash_db = gb.build_database([traces[0]], gap_split_us=200_000,
                                       min_bursts=1, min_sessions=1, max_cv_permille=500)
        gb.save_database(no_hash_db, no_hash)
        subprocess.run([str(exe), "load-save", str(no_hash)], check=True)
        assert_equivalent(no_hash_db, gb.load_database(no_hash))

        # It also permits a missing histogram extension when exact statistics
        # are unavailable; such a model remains readable but cannot be merged.
        no_hist = td / "python-no-hist.gbpm"
        no_hist_db = make_db(traces[0])
        no_hist_db.processed_trace_hashes = []
        for node in no_hist_db.nodes[1:]:
            node.gaps.clear()
        gb.save_database(no_hist_db, no_hist)
        subprocess.run([str(exe), "load-save", str(no_hist)], check=True)
        assert_equivalent(no_hist_db, gb.load_database(no_hist))

        # Raw sample payloads (24-byte GBPM records) round-trip through C.
        raw_file = td / "python-raw-records.gbpm"
        raw_db = make_db(traces[0])
        raw_db.raw_records = [(1234567, 7, 120, 0, 0, 17, 0)]
        gb.save_database(raw_db, raw_file)
        subprocess.run([str(exe), "load-save", str(raw_file)], check=True)
        assert_equivalent(raw_db, gb.load_database(raw_file))

        # Three successive native merges must match three Python merges at 900‰.
        c_current = td / "c-merge.gbpm"
        shutil.copyfile(c_file, c_current)
        py_current = gb.load_database(c_file)
        for round_index, trace in enumerate(traces[1:], 1):
            incoming = make_db(trace)
            incoming_file = td / f"incoming-{round_index}.gbpm"
            gb.save_database(incoming, incoming_file)
            subprocess.run([
                str(exe), "merge", str(c_current), str(incoming_file), "900"
            ], check=True)
            py_current = gb.merge_databases(py_current, incoming, decay_permille=900)
            assert_equivalent(py_current, gb.load_database(c_current))
        assert sum(bool(n.flags & gb.FLAG_ELIGIBLE) for n in py_current.nodes[1:]) > 0
        assert len(py_current.processed_trace_hashes) == 4

        # Replaying an already merged trace is rejected by SHA-256 identity.
        subprocess.run([str(exe), "duplicate", str(c_current), str(py_file)], check=True)

        # Corrupt CRC and incomplete extension files must be rejected.
        bad_crc = td / "bad-crc.gbpm"
        raw = bytearray(c_current.read_bytes())
        raw[120] ^= 0x80
        bad_crc.write_bytes(raw)
        assert subprocess.run([str(exe), "load-save", str(bad_crc)]).returncode != 0
        truncated = td / "truncated.gbpm"
        truncated.write_bytes(c_current.read_bytes()[:-7])
        assert subprocess.run([str(exe), "load-save", str(truncated)]).returncode != 0

        # At least 20,000 deterministic random records exercise large input and hashing.
        large = td / "random-20000.gbtr"
        assert make_trace(large, 99, count=20_000, random_mode=True) >= 20_000
        large_c = td / "random-20000.gbpm"
        subprocess.run([str(exe), "build-save", str(large_c), str(large)], check=True)
        large_db = gb.load_database(large_c)
        assert large_db.training_session_count == 1
        assert large_db.processed_trace_hashes == [hashlib.sha256(large.read_bytes()).hexdigest()]
        assert any(n.sample_count for n in large_db.nodes[1:])
        print("PASS: GBPM v6 C/Python round-trip, CRC/extensions, SHA-256 idempotence, 3x merge decay=900, 20,000 random records")


if __name__ == "__main__":
    main()
