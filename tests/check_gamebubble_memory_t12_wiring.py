#!/usr/bin/env python3
"""Guard opt-in Pattern Memory soft blend and per-flow drift suppression wiring."""
from pathlib import Path

main = Path("dll/np/windivert_np_gamebubble.c").read_text(encoding="utf-8")
logic2 = Path("dll/np/windivert_np_gamebubble_logic2.inc").read_text(encoding="utf-8")
memory = Path("dll/np/windivert_np_gamebubble_memory.c").read_text(encoding="utf-8")
memory_h = Path("include/np/windivert_np_gamebubble_memory.h").read_text(encoding="utf-8")
config = Path("dll/np/windivert_np_config.c").read_text(encoding="utf-8")
config_h = Path("include/np/windivert_np_config.h").read_text(encoding="utf-8")

def function_body(source: str, marker: str) -> str:
    start = source.find(marker)
    if start < 0:
        raise SystemExit("FAIL: missing function: " + marker)
    brace = source.find("{", start)
    depth = 0
    if brace < 0:
        raise SystemExit("FAIL: missing function body: " + marker)
    for end in range(brace, len(source)):
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
            if depth == 0:
                return source[start:end + 1]
    raise SystemExit("FAIL: unterminated function: " + marker)

def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit("FAIL: " + message)

observe = function_body(memory, "VOID WdnpGbMemoryObserveEx(")
apply = function_body(memory, "UINT64 WdnpGbMemoryApplyDeadlineEx(")
drift_lookup = function_body(memory, "BOOL WdnpGbMemoryIsDriftShadow(")
l2_union = function_body(main, "static double npgb_l2_union_predict(")
capture = function_body(main, "VOID WdnpGameBubbleOnCapturePacket(")
schedule = function_body(main, "static VOID npgb_update_flow_schedule_locked(")
l2_schedule = function_body(logic2, "static VOID npgb_update_flow_schedule_l2_locked(")

require("PatternMemoryBlendMode = 0u" in config and
        "PatternMemoryDriftGuard = FALSE" in config,
        "both T12 settings must default Off")
require('CFG_U32(out->GameBubble.PatternMemoryBlendMode, "GameBubble", "PatternMemoryBlendMode", 0)' in config and
        'CFG_BOOL(out->GameBubble.PatternMemoryDriftGuard, "GameBubble", "PatternMemoryDriftGuard", 0)' in config,
        "both T12 settings must be parsed by the production config loader")
require("PatternMemoryBlendMode > 2u" in config and
        "PatternMemoryBlendMode" in config_h and
        "PatternMemoryDriftGuard" in config_h,
        "blend mode must be validated and both settings declared")

require("WdnpGbMemoryDriftObserveStep(drift_state," in observe and
        "base_interval_us" in observe and
        "DriftGuardActivations" in observe and
        "DriftGuardShadowedPackets" in observe,
        "drift scoring must compare paired base/Memory forecasts and count status")
require("WdnpGbMemoryBlendDeadline(" in apply and
        "blend_mode == 1u" in apply and
        "ShadowBlendedDeadlineUs" in apply and
        "blend_mode == 2u && logic != 2u" in apply,
        "soft blend must be Shadow/Active opt-in and must not blend Logic 2 deadlines")
require("PatternMemoryBlendMode" in schedule and
        "PatternMemoryDriftGuard" in schedule and
        "WdnpGbMemoryApplyDeadlineEx(" in schedule,
        "shared Logic 0/1/3 scheduler must pass T12 settings")
require("PatternMemoryBlendMode" in l2_schedule and
        "PatternMemoryDriftGuard" in l2_schedule and
        "WdnpGbMemoryApplyDeadlineEx(" in l2_schedule,
        "Logic 2 scheduler must preserve the same guard lifecycle")

require("WdnpGbMemoryObserveEx(" in capture and
        "memory_base_interval_us" in capture and
        "memory_drift_score_valid" in capture,
        "capture path must pass the same-packet base forecast and exclude idle gaps")
require("BOOL memory_drift_shadow" in l2_union and
        "!memory_drift_shadow" in l2_union and
        "MemoryExpertPublish" in l2_union,
        "Logic 2 must keep scoring Memory while suppressing only its Active candidate")
require("WdnpGbMemoryIsDriftShadow" in logic2,
        "Logic 2 must query the manager-owned per-flow drift state, not enlarge Flow layout")
require("state == NULL || state->DriftGuardActive" in drift_lookup,
        "Logic 2 drift lookup must fail closed if its per-flow guard state is unavailable")
require("drift_guard_activations" in memory and
        "drift_guard_shadowed_packets" in memory,
        "status JSON must expose Drift Guard activation and shadow packet counters")
require("DriftStates[GBM_DRIFT_STATE_SLOTS]" in memory and
        "Kept outside WDNP_GB_FLOW" in memory_h,
        "T12 runtime state must not change the T6 Golden-protected Flow layout")

print("PASS: T12 soft blend and per-flow drift guard are Off by default and wired without altering the database.")
