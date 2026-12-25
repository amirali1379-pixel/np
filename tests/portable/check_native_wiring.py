from pathlib import Path

root = Path(__file__).resolve().parents[2]
memory = (root / "dll/np/windivert_np_gamebubble_memory.c").read_text(encoding="utf-8", errors="replace")
worker = (root / "dll/np/windivert_np_gamebubble.c").read_text(encoding="utf-8", errors="replace")
trainer = (root / "dll/np/windivert_np_gamebubble_memory_trainer.c").read_text(encoding="utf-8", errors="replace")
for forbidden in ("python.exe", "CreateProcessW", "gbmem_rebuild"):
    assert forbidden not in memory, f"legacy subprocess path remains: {forbidden}"
assert "WdnpGbMemoryTrainerBuildCandidate(trace_directory, candidate_path," in memory
assert "m->Path, &config, stop_event, &result" in memory
assert "npgb_training_worker" in worker
assert "WdnpGbMemoryTrainFromTraceDirectoryEx(" in worker
assert "wdnp_gbt_merge_databases(" in trainer or "wdnp_gbt_merge_databases(" in (
    root / "dll/np/windivert_np_gamebubble_trainer_core.c"
).read_text(encoding="utf-8", errors="replace")
print("PASS: native BuildCandidate is wired to periodic TrainingThread; no Python subprocess")
