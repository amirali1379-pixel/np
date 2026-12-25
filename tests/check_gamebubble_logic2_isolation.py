#!/usr/bin/env python3
"""Guard Logic 2 isolation from the pinned production baseline."""
from __future__ import annotations
import difflib
import re
import subprocess
import sys

BASE = "c6ca4a996e11a9018f466ce24a2cb43a9c32d3d6"

def run(*args: str) -> str:
    return subprocess.run(args, check=True, text=True, capture_output=True).stdout

def source_at(ref: str, path: str) -> str:
    return run("git", "show", f"{ref}:{path}")

def extract_function(source: str, marker: str) -> str:
    pos = source.find(marker)
    if pos < 0: raise AssertionError(f"function marker missing: {marker}")
    start = source.rfind("\n", 0, pos) + 1
    brace = source.find("{", pos)
    if brace < 0: raise AssertionError(f"function body missing: {marker}")
    depth = 0; quote = None; escaped = False; line_comment = False; block_comment = False
    for i in range(brace, len(source)):
        c = source[i]; nxt = source[i + 1] if i + 1 < len(source) else ""
        if line_comment:
            if c == "\n": line_comment = False
            continue
        if block_comment:
            if c == "*" and nxt == "/": block_comment = False
            continue
        if quote:
            if escaped: escaped = False
            elif c == "\\": escaped = True
            elif c == quote: quote = None
            continue
        if c == "/" and nxt == "/": line_comment = True; continue
        if c == "/" and nxt == "*": block_comment = True; continue
        if c in ("'", '"'): quote = c; continue
        if c == "{": depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0: return source[start:i + 1]
    raise AssertionError(f"unclosed function body: {marker}")

def extract_struct(source: str, marker: str, end_marker: str) -> str:
    start = source.find(marker)
    if start < 0: raise AssertionError(f"struct marker missing: {marker}")
    end = source.find(end_marker, start)
    if end < 0: raise AssertionError(f"struct end marker missing: {end_marker}")
    return source[start:end + len(end_marker)]

def inline_l3_functions(source: str) -> dict[str, str]:
    result = {}
    for match in re.finditer(r"(?m)^[ \t]*static[ \t]+__inline\b", source):
        start = match.start(); brace = source.find("{", start)
        if brace < 0: continue
        signature = source[start:brace]
        found = re.search(r"([A-Za-z_]\w*)\s*\([^;{}]*\)\s*$", signature, re.S)
        if not found: continue
        name = found.group(1)
        if "L3" in name: result[name] = extract_function(source, name + "(")
    return result

def strip_logic2_union_helpers(source: str) -> str:
    """Exclude the explicitly Logic-2-only union helpers from shared-path
    deletion checks; their behavior is covered by the L2 production replay."""
    ranges = (
        ("static VOID npgb_l2_union_score(", "static VOID npgb_l2_bias_score"),
        ("static double npgb_l2_union_predict(", "static VOID npgb_l2_residual_reset"),
    )
    for start_marker, end_marker in ranges:
        start = source.find(start_marker)
        if start < 0:
            continue
        end = source.find(end_marker, start)
        if end < 0:
            raise AssertionError(f"unterminated Logic 2 helper: {start_marker}")
        source = source[:start] + source[end:]
    return source


