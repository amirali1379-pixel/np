#!/usr/bin/env python3
"""Guard CAKE/COBALT queue-full semantics and arithmetic safety."""
from pathlib import Path
source = Path("np-c/windivert_np_cake_drr.c").read_text(encoding="utf-8")
header = Path("include/np/windivert_np_cake_arithmetic.h").read_text(encoding="utf-8")
fn = source.split("UINT32 WdnpShaperModeComputePaceEx", 1)[1].split("/* Compatibility wrapper", 1)[0]
assert "WdnpCakeComputeTransmitTimeNs" in fn
assert "WdnpCakeSaturatingAddU64" in fn
assert "UINT64_MAX / (uint64_t)packet_bytes" in header
assert "UINT64_MAX - a < b" in header
assert "WdnpCakeMulDivSatU64" in header
cake = Path("np-c/windivert_np_cake.c").read_text(encoding="utf-8")
call = cake.split("BOOL queue_full =", 1)[1].split("&ecn_mark);", 1)[0]
assert "flow->LenPkts >= c->Cfg.FlowLimit" in call
assert "flow->LenPkts > 0" not in call
cobalt = Path("np-c/windivert_np_cake_cobalt.c").read_text(encoding="utf-8")
assert "BOOL queue_full" in cobalt
assert "WdnpCobaltBlueUpdate(cb, now_ms, queue_full)" in cobalt
print("PASS: shaper/DRR arithmetic is saturating and COBALT BLUE only sees a truly full flow queue.")
