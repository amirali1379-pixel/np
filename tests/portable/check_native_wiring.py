from pathlib import Path

root = Path(__file__).resolve().parents[2]
memory = (root / "dll/np/windivert_np_gamebubble_memory.c").read_text(encoding="utf-8", errors="replace")
worker = (root / "dll/np/windivert_np_gamebubble.c").read_text(encoding="utf-8", errors="replace")
trainer = (root / "dll/np/windivert_np_gamebubble_memory_trainer.c").read_text(encoding="utf-8", errors="replace")
for forbidden in ("python.exe", "CreateProcessW", "gbmem_rebuild"):
    assert forbidden not in memory, f"legacy subprocess path remains: {forbidden}"
assert "WdnpGbMemoryTrainerBuildCandidateEx(trace_directory," in memory
assert "candidate_path, m->Path, &config, cancel_event, active_trace_path, &result" in memory
assert "gbm_append_trace_directory" not in memory
assert "gbm_command_append_quoted" not in memory
assert "gbm_is_complete_trace_file" not in memory
assert "gbmt_write_consumed_manifest(trace_directory, paths, count)" in trainer
assert "gbm_finalize_training_manifest(trace_directory" in memory
assert "gbm_retire_completed_traces" in memory
assert "gbmem-manifest.candidate" in memory
assert "gbm_append_native_training_status" in memory
assert "npgb_training_worker" in worker
assert "WdnpGbTraceGetPath(replacement, active_trace_path, MAX_PATH)" in worker
assert "WdnpGbMemoryTrainFromTraceDirectoryEx2(" in worker
assert "gbmt_same_path(full, active_trace_path)" in trainer
assert "footerless historical/crash-interrupted" in trainer
assert '#define GBM_TRAIN_RETURN' in memory
assert 'gbm_enforce_storage_cap(storage_directory, m->Path, L"")' in memory
assert 'gbm_enforce_storage_cap(trace_directory, m->Path, L"")' in memory
assert memory.count('gbm_enforce_storage_cap(trace_directory, m->Path, L"")') >= 2
publish = memory.index("MoveFileExW(candidate_path, m->Path")
assert (
    publish < memory.index('gbm_enforce_storage_cap(trace_directory, m->Path, L"")', publish)
), "successful publish must be followed by quota enforcement"

assert "wdnp_gbt_merge_databases(" in trainer or "wdnp_gbt_merge_databases(" in (
    root / "dll/np/windivert_np_gamebubble_trainer_core.c"
).read_text(encoding="utf-8", errors="replace")
print("PASS: native BuildCandidate is wired to periodic TrainingThread; no Python subprocess")
