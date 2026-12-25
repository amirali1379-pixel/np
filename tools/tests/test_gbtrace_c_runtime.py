from __future__ import annotations

import os
from pathlib import Path
import shutil
import time
import warnings
import subprocess
import tempfile
import unittest

from tools.gbmem_format import GBTR_HEADER, GBTR_RECORD, iter_trace


ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(
    os.name == "nt" and shutil.which("cl.exe"),
    "Windows MSVC trace runtime test requires cl.exe in the configured developer environment",
)
class GameBubbleTraceCRuntimeTests(unittest.TestCase):
    def test_primary_and_baseline_ring_full_drop_resume_and_shutdown(self) -> None:
        with tempfile.TemporaryDirectory(prefix="gbtrace-c-runtime-") as temporary:
            temp = Path(temporary)
            # Deliberately leave this path absent and include spaces. The C
            # runtime test sets LOCALAPPDATA here and leaves
            # TrafficTraceDirectory blank, matching the production config.
            output_dir = temp / "Local App Data With Spaces"
            shim_root = temp / "shim"
            shim_config = shim_root / "config"
            shim_config.mkdir(parents=True)
            (shim_config / "windivert_control_center.h").write_text(
                "#pragma once\n"
                "#define CC_LOG_INFO 1\n"
                "#define CC_LOG_ERROR 2\n"
                "#define CC_LOG_TRACE 3\n"
                "#define WdxControlLogAt(...) ((void)0)\n",
                encoding="ascii",
            )

            executable = temp / "gamebubble_trace_ring_runtime_test.exe"
            command = [
                "cl.exe",
                "/nologo",
                "/W4",
                "/WX",
                "/TC",
                "/DWDNP_GB_TRACE_TEST_HOOKS",
                f"/I{shim_root}",
                f"/I{ROOT / 'np-c'}",
                f"/I{ROOT / 'include'}",
                f"/I{ROOT / 'include' / 'np'}",
                str(ROOT / "tests" / "gamebubble_trace_ring_runtime_test.c"),
                str(ROOT / "dll" / "np" / "windivert_np_gamebubble_trace.c"),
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
                msg=f"MSVC trace runtime test compile failed:\n{compiled.stdout}\n{compiled.stderr}",
            )

            executed = subprocess.run(
                [str(executable), str(output_dir)],
                cwd=temp,
                capture_output=True,
                text=True,
                check=False,
                timeout=30,
            )
            self.assertEqual(
                executed.returncode,
                0,
                msg=f"GameBubble trace ring runtime test failed:\n{executed.stdout}\n{executed.stderr}",
            )
            self.assertIn("PASS GameBubble trace ring-full", executed.stdout)

            # Exercise a real forced process termination. The helper starts
            # the production writer, emits one record, then deliberately
            # never calls WdnpGbTraceStop; TerminateProcess leaves no footer.
            killed_appdata = temp / "Killed Process Local AppData"
            killed_process = subprocess.Popen(
                [str(executable), "--hold-for-kill", str(killed_appdata)],
                cwd=temp,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            try:
                killed_trace_dir = killed_appdata / "NP" / "GameBubble"
                killed_traces = []
                deadline = time.monotonic() + 15.0
                while time.monotonic() < deadline:
                    killed_traces = list(killed_trace_dir.glob("traffic-trace-*.bin"))
                    if (killed_traces and
                            killed_traces[0].stat().st_size >=
                            GBTR_HEADER.size + GBTR_RECORD.size):
                        break
                    if killed_process.poll() is not None:
                        self.fail("forced-termination fixture exited before writing a full trace record")
                    time.sleep(0.05)
                self.assertTrue(
                    killed_traces and killed_traces[0].stat().st_size >=
                    GBTR_HEADER.size + GBTR_RECORD.size,
                    "forced-termination fixture did not flush a complete record",
                )
                killed_process.terminate()
                killed_process.wait(timeout=10)
                with warnings.catch_warnings(record=True) as recovered_warnings:
                    warnings.simplefilter("always")
                    recovered_rows = list(iter_trace(killed_traces[0]))
                self.assertTrue(recovered_rows)
                self.assertTrue(all(row["recovered"] for row in recovered_rows))
                self.assertTrue(any("missing GBTR footer" in str(w.message)
                                    for w in recovered_warnings))
            finally:
                if killed_process.poll() is None:
                    killed_process.terminate()
                    killed_process.wait(timeout=10)


if __name__ == "__main__":
    unittest.main()
