#!/usr/bin/env python3
"""Static regression guard for NP-before-QoS GameBubble packet ownership."""
from pathlib import Path
import re

source = Path("windivert_relay_core.c").read_text(encoding="utf-8")

def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)

# IN: reverse NAT must be followed by NP, then GameBubble bypass decision,
# and only then may QoS be called.
in_start = source.index("/* ─── بازنویسی dst ─── */")
in_end = source.index('BOOL send_ok = rly_send_checked("IN"', in_start)
in_path = source[in_start:in_end]
in_np = in_path.index("rly_np_process_packet(pkt, rlen")
in_game = in_path.index("rly_is_gamebubble_packet(pkt, rlen")
in_qos = in_path.index("WqeProcessBridge(pkt, &qos_len")
require(in_np < in_game < in_qos,
        "IN packet must be processed by NP and classified before QoS")

# OUT: NAT rewrite occurs before this hook section; NP must precede QoS.
out_start = source.index("/* ★ QoS (فقط OUT) + NP")
out_end = source.index("InterlockedIncrement64(&g_rly.OutRewritten)", out_start)
out_path = source[out_start:out_end]
out_np = out_path.index("rly_np_process_packet(pkt, len")
out_game = out_path.index("rly_is_gamebubble_packet(pkt, len")
out_qos = out_path.index("WqeProcessBridge(pkt, &qos_len")
require(out_np < out_game < out_qos,
        "OUT packet must be processed by NP and classified before QoS")
require("game_packet ? WQE_RESULT_PASS" in in_path,
        "IN GameBubble flow must bypass QoS")
require("game_packet ? WQE_RESULT_PASS" in out_path,
        "OUT GameBubble flow must bypass QoS")

# Deferred QoS sends must not re-enter NP after its pre-QoS observation.
cb_start = source.index("BOOL WinDivertRelaySendQueuedPacket(")
cb_end = source.index("static WDMT_HOOK_RESULT RelayProcessHook(", cb_start)
callback = source[cb_start:cb_end]
require("rly_np_process_packet" not in callback,
        "QoS deferred send callback must not process the packet in NP twice")
require("return WinDivertSend(wd, pkt, len, wlen, addr);" in callback,
        "QoS deferred send callback must retain the terminal send")

# Direction normalization must map both wire directions to client->server.
helper_matches = list(re.finditer(r"(?m)^static BOOL rly_is_gamebubble_packet\\(", source))
require(len(helper_matches) >= 2, "GameBubble tuple helper definition missing")
helper_start = helper_matches[-1].start()
helper_end = source.index("/* QoS-deferred packets", helper_start)
helper = source[helper_start:helper_end]
require("key.SrcIP[0] = parsed.SrcIP;" in helper and
        "key.DstIP[0] = parsed.DstIP;" in helper,
        "OUT canonical tuple must be RealIP->server")
require("key.SrcIP[0] = g_rly.Cfg.RealIP;" in helper and
        "key.DstIP[0] = parsed.SrcIP;" in helper,
        "IN canonical tuple must reverse server->FakeIP to client->server")

print("PASS: NP precedes QoS in both Relay directions")
print("PASS: recognized GameBubble flows bypass QoS")
print("PASS: deferred QoS sends do not process NP twice")
print("PASS: IN/OUT tuple normalization uses one canonical flow key")
