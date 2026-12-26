#!/usr/bin/env python3
"""Guard single-owner, direction-scoped GameBubble Tech reset wiring."""
from pathlib import Path

main_source = Path("dll/np/windivert_np_gamebubble.c").read_text(encoding="utf-8")
logic2_source = Path("dll/np/windivert_np_gamebubble_logic2.inc").read_text(encoding="utf-8")

def function_body(source: str, marker: str) -> str:
    start = source.find(marker)
    if start < 0:
        raise SystemExit("FAIL: missing production function: " + marker)
    brace = source.find("{", start)
    if brace < 0:
        raise SystemExit("FAIL: missing function body: " + marker)
    depth = 0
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

call = "WdnpGameBubbleTechFlowResetDirection(&f->Tech,"
shared_reset = function_body(main_source, "static VOID npgb_l3_reset(")
shared_dispatch = function_body(main_source, "static VOID npgb_reset_direction_models(")
logic2_reset = function_body(logic2_source, "static VOID npgb_l2_reset_direction_state(")
logic2_union_reset = function_body(main_source, "static VOID npgb_l2_union_reset(")

require(shared_reset.count(call) == 1,
        "shared Logic 0/1/3 reset owner must clear exactly the requested Tech direction")
require("npgb_l3_reset(f, TRUE);" in shared_dispatch and
        "npgb_l3_reset(f, FALSE);" in shared_dispatch,
        "shared model reset must route both directions through the Tech reset owner")
require(call not in shared_dispatch,
        "shared model reset must not reset Tech state a second time")
require(logic2_reset.count(call) == 1,
        "Logic 2 reset owner must clear exactly the requested Tech direction")
require(call not in logic2_union_reset,
        "Logic 2 union cleanup must not duplicate the Tech reset")
require("WdnpGameBubbleTechFlowResetAll(" not in shared_reset and
        "WdnpGameBubbleTechFlowResetAll(" not in logic2_reset,
        "direction reset must never clear the opposite direction's Tech state")

print("PASS: Logic 0/1/3 and Logic 2 use one direction-scoped Tech reset owner each.")
