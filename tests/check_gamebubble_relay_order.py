#!/usr/bin/env python3
"""Static regression guard for NP-before-QoS GameBubble packet ownership."""
from pathlib import Path
import re

source = Path("windivert_relay_core.c").read_text(encoding="utf-8")

def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)

# IN: only a GameBubble candidate moves NP before QoS. Non-game traffic
# retains its previous QoS->NP ordering.
in_start = source.index("/* ─── بازنویسی dst ─── */")
in_end = source.index('BOOL send_ok = rly_send_checked("IN"', in_start)
in_path = source[in_start:in_end]
in_candidate = in_path.index("rly_is_gamebubble_candidate(pkt, rlen")
in_branch = in_path.index("if (game_candidate)", in_candidate)
in_np_candidate = in_path.index("rly_np_process_packet(pkt, rlen", in_branch)
in_qos = in_path.index("WqeProcessBridge(pkt, &qos_len", in_branch)
in_np_normal = in_path.index("rly_np_process_packet(pkt, qos_len")
require(in_candidate < in_branch < in_np_candidate < in_qos < in_np_normal,
        "IN candidate must use NP->bypass; non-game must retain QoS->NP")

# OUT follows the same candidate-only split.
out_start = source.index("/* ★ QoS (فقط OUT) + NP")
out_end = source.index("InterlockedIncrement64(&g_rly.OutRewritten)", out_start)
out_path = source[out_start:out_end]
out_candidate = out_path.index("rly_is_gamebubble_candidate(pkt, len")
out_branch = out_path.index("if (game_candidate)", out_candidate)
out_np_candidate = out_path.index("rly_np_process_packet(pkt, len", out_branch)
out_qos = out_path.index("WqeProcessBridge(pkt, &qos_len", out_branch)
out_np_normal = out_path.index("rly_np_process_packet(pkt, qos_len")
require(out_candidate < out_branch < out_np_candidate < out_qos < out_np_normal,
        "OUT candidate must use NP->bypass; non-game must retain QoS->NP")

# Deferred QoS sends still process NP once, but only for non-game traffic.
cb_start = source.index("BOOL WinDivertRelaySendQueuedPacket(")
cb_end = source.index("static WDMT_HOOK_RESULT RelayProcessHook(", cb_start)
callback = source[cb_start:cb_end]
require("rly_np_process_packet" in callback,
        "non-game QoS deferred send must retain its NP processing")
require("return WinDivertSend(wd, pkt, len, wlen, addr);" in callback,
        "QoS deferred send callback must retain the terminal send")

# Candidate API must honor the GameBubble enable switch, configured ports,
# and learned fingerprint flows.
np_source = Path("np-c/windivert_np.c").read_text(encoding="utf-8")
require("g_np_core.Cfg.GameBubble.Enabled &&" in np_source,
        "disabled GameBubble must not change QoS behavior")
require("WdnpFlowIsGamePort(&g_np_core.Cfg, src_port)" in np_source and
        "WdnpGameBubbleContainsFlow(&g_np_core.GameBubble, key)" in np_source,
        "NP candidate API must cover configured ports and learned flows")
helper_matches = list(re.finditer(r"(?m)^static BOOL rly_is_gamebubble_candidate\(", source))
require(len(helper_matches) >= 2, "GameBubble candidate helper definition missing")
helper_start = helper_matches[-1].start()
helper_end = source.index("/* Non-game packets deferred by QoS", helper_start)
helper = source[helper_start:helper_end]
require("WinDivertNpGameBubbleIsCandidate(&key" in helper,
        "Relay must use NP's canonical game-candidate check")

print("PASS: GameBubble candidates enter NP before QoS in both Relay directions")
print("PASS: non-game traffic retains its existing QoS->NP ordering")
print("PASS: deferred non-game QoS sends retain their NP processing")
print("PASS: Relay candidate checks use NP configured ports and learned flows")