def main() -> int:
    subprocess.run(["git", "fetch", "origin", BASE, "--depth=1"], check=True)
    head = run("git", "rev-parse", "HEAD").strip()
    print(f"Logic 2 isolation baseline={BASE} head={head}")
    base_tree = run("git", "rev-parse", f"{BASE}^{{tree}}").strip()
    head_tree = run("git", "rev-parse", "HEAD^{tree}").strip()
    stat = run("git", "diff", "--stat", base_tree, head_tree)
    numstat = run("git", "diff", "--numstat", base_tree, head_tree)
    print("=== git diff --stat ==="); print(stat, end="")
    print("=== git diff --numstat ==="); print(numstat, end="")
    print("=== protected path diff --stat ===")
    protected_sources = {
        "dll/np/windivert_np_gamebubble.c": ("np-c/windivert_np_gamebubble.c", "dll/np/windivert_np_gamebubble.c"),
        "include/np/windivert_np_gamebubble.h": ("np-c/windivert_np_gamebubble.h", "include/np/windivert_np_gamebubble.h"),
        "dll/np/windivert_np_config.c": ("np-c/windivert_np_config.c", "dll/np/windivert_np_config.c"),
        "include/np/windivert_np_config.h": ("np-c/windivert_np_config.h", "include/np/windivert_np_config.h"),
        "include/np/windivert_np_gamebubble_math.h": ("include/np/windivert_np_gamebubble_math.h", "include/np/windivert_np_gamebubble_math.h"),
        "include/np/windivert_np_config_validation.h": ("include/np/windivert_np_config_validation.h", "include/np/windivert_np_config_validation.h"),
        "tests/gamebubble_logic3_replay_test.c": ("tests/gamebubble_logic3_replay_test.c", "tests/gamebubble_logic3_replay_test.c"),
    }
    for path in protected_sources:
        print(f"{path}: baseline -> current")
    protected_paths = protected_sources
    expected_removed_lines = {
        "include/np/windivert_np_config_validation.h": [
            '            npcfgv_iequals(key, "L3EnableBestExpertOverride")) {',
            '            maximum = 0x003FFFFFu;',
            '            range = "0..4194303 (bits 0..21)";',
        ],
        "include/np/windivert_np_config.h": [
            '#define WDNP_GB_L2_TECHNIQUE_DISABLE_VALID_MASK 0x001FFFFFu',
            '    UINT32 L2TechniqueDisableMask; /* D7 bits 0..21; bit 21 restores confidence gating */',
        ],
        "include/np/windivert_np_gamebubble_math.h": [
            '    double weights[WDNP_GB_L2_EXPERT_COUNT];',
            '    double losses[WDNP_GB_L2_EXPERT_COUNT];',
            '        expert_count==0u || expert_count>WDNP_GB_L2_EXPERT_COUNT)',
            '       expert_count>WDNP_GB_L2_EXPERT_COUNT||regime>=4u)return 0;',
        ],
        "dll/np/windivert_np_config.c": [
            '#include "../include/np/windivert_np_config_validation.h"',
            '#include "../windivert_config.h"',
        ],
        "dll/np/windivert_np_gamebubble.c": [
            r'#include "..\include\np\windivert_np_gamebubble_math.h"',
            '    if (evicted)',
            '        if (gc->EnableOutboundTailErrorLead) {',
            '        if (gc->EnableOutboundTailErrorLead) {',
            '            if (f->TxSamples >= dc->PredictionErrorMinSamples) {',
            '            if (f->TxSamples >= dc->PredictionErrorMinSamples) {',
            '                    gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *',
            '                    gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *',
            '                    gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *',
            '            } else if (f->TxSamples >= dc->PredictionErrorMinSamples) {',
            '            } else if (f->TxSamples >= dc->PredictionErrorMinSamples) {',
            '            if (!tx_change_point || dc->ChangePointPriorForecastCalibration) {',
            '            if (!tx_change_point || dc->ChangePointPriorForecastCalibration) {',
            '        if (gc->EnableInboundTailErrorLead) {',
            '        if (gc->EnableInboundTailErrorLead) {',
            '            if (f->RxSamples >= dc->PredictionErrorMinSamples) {',
            '            if (f->RxSamples >= dc->PredictionErrorMinSamples) {',
            '                    gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *',
            '            } else if (f->RxSamples >= dc->PredictionErrorMinSamples) {',
            '            } else if (f->RxSamples >= dc->PredictionErrorMinSamples) {',
            '            if (!rx_change_point || dc->ChangePointPriorForecastCalibration) {',
            '            if (!rx_change_point || dc->ChangePointPriorForecastCalibration) {',
            '    UINT32 armed = 0, i;',
            '                if (gc->EnableOutbound && f->TxBurstCount == 0 &&',
            '                    f->TxLastArrivalUs != 0 && f->TxEligibleDeadlineUs != 0) {',
            '                        f->TxNextArrivalUs = npgb_prediction_deadline(',
            '                        f->TxEnsemblePredIntervalUs = (double)stable_tick;',
            '                        f->TxEligibleDeadlineUs = f->TxNextArrivalUs;',
            '                if (gc->EnableInbound && f->RxBurstCount == 0 &&',
            '                    f->RxLastArrivalUs != 0 && f->RxEligibleDeadlineUs != 0) {',
            '                        f->RxNextArrivalUs = npgb_prediction_deadline(',
            '                        f->RxEnsemblePredIntervalUs = (double)stable_tick;',
            '                        f->RxEligibleDeadlineUs = f->RxNextArrivalUs;',
            '    SIZE_T cap = 14000;',
        ],
        "include/np/windivert_np_gamebubble.h": [
            '#include "../include/np/windivert_np_gamebubble_math.h"',
        ],
        "tests/gamebubble_logic3_replay_test.c": [
            '#include "../include/np/windivert_np_gamebubble_math.h"',
            '#include "../include/np/windivert_np_config_validation.h"',
        ],
    }
    deletions = []
    for path, (base_path, head_path) in protected_paths.items():
        before = source_at(BASE, base_path)
        after = source_at("HEAD", head_path)
        if path == "dll/np/windivert_np_gamebubble.c":
            before = strip_logic2_union_helpers(before)
            after = strip_logic2_union_helpers(after)
        actual_removed = [
            line[2:] for line in difflib.ndiff(before.splitlines(), after.splitlines())
            if line.startswith("- ")
        ]
        expected = expected_removed_lines.get(path, [])
        if sorted(actual_removed) != sorted(expected):
            deletions.append((path, actual_removed, expected))
    qos_changes = run("git", "diff", "--name-only", base_tree, head_tree, "--", "QOS-c")
    changed_qos = {line for line in qos_changes.splitlines() if line}
    allowed_qos = {
        "QOS-c/qos_engine/wqe_core.c",
        "QOS-c/qos_engine/wqe_gamebubble_override.h",
        "QOS-c/qos_engine/wqe_nm_common.h",
    }
    if changed_qos - allowed_qos:
        raise AssertionError(f"unexpected QoS changes: {sorted(changed_qos - allowed_qos)}")
    if "QOS-c/qos_engine/wqe_nm_common.h" in changed_qos:
        base_nm_common = source_at(BASE, "QOS-c/qos_engine/wqe_nm_common.h")
        head_nm_common = source_at("HEAD", "QOS-c/qos_engine/wqe_nm_common.h")
        head_nm_common = head_nm_common.replace(
            '#include "windivert_np_udp_engine.h"',
            '#include "../../np/windivert_np_udp_engine.h"',
        )
        head_nm_common = head_nm_common.replace(
            '#include "windivert_np_mtu_activator.h"',
            '#include "../../np/windivert_np_mtu_activator.h"',
        )
        if head_nm_common != base_nm_common:
            raise AssertionError("wqe_nm_common.h may only adjust the two NP header include paths")
    if changed_qos:
        base_qos = source_at(BASE, "QOS-c/qos_engine/wqe_core.c")
        qos_source = source_at("HEAD", "QOS-c/qos_engine/wqe_core.c")
        base_game_check = extract_function(base_qos, "static __forceinline BOOL WqeIsGamingBehavior(")
        head_game_check = extract_function(qos_source, "static __forceinline BOOL WqeIsGamingBehavior(")
        head_game_check = head_game_check.replace(",\n                                                BOOL np_game_override", "")
        head_game_check = head_game_check.replace("return WqeGameBubblePassesClassifierVeto(np_game_override, TRUE);", "return FALSE;")
        head_game_check = head_game_check.replace("    if (np_game_override) return TRUE;\n\n", "")
        if head_game_check != base_game_check:
            raise AssertionError("legacy QoS classifier/endpoint/warmup heuristics changed beyond the additive NP override")
        base_action_start = base_qos.index("if (has_action) {\n        int is_game_traffic")
        head_action_start = qos_source.index("if (has_action) {\n        int is_game_traffic")
        def braced_block(source, start):
            opening = source.index("{", start)
            depth = 0
            for index in range(opening, len(source)):
                if source[index] == "{":
                    depth += 1
                elif source[index] == "}":
                    depth -= 1
                    if depth == 0:
                        return source[start:index + 1]
            raise AssertionError("unterminated QoS game safety block")
        base_action = braced_block(base_qos, base_action_start)
        head_action = braced_block(qos_source, head_action_start)
        head_action = head_action.replace("WqeIsGamingBehavior(flow, &parsed, now, np_game_override)", "WqeIsGamingBehavior(flow, &parsed, now)")
        head_action = head_action.replace("            WqeIsGamingBehavior(flow, &parsed, now);", "            (flow && WqeIsGamingBehavior(flow, &parsed, now));")
        if head_action != base_action:
            raise AssertionError("QoS delay/pacing/rate-limit/drop/DSCP action override changed beyond the NP identity input")
        relay_source = source_at("HEAD", "windivert_relay_core.c")
        if relay_source.count("WqeProcessBridge(") < 2:
            raise AssertionError("both Relay directions must continue through WqeProcessBridge")
        helper_source = source_at("HEAD", "QOS-c/qos_engine/wqe_gamebubble_override.h")
        if (
            '#include "windivert_np.h"' not in qos_source
            or "WinDivertNpIsGameFlow(" not in qos_source
            or "WqeGameBubblePassesClassifierVeto(np_game_override" not in qos_source
            or qos_source.count("WinDivertNpIsGameFlow(") != 1
        ):
            raise AssertionError("QoS changes must be limited to one read-only NP identity query and the existing game override")
        if "return np_game_override || !classifier_veto;" not in helper_source:
            raise AssertionError("positive NP identity must win the existing classifier veto")
    if deletions:
        print("=== unexpected deleted lines in protected paths ===")
        for path, actual, expected in deletions:
            print(f"{path}: actual={actual!r} expected={expected!r}")

    base_c=source_at(BASE,"np-c/windivert_np_gamebubble.c")
    head_c=source_at("HEAD","dll/np/windivert_np_gamebubble.c")
    def normalize_idle_gap_error_guards(body: str) -> str:
        body = body.replace("if (!idle_gap && gc->EnableOutboundTailErrorLead)", "if (gc->EnableOutboundTailErrorLead)")
        body = body.replace("if (!idle_gap && gc->EnableInboundTailErrorLead)", "if (gc->EnableInboundTailErrorLead)")
        body = body.replace("if (!idle_gap && f->TxSamples >= dc->PredictionErrorMinSamples)", "if (f->TxSamples >= dc->PredictionErrorMinSamples)")
        body = body.replace("if (!idle_gap && f->RxSamples >= dc->PredictionErrorMinSamples)", "if (f->RxSamples >= dc->PredictionErrorMinSamples)")
        body = body.replace("if (!idle_gap && (!tx_change_point || dc->ChangePointPriorForecastCalibration))", "if (!tx_change_point || dc->ChangePointPriorForecastCalibration)")
        body = body.replace("if (!idle_gap && (!rx_change_point || dc->ChangePointPriorForecastCalibration))", "if (!rx_change_point || dc->ChangePointPriorForecastCalibration)")
        body = body.replace(
            """            if (model_logic == 3u)
                tx_change_point = npgb_bocpd_change_point(
                    f, TRUE, model_logic, now_us, delta, idle_gap, gc) ||
                    tx_change_point;
""", "")
        body = body.replace(
            """            if (model_logic == 3u)
                rx_change_point = npgb_bocpd_change_point(
                    f, FALSE, model_logic, now_us, delta, idle_gap, gc) ||
                    rx_change_point;
""", "")
        body = body.replace(
            """                if (model_logic == 3u)
                    WdnpGameBubbleTechBocpdReset(&f->Tech.TxBocpd);
""", "")
        body = body.replace(
            """                if (model_logic == 3u)
                    WdnpGameBubbleTechBocpdReset(&f->Tech.RxBocpd);
""", "")
        body = body.replace("} else if (!idle_gap && f->TxSamples >= dc->PredictionErrorMinSamples)", "} else if (f->TxSamples >= dc->PredictionErrorMinSamples)")
        body = body.replace("} else if (!idle_gap && f->RxSamples >= dc->PredictionErrorMinSamples)", "} else if (f->RxSamples >= dc->PredictionErrorMinSamples)")
        body = body.replace(
            "if (!idle_gap)\n                        gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *\n                        gb->PostArmJitterUs + arm_jitter_alpha * (double)ae;",
            "gb->PostArmJitterUs = (1.0 - arm_jitter_alpha) *\n                        gb->PostArmJitterUs + arm_jitter_alpha * (double)ae;")
        return body
    def normalize_n1_n6_expert_wiring(body: str, is_post_path: bool) -> str:
        observe_calls = (
            "        npgb_tech_observe_interval(f, gc, dc, TRUE, model_logic, delta, idle_gap);\n",
            "        npgb_tech_observe_interval(f, gc, dc, FALSE, model_logic, delta, idle_gap);\n",
        )
        tx_publish = """            {
                double kalman_candidate = 0.0, conditional_candidate = 0.0;
                BOOL kalman_valid = FALSE, conditional_valid = FALSE;
                npgb_tech_publish_candidates(f, gc, dc, TRUE, model_logic,
                    pkt_len, p, &kalman_candidate, &kalman_valid,
                    &conditional_candidate, &conditional_valid);
                (void)kalman_valid;
                (void)conditional_valid;
                p = npgb_tech_select_candidate(f, gc, TRUE, model_logic,
                    p, kalman_candidate, conditional_candidate);
            }
"""
        rx_publish = """            {
                double kalman_candidate = 0.0, conditional_candidate = 0.0;
                BOOL kalman_valid = FALSE, conditional_valid = FALSE;
                npgb_tech_publish_candidates(f, gc, dc, FALSE, model_logic,
                    pkt_len, p, &kalman_candidate, &kalman_valid,
                    &conditional_candidate, &conditional_valid);
                (void)kalman_valid;
                (void)conditional_valid;
                p = npgb_tech_select_candidate(f, gc, FALSE, model_logic,
                    p, kalman_candidate, conditional_candidate);
            }
"""
        if is_post_path:
            if any(body.count(call) != 1 for call in observe_calls):
                raise AssertionError("Logic 1/3 N1/N6 observation hooks changed unexpectedly")
            if body.count(tx_publish) != 1 or body.count(rx_publish) != 1:
                raise AssertionError("Logic 1/3 N1/N6 publish/select blocks changed unexpectedly")
            for call in observe_calls:
                body = body.replace(call, "", 1)
            body = body.replace(tx_publish, "", 1)
            body = body.replace(rx_publish, "", 1)
        elif any(token in body for token in (
            "npgb_tech_observe_interval(", "npgb_tech_publish_candidates(",
            "npgb_tech_select_candidate(")):
            raise AssertionError("Logic 0 Pre path must not acquire N1/N6 predictor hooks")
        return body

    for marker in ("static VOID WdnpGameBubbleOnPacketPost64641ad(","static VOID WdnpGameBubbleOnPacketPre64641ad("):
        base_function = extract_function(base_c,marker)
        head_function = extract_function(head_c,marker)
        is_post_path = "Post64641ad" in marker
        normalized = normalize_idle_gap_error_guards(head_function)
        normalized = normalize_n1_n6_expert_wiring(normalized, is_post_path)
        if normalized != base_function:
            raise AssertionError(f"protected shared production function changed beyond explicitly guarded N1/N6 and idle-gap hooks: {marker}")

    # Tick's stable-cadence anchor may rebuild only EligibleDeadlineUs.
    # Normalize exactly the old three assignments per direction; every other
    # Tick statement must remain byte-identical to the pinned production base.
    tick_base = "817c201476b645f404a017ef60bdd52536b2791f"
    subprocess.run(["git", "fetch", "origin", tick_base, "--depth=1"], check=True)
    tick_base_source = source_at(tick_base, "dll/np/windivert_np_gamebubble.c")
    tick_marker = "VOID WdnpGameBubbleTick("
    base_tick = extract_function(tick_base_source, tick_marker)
    head_tick = extract_function(head_c, tick_marker)
    old_tx_anchor = """                        f->TxNextArrivalUs = npgb_prediction_deadline(
                            f->TxLastArrivalUs, (double)stable_tick);
                        f->TxEnsemblePredIntervalUs = (double)stable_tick;
                        f->TxEligibleDeadlineUs = f->TxNextArrivalUs;"""
    new_tx_anchor = """                        UINT64 base_deadline = npgb_prediction_deadline(
                            f->TxLastArrivalUs, (double)stable_tick);
                        npgb_apply_tick_anchor_deadline(gb, f, TRUE,
                            gc->OutboundUseResetBasedModelLogic,
                            base_deadline, gc,
                            l2_effective_gc_ready ? &l2_effective_gc : NULL);"""
    old_rx_anchor = """                        f->RxNextArrivalUs = npgb_prediction_deadline(
                            f->RxLastArrivalUs, (double)stable_tick);
                        f->RxEnsemblePredIntervalUs = (double)stable_tick;
                        f->RxEligibleDeadlineUs = f->RxNextArrivalUs;"""
    new_rx_anchor = """                        UINT64 base_deadline = npgb_prediction_deadline(
                            f->RxLastArrivalUs, (double)stable_tick);
                        npgb_apply_tick_anchor_deadline(gb, f, FALSE,
                            gc->InboundUseResetBasedModelLogic,
                            base_deadline, gc,
                            l2_effective_gc_ready ? &l2_effective_gc : NULL);"""
    if head_tick.count(new_tx_anchor) != 1 or head_tick.count(new_rx_anchor) != 1:
        raise AssertionError("Tick must contain exactly one known selector-aware anchor replacement per direction")
    normalized_tick = head_tick.replace(new_tx_anchor, old_tx_anchor, 1)
    normalized_tick = normalized_tick.replace(new_rx_anchor, old_rx_anchor, 1)
    l2_tick_declarations = """    WDNP_CFG_GAME_BUBBLE l2_effective_gc;
    BOOL l2_effective_gc_ready = FALSE;
"""
    l2_tick_setup = """    if (do_anchor &&
        (gc->OutboundUseResetBasedModelLogic == 2u ||
         gc->InboundUseResetBasedModelLogic == 2u)) {
        npgb_l2_make_effective_config(gc, &l2_effective_gc);
        l2_effective_gc_ready = TRUE;
    }
"""
    if normalized_tick.count(l2_tick_declarations) != 1 or normalized_tick.count(l2_tick_setup) != 1:
        raise AssertionError("Tick must prepare the Logic 2 effective deadline config exactly once per Tick")
    normalized_tick = normalized_tick.replace(l2_tick_declarations, "", 1)
    normalized_tick = normalized_tick.replace(l2_tick_setup, "", 1)
    if normalized_tick != base_tick:
        raise AssertionError("WdnpGameBubbleTick changed beyond the exact EligibleDeadline-only anchor replacement")

    # Eviction may add exactly one deadline-cache rebuild beside the
    # existing RX lead-error rebuild. All other npgb_find behavior stays T1-identical.
    find_marker = "static WDNP_GB_FLOW *npgb_find("
    base_find = extract_function(tick_base_source, find_marker)
    head_find = extract_function(head_c, find_marker)
    old_eviction = """    if (evicted)
        npgb_recompute_rx_lead_error_locked(gb);"""
    new_eviction = """    if (evicted) {
        npgb_recompute_rx_lead_error_locked(gb);
        npgb_recompute_deadline_caches_locked(gb);
    }"""
    if head_find.count(new_eviction) != 1:
        raise AssertionError("npgb_find must rebuild deadline caches exactly once after eviction")
    normalized_find = head_find.replace(new_eviction, old_eviction, 1)
    if normalized_find != base_find:
        raise AssertionError("npgb_find changed beyond the exact eviction deadline-cache rebuild")

    # Pattern Memory is an independent, opt-in deadline layer. The shared
    # predictor/scheduler body must remain byte-identical after removing only
    # this exact additive hook; any other scheduler edit still fails.
    scheduler_marker = "static VOID npgb_update_flow_schedule_locked("
    base_scheduler = extract_function(base_c, scheduler_marker)
    head_scheduler = extract_function(head_c, scheduler_marker)
    memory_deadline_hook = """    if (gb->PatternMemory &&
        (outbound ? gc->PatternMemoryOutboundMode : gc->PatternMemoryInboundMode) != 0u) {
        new_deadline = WdnpGbMemoryApplyDeadlineEx(
            gb->PatternMemory, &f->PatternMemory[outbound ? 0u : 1u],
            outbound ? 0u : 1u, model_logic,
            outbound ? gc->PatternMemoryOutboundMode : gc->PatternMemoryInboundMode,
            gc->EnablePredictiveTimer,
            outbound ? gc->EnableOutbound : gc->EnableInbound,
            prediction_allowed, gc->PatternMemoryColdArm,
            gc->PatternMemoryColdPackets, gc->PatternMemoryBlendMode,
            gc->PatternMemoryDriftGuard, WdnpNowUs(), new_deadline);
        if (outbound) f->TxEligibleDeadlineUs = new_deadline;
        else f->RxEligibleDeadlineUs = new_deadline;
    }
"""
    if head_scheduler.count(memory_deadline_hook) != 1:
        raise AssertionError("shared scheduler must contain exactly one known opt-in Pattern Memory hook")
    if head_scheduler.replace(memory_deadline_hook, "", 1) != base_scheduler:
        raise AssertionError("shared scheduler changed beyond the exact additive Pattern Memory hook")

    capture = extract_function(head_c, "VOID WdnpGameBubbleOnCapturePacket(")
    if (
        capture.count("WdnpGbMemoryObserveEx(") != 1
        or "memory_logic = (dir == 0u) ?" not in capture
        or "PatternMemoryOutboundMode != 0u" not in capture
        or "PatternMemoryInboundMode != 0u" not in capture
    ):
        raise AssertionError("Pattern Memory observation must be mode-gated and use the selected per-direction logic")

    l2_source = source_at("HEAD", "dll/np/windivert_np_gamebubble_logic2.inc")
    if l2_source.count("WdnpGbMemoryApplyDeadlineEx(") != 1:
        raise AssertionError("Logic 2 must use exactly one independent Pattern Memory deadline hook")

    config_source = source_at("HEAD", "dll/np/windivert_np_config.c")
    if (
        "out->GameBubble.PatternMemoryInboundMode = 0u;" not in config_source
        or "out->GameBubble.PatternMemoryOutboundMode = 0u;" not in config_source
        or "out->GameBubble.PatternMemoryBlendMode = 0u;" not in config_source
        or "out->GameBubble.PatternMemoryDriftGuard = FALSE;" not in config_source
    ):
        raise AssertionError("Pattern Memory must remain disabled by default")

    memory_source = source_at("HEAD", "dll/np/windivert_np_gamebubble_memory.c")
    memory_apply = extract_function(memory_source, "UINT64 WdnpGbMemoryApplyDeadlineEx(")
    for required in (
        "mode != 2u",
        "!predictive_enabled",
        "!direction_enabled",
        "!prediction_allowed",
        "f->PredictedDeadlineUs == 0u",
        "logic > 3u",
    ):
        if required not in memory_apply:
            raise AssertionError(f"Pattern Memory override is missing fail-closed gate: {required}")

    # The existing Tick anchor must not erase a live Pattern Memory override.
    for required in (
        "f->PatternMemory[0].MemoryOverrideActive == 0u",
        "f->PatternMemory[1].MemoryOverrideActive == 0u",
        "SIZE_T cap = 22000;",
        "memory_generation",
    ):
        if required not in head_c:
            raise AssertionError(f"Pattern Memory Tick/diagnostic integration is missing: {required}")

    validation_source = source_at("HEAD", "include/np/windivert_np_config_validation.h")
    if (
        'npcfgv_iequals(key, "TrafficTraceEnabled")' not in validation_source
        or 'npcfgv_iequals(key, "PatternMemoryColdArm")' not in validation_source
        or 'npcfgv_iequals(key, "PatternMemoryDriftGuard")' not in validation_source
        or 'npcfgv_iequals(key, "PatternMemoryBlendMode")' not in validation_source
    ):
        raise AssertionError("Pattern Memory boolean config keys must be validated")

    base_packet=extract_function(base_c,"VOID WdnpGameBubbleOnPacket(")
    head_packet=extract_function(head_c,"VOID WdnpGameBubbleOnPacket(")
    if base_packet != head_packet:
        raise AssertionError("legacy GameBubble OnPacket dispatch changed; capture-time handling must stay in its additive wrapper")

    base_stats=extract_function(base_c,"char *WdnpGameBubbleStatsJson(")
    head_stats=extract_function(head_c,"char *WdnpGameBubbleStatsJson(")
    def format_block(body: str) -> str:
        start=body.find("_snprintf_s(buf, cap, _TRUNCATE,")
        end=body.find("gb->Cfg->GameBubble.Enabled",start)
        if start<0 or end<0: raise AssertionError("original shared stats format string not found")
        return body[start:end]
    if format_block(base_stats)!=format_block(head_stats):
        raise AssertionError("pre-existing shared stats JSON format string changed")

    old_l3=inline_l3_functions(source_at(BASE,"include/np/windivert_np_gamebubble_math.h"))
    new_l3=inline_l3_functions(source_at("HEAD","include/np/windivert_np_gamebubble_math.h"))

    # These two helpers retain their historical L3-prefixed names but are
    # called exclusively by the Logic 2 unrestricted union. T11 expanded
    # their bounded candidate capacity from the 19 legacy L2 experts to 20
    # slots so Pattern Memory can be scored independently. Normalize only
    # that exact capacity token before the L3 byte-equivalence comparison;
    # every other token in both helper bodies must remain identical.
    l2_capacity_refs = {
        "WdnpGameBubbleL3BlendWithEvidenceMinN": 3,
        "WdnpGameBubbleL3BestExpertOverrideN": 1,
    }
    for name,body in old_l3.items():
        current = new_l3.get(name)
        if name in l2_capacity_refs:
            if current is None or current.count("WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT") != l2_capacity_refs[name]:
                raise AssertionError(f"unexpected Logic 2 capacity edit in {name}")
            current = current.replace(
                "WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT", "WDNP_GB_L2_EXPERT_COUNT")
        if current != body:
            raise AssertionError(f"pre-existing Logic 3 math helper changed: {name}")

    # Prove the capacity-expanded helpers are consumed only by the Logic 2
    # union, not by the Logic 3 predictor.
    l2_union = extract_function(head_c, "static double npgb_l2_union_predict(")
    l3_predict = extract_function(head_c, "static double npgb_l3_predict(")
    for helper in ("WdnpGameBubbleL3BlendWithEvidenceMinN(",
                   "WdnpGameBubbleL3BestExpertOverrideN("):
        if l2_union.count(helper) != 1 or helper in l3_predict:
            raise AssertionError(f"{helper[:-1]} must remain exclusive to the Logic 2 union")

    header=source_at("HEAD","include/np/windivert_np_gamebubble.h")
    if "WDNP_GB_AB_COUNTERS TxAB[2], RxAB[2];" not in header or "WDNP_GB_AB_COUNTERS TxL2AB, RxL2AB;" not in header:
        raise AssertionError("Logic 2 A/B counters are not independent")
    base_memory_header = source_at(BASE, "include/np/windivert_np_gamebubble_memory.h")
    head_memory_header = source_at("HEAD", "include/np/windivert_np_gamebubble_memory.h")
    flow_marker = "typedef struct _WDNP_GB_MEMORY_FLOW {"
    flow_end = "} WDNP_GB_MEMORY_FLOW;"
    if extract_struct(base_memory_header, flow_marker, flow_end) != extract_struct(
        head_memory_header, flow_marker, flow_end
    ):
        raise AssertionError("T12 must keep the T6 Golden-protected WDNP_GB_MEMORY_FLOW layout byte-identical")
    inc=source_at("HEAD","dll/np/windivert_np_gamebubble_logic2.inc")
    if "npgb_update_flow_schedule_l2_locked(gb, f, dir == 0, model_logic, gc);" not in inc:
        raise AssertionError("Logic 2 Post does not use dedicated scheduler")
    if "npgb_update_flow_schedule_locked(gb, f, dir == 0, model_logic, gc);" in inc:
        raise AssertionError("Logic 2 Post calls shared scheduler")
    print(f"PASS protected shared functions: Post, Pre, scheduler; L3 math helpers={len(old_l3)}")
    print("PASS legacy OnPacket dispatch unchanged; original stats format string unchanged")
    print("PASS Logic 2 has dedicated Post/scheduler, counters and JSON telemetry")
    if deletions:
        print(f"FAIL protected-path additive-only diff: deleted lines remain: {deletions}")
        return 1
    return 0

if __name__ == "__main__":
    try: sys.exit(main())
    except Exception as exc:
        print(f"FAIL Logic 2 isolation guard: {exc}",file=sys.stderr); sys.exit(1)
