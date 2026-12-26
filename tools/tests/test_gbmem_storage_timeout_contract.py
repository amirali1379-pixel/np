from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[2]
MEMORY = (ROOT / "dll/np/windivert_np_gamebubble_memory.c").read_text(encoding="utf-8")
GAME = (ROOT / "dll/np/windivert_np_gamebubble.c").read_text(encoding="utf-8")
CONFIG = (ROOT / "dll/np/windivert_np_config.c").read_text(encoding="utf-8")
CONFIG_H = (ROOT / "include/np/windivert_np_config.h").read_text(encoding="utf-8")

class GameBubbleStorageAndTrainerContractTests(unittest.TestCase):
    def test_storage_cap_only_collects_owned_artifacts(self):
        self.assertIn("gbm_is_managed_storage_name(data.cFileName)", MEMORY)
        self.assertIn("gbm_is_primary_trace_name(name)", MEMORY)
        self.assertIn('L"-baseline.csv"', MEMORY)

    def test_storage_cap_runs_on_start_and_all_trainer_exits(self):
        self.assertIn("gbm_enforce_storage_cap(storage_directory, m->Path, L\"\")", MEMORY)
        self.assertIn("#define GBM_TRAIN_RETURN", MEMORY)
        self.assertIn('gbm_enforce_storage_cap(trace_directory, m->Path, L"")', MEMORY)

    def test_early_exit_reasons_are_persisted(self):
        self.assertIn("training_stage=%s reason=%s error=%lu", MEMORY)
        self.assertIn("error=%lu\\r\\n", MEMORY)
        for reason in ("candidate-path-overflow", "stop-requested",
                       "timeout-monitor-unavailable", "trainer-timeout",
                       "invalid-or-non-mergeable-gbpm-v6",
                       "zero-learned-pattern-observations", "atomic-publish-failed"):
            self.assertIn(reason, MEMORY)

    def test_shutdown_training_timeout_is_shorter_than_periodic_timeout(self):
        self.assertIn("completed_trace_directory, 5000u, NULL", GAME)
        self.assertIn("PatternMemoryTrainingTimeoutSeconds", GAME)
        self.assertIn("timeout_ms ? timeout_ms : 300000u", MEMORY)
        self.assertIn("WaitForMultipleObjects", MEMORY)

    def test_timeout_config_and_shutdown_bound(self):
        self.assertIn("PatternMemoryTrainingTimeoutSeconds", CONFIG_H)
        self.assertIn('"PatternMemoryTrainingTimeoutSeconds", 300', CONFIG)
        self.assertIn("PatternMemoryTrainingTimeoutSeconds > 3600u", CONFIG)
        self.assertIn("PatternMemoryTrainingTimeoutSeconds", GAME)
        self.assertIn("completed_trace_directory, 5000u, NULL", GAME)
        self.assertIn("WaitForMultipleObjects", MEMORY)
        self.assertIn("300000u, NULL", MEMORY)

if __name__ == "__main__":
    unittest.main()
