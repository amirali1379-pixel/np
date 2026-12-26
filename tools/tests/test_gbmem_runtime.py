from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tools.gbmem_format import (
    GBTR_HEADER, GBTR_RECORD, GBTR_FOOTER,
    GBTR_MAGIC, GBTR_FOOTER_MAGIC, build_database, save_database,
)


def write_stable_runtime_trace(path: Path) -> None:
    records = []
    for flow in range(1, 4):
        base = 1_000_000 + flow * 100_000
        for timestamp in (base, base + 1_000, base + 2_000):
            records.append((timestamp, flow, 100, 0, 17, 0))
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


class PatternMemoryNativeRuntimeTests(unittest.TestCase):
    def test_windows_loader_shadow_fail_closed_reload_and_concurrent_readers(self):
        if shutil.which("cl") is None:
            self.skipTest("MSVC compiler is not available")

        root = Path(__file__).resolve().parents[2]
        source = root / "tests" / "gamebubble_pattern_memory_runtime_test.c"
        memory_source = root / "dll" / "np" / "windivert_np_gamebubble_memory.c"
        header_dir = root / "include" / "np"

        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            shim_root = work / "shim"
            shim_config = shim_root / "config"
            shim_config.mkdir(parents=True)
            (shim_config / "windivert_control_center.h").write_text(
                "#pragma once\n"
                "#define CC_LOG_INFO 1\n"
                "#define CC_LOG_ERROR 2\n"
                "#define WdxControlLogAt(...) ((void)0)\n",
                encoding="ascii",
            )
            traces = [work / "train-a.bin", work / "train-b.bin"]
            for index, trace in enumerate(traces):
                write_stable_runtime_trace(trace)
            valid_db = work / "valid.gbpm"
            save_database(
                build_database(
                    traces,
                    gap_split_us=200_000,
                    min_bursts=5,
                    min_sessions=2,
                    max_cv_permille=500,
                ),
                valid_db,
            )
            corrupt_db = work / "corrupt.gbpm"
            damaged = bytearray(valid_db.read_bytes())
            damaged[-1] ^= 0x01
            corrupt_db.write_bytes(damaged)

            executable = work / "gbmem-runtime-test.exe"
            compile_result = subprocess.run(
                [
                    "cl", "/nologo", "/W3", "/TC",
                    f"/I{shim_root}",
                    f"/I{header_dir}",
                    f"/Fe:{executable}",
                    str(source), str(memory_source),
                    str(ROOT / "dll" / "np" / "windivert_np_gamebubble_memory_trainer.c"),
                    str(ROOT / "dll" / "np" / "windivert_np_gamebubble_trainer_core.c"),
                    "/link", "bcrypt.lib",
                ],
                cwd=work,
                text=True,
                capture_output=True,
                timeout=120,
            )
            self.assertEqual(
                compile_result.returncode,
                0,
                msg=compile_result.stdout + "\n" + compile_result.stderr,
            )

            runtime_db = work / "runtime.gbpm"
            run_result = subprocess.run(
                [str(executable), str(runtime_db), str(valid_db), str(corrupt_db)],
                cwd=work,
                text=True,
                capture_output=True,
                timeout=45,
            )
            self.assertEqual(
                run_result.returncode,
                0,
                msg=run_result.stdout + "\n" + run_result.stderr,
            )
            self.assertIn("Pattern Memory runtime validation: PASS", run_result.stdout)


if __name__ == "__main__":
    unittest.main()
