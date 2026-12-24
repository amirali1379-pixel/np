from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]


class GameBubbleStatusContractTests(unittest.TestCase):
    def test_status_reports_shutdown_event_and_database_counts(self):
        source = (ROOT / "dll" / "np" / "windivert_np.c").read_text(encoding="utf-8")
        self.assertIn('fprintf(fp, "event=%s\\n"', source)
        self.assertIn('NpWriteGbMemStatus("shutdown"', source)
        self.assertIn('shutdown_event ? "shutdown" : "startup"', source)
        self.assertNotIn('fprintf(fp, "validation=shutdown', source)
        for key in ("database_path", "database_result", "database_stage",
                    "database_error", "database_nodes", "database_eligible_nodes"):
            self.assertIn(f'fprintf(fp, "{key}=', source)

    def test_trace_start_stage_is_started(self):
        source = (ROOT / "dll" / "np" / "windivert_np_gamebubble_trace.c").read_text(encoding="utf-8")
        self.assertIn('"started"', source)

    def test_config_targets_are_100(self):
        config = (ROOT / "np_config I Using  This Confige.ini").read_text(encoding="utf-8")
        for key in ("AdaptiveTargetHitRatePct", "InboundAdaptiveTargetHitRatePct",
                    "OutboundAdaptiveTargetHitRatePct"):
            self.assertEqual(re.findall(rf"^{key}\s*=\s*(\d+)\s*$", config, re.M), ["100"])


if __name__ == "__main__":
    unittest.main()
