from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tools.gbmem_format import build_database, save_database
from tools.tests.test_gbmem_format import write_trace


class PatternMemoryNativeRuntimeTests(unittest.TestCase):
    def test_windows_loader_shadow_fail_closed_reload_and_concurrent_readers(self):
        if shutil.which("cl") is None:
            self.skipTest("MSVC compiler is not available")

        root = Path(__file__).resolve().parents[2]
        source = root / "tests" / "gamebubble_pattern_memory_runtime_test.c"
        memory_source = root / "np-c" / "windivert_np_gamebubble_memory.c"
        header_dir = root / "np-c"

        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            traces = [work / "train-a.bin", work / "train-b.bin"]
            for index, trace in enumerate(traces):
                write_trace(trace, index)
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
                    f"/I{header_dir}",
                    f"/Fe:{executable}",
                    str(source), str(memory_source),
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
