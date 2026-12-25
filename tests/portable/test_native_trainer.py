#!/usr/bin/env python3
"""Windows integration test for native GBPM v6 BuildCandidate and idempotent merge."""
import hashlib
import importlib.util
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("gbmem_format", ROOT / "tools" / "gbmem_format.py")
gb = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = gb
spec.loader.exec_module(gb)


def write_trace(path, session, footer=True):
    rows = []
    for burst in range(10):
        base = 1_000_000 + burst * 500_000 + session * 100
        for offset, size in ((0, 100), (1000, 120), (2000, 100)):
            rows.append((base + offset, 7, size, 0, 17, 0))
        rows.append((base + 250_000, 7, 130, 0, 17, 0))
    with path.open("wb") as stream:
        stream.write(gb.GBTR_HEADER.pack(gb.GBTR_MAGIC, 1, 32, 20, 0, 0, 0))
        for row in rows:
            stream.write(gb.GBTR_RECORD.pack(*row))
        if footer:
            stream.write(gb.GBTR_FOOTER.pack(gb.GBTR_FOOTER_MAGIC, 24, len(rows), 0))
        else:
            stream.write(b"\\xAA\\xBB\\xCC")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: test_native_trainer.py <native-trainer.exe>")
    exe = pathlib.Path(sys.argv[1])
    with tempfile.TemporaryDirectory(prefix="gbmt-native-") as tmp:
        root = pathlib.Path(tmp)
        traces_dir = root / "traces"
        traces_dir.mkdir()
        traces = [traces_dir / f"traffic-trace-{i:03}.bin" for i in range(3)]
        for i, path in enumerate(traces):
            write_trace(path, i)
        write_trace(traces_dir / "traffic-trace-live.bin", 99, footer=False)
        candidate = root / "candidate.gbpm"
        expected = root / "expected.gbpm"

        subprocess.run([str(exe), str(traces_dir), str(candidate)], check=True)
        first = gb.build_database(traces, gap_split_us=200_000, min_bursts=5,
                                  min_sessions=2, max_cv_permille=500)
        first.processed_trace_hashes = sorted(digest(p) for p in traces)
        gb.save_database(first, expected)
        assert candidate.read_bytes() == expected.read_bytes(), "native GBPM v6 differs from Python serialization"

        first_bytes = candidate.read_bytes()
        subprocess.run([str(exe), str(traces_dir), str(candidate), str(candidate)], check=True)
        assert candidate.read_bytes() == first_bytes, "duplicate-only pass decayed or rewrote the database"

        fourth = traces_dir / "traffic-trace-003.bin"
        write_trace(fourth, 3)
        subprocess.run([str(exe), str(traces_dir), str(candidate), str(candidate)], check=True)
        incoming = gb.build_database([fourth], gap_split_us=200_000,
                                     min_bursts=5, min_sessions=2, max_cv_permille=500)
        incoming.processed_trace_hashes = [digest(fourth)]
        merged = gb.merge_databases(first, incoming, decay_permille=900)
        gb.save_database(merged, expected)
        assert candidate.read_bytes() == expected.read_bytes(), "native GBPM merge differs from Python v6"
        loaded = gb.load_database(candidate)
        assert len(loaded.processed_trace_hashes) == 4
        print("PASS: native BuildCandidate writes Python-readable GBPM v6; duplicate idempotence and incremental merge")
        

if __name__ == "__main__":
    main()
