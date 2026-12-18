#!/usr/bin/env python3
"""Guard saturating arithmetic in the production CAKE shaper."""
from pathlib import Path
s = Path("np-c/windivert_np_cake_drr.c").read_text(encoding="utf-8")
fn = s.split("UINT32 WdnpShaperModeComputePaceEx", 1)[1].split("/* Compatibility wrapper", 1)[0]
assert "UINT64_MAX / (UINT64)pkt_len" in fn
assert "UINT64_MAX >> WDNP_CAKE_TIME_PER_BYTE_SHIFT" in fn
assert "cake_sat_add_u64(now_ns, transmit_time_ns)" in fn
assert "cake_sat_add_u64(next_tx, transmit_time_ns)" in fn
assert "now_ns + transmit_time_ns" not in fn
assert "next_tx + transmit_time_ns" not in fn
print("PASS: shaper byte-time multiplication and deadline additions saturate instead of wrapping.")
