#!/usr/bin/env python3
"""Guard production wiring for direction-scoped GameBubble Tech resets."""
from pathlib import Path

source = Path("dll/np/windivert_np_gamebubble.c").read_text(encoding="utf-8")

def function_body(marker: str, next_marker: str) -> str:
    start = source.find(marker)
    if start < 0:
        raise SystemExit("FAIL: missing production reset function: " + marker)
    end = source.find(next_marker, start)
    if end < 0:
        raise SystemExit("FAIL: missing boundary after: " + marker)
    return source[start:end]

def require(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit("FAIL: " + message)

direction_reset = function_body(
    "static VOID npgb_reset_direction_models(",
    "static VOID npgb_l2_union_reset(",
)
logic2_reset = function_body(
    "static VOID npgb_l2_union_reset(",
    "static VOID npgb_l2_bias_score(",
)

call = "WdnpGameBubbleTechFlowResetDirection(&f->Tech, outbound ? 1 : 0);"
require(direction_reset.count(call) == 1,
        "shared Logic 0/1/3 direction reset must clear only the matching Tech direction")
require(logic2_reset.count(call) == 1,
        "Logic 2's independent reset must clear only the matching Tech direction")
require("WdnpGameBubbleTechFlowResetAll(" not in direction_reset and
        "WdnpGameBubbleTechFlowResetAll(" not in logic2_reset,
        "direction reset must never clear the opposite direction's Tech state")

print("PASS: Logic 0/1/3 and Logic 2 reset only the matching GameBubble Tech direction.")
