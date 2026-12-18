#!/usr/bin/env python3
"""Guard production CAKE shaper use of tested saturating arithmetic."""
from pathlib import Path
source = Path("np-c/windivert_np_cake_drr.c").read_text(encoding="utf-8")
header = Path("include/np/windivert_np_cake_arithmetic.h").read_text(encoding="utf-8")
fn = source.split("UINT32 WdnpShaperModeComputePaceEx", 1)[1].split("/* Compatibility wrapper", 1)[0]
assert "WdnpCakeComputeTransmitTimeNs" in fn
assert "WdnpCakeSaturatingAddU64" in fn
assert "UINT64_MAX / (uint64_t)packet_bytes" in header
assert "UINT64_MAX - a < b" in header
assert "WdnpCakeMulDivSatU64" in header
assert "now_ns + transmit_time_ns" not in fn
assert "next_tx + transmit_time_ns" not in fn
drr = Path("np-c/windivert_np_cake_drr.c").read_text(encoding="utf-8")
admission = drr.split("VOID WdnpDrrTinCheckAdmission", 1)[1].split("/* ============================================================ */", 1)[0]
assert "WdnpCakeMulDivSatU64" in admission
assert "WdnpCakeSaturatingAddU64" in drr
print("PASS: production shaper and DRR admission use overflow-safe, runtime-tested arithmetic helpers.")
