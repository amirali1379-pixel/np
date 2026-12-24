from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]


class NpLayoutSyncTests(unittest.TestCase):
    def test_generated_mirrors_match_actual_build_paths(self):
        result = subprocess.run([sys.executable, str(ROOT / "tools" / "sync_np_layout.py"), "--check"],
                                cwd=ROOT, capture_output=True, text=True, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS NP layout sync", result.stdout)


if __name__ == "__main__":
    unittest.main()
