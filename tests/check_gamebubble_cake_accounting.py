#!/usr/bin/env python3
"""Static contract guard for non-queueing GameBubble/CAKE coexistence."""
from pathlib import Path
cake_h = Path("np-c/windivert_np_cake.h").read_text(encoding="utf-8")
cake_c = Path("np-c/windivert_np_cake.c").read_text(encoding="utf-8")
core = Path("np-c/windivert_np_core.c").read_text(encoding="utf-8")
config_h = Path("include/np/windivert_np_config.h").read_text(encoding="utf-8")
config_c = Path("dll/np/windivert_np_config.c").read_text(encoding="utf-8")
gb = Path("dll/np/windivert_np_gamebubble.c").read_text(encoding="utf-8")
assert "WdnpCakeAccountBytes" in cake_h
account = cake_c.split("VOID WdnpCakeAccountBytes", 1)[1].split("/* Compatibility wrapper", 1)[0]
assert "EnterCriticalSection(&c->Lock)" in account
assert "AutoCal.WindowBytesOut" in account and "AutoCal.WindowBytesIn" in account
assert "Autorate.BytesInWindow" in account
assert "WdnpShaperModeComputePaceEx" in account
assert "cake_now_ns()" in account
assert "WdnpCakeProcessEx" not in account and "HeapAlloc" not in account
assert "WdnpCakeDequeueEx" not in account and "out_context_id" not in account
game = core.split("if (flow->CpuClass == WDNP_CPU_CLASS_GAMING)", 1)[1].split("/* ---- ★★ Fingerprint", 1)[0]
assert "WdnpCakeAccountBytes" in game and "WdnpCakeProcessEx" not in game
assert "WDNP_ACTION_FORWARD" in game and "EnableQosMarkingGaming" in game
assert "EnableQosMarkingGaming" in config_h
assert "EnableQosMarkingGaming  = FALSE" in config_c
assert '"EnableQosMarkingGaming",  0' in config_c
observer = gb.split("static VOID npgb_observe_tcp_rtt", 1)[1].split("/* Capture-time Relay wrapper", 1)[0]
assert "WdnpTcpRttProcessAck" in observer and "WdnpTcpRttTrackSegment" in observer
assert "WdnpRttOnSample" in observer
assert "RxLastArrivalUs" not in observer and "TxLastArrivalUs" not in observer
print("PASS: game packets remain unqueued; CAKE gets accounting-only bytes; DSCP is opt-in; TCP RTT uses seq/ACK.")


cake_stats = Path("np-c/windivert_np_cake.c").read_text(encoding="utf-8")
stats = cake_stats.split("VOID WdnpCakeGetStats", 1)[1].split("VOID WdnpCakeResetStats", 1)[0]
assert "EnterCriticalSection((LPCRITICAL_SECTION)&c->Lock)" in stats
assert "LeaveCriticalSection((LPCRITICAL_SECTION)&c->Lock)" in stats
