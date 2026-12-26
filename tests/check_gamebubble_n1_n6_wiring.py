#!/usr/bin/env python3
"""Guard production wiring for the additive N1 Kalman and N6 Conditional experts."""
from pathlib import Path

main = Path("dll/np/windivert_np_gamebubble.c").read_text(encoding="utf-8")
logic2 = Path("dll/np/windivert_np_gamebubble_logic2.inc").read_text(encoding="utf-8")
tech = Path("include/np/windivert_np_gamebubble_tech.h").read_text(encoding="utf-8")
math = Path("include/np/windivert_np_gamebubble_math.h").read_text(encoding="utf-8")

def function_body(source: str, marker: str) -> str:
    start = source.find(marker)
    if start < 0:
        raise SystemExit("FAIL: missing function: " + marker)
    brace = source.find("{", start)
    depth = 0
    if brace < 0:
        raise SystemExit("FAIL: missing body: " + marker)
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

post = function_body(main, "static VOID WdnpGameBubbleOnPacketPost64641ad(")
l2_union = function_body(main, "static double npgb_l2_union_predict(")
select = function_body(main, "static double npgb_tech_select_candidate(")

require(post.count("npgb_tech_observe_interval(f, gc, dc, TRUE") == 1 and
        post.count("npgb_tech_observe_interval(f, gc, dc, FALSE") == 1,
        "Logic 1/3 must score and update N1/N6 independently in both directions")
require(post.count("npgb_tech_publish_candidates(") == 2 and
        post.count("npgb_tech_select_candidate(") == 2,
        "Logic 1/3 must publish and gate both directional N1/N6 candidates")
require(logic2.count("npgb_tech_observe_interval(f, gc, dc, TRUE") == 1 and
        logic2.count("npgb_tech_observe_interval(f, gc, dc, FALSE") == 1,
        "Logic 2 must score and update N1/N6 independently in both directions")
require(l2_union.count("npgb_tech_publish_candidates(") == 1 and
        "candidate[20] = kalman_candidate" in l2_union and
        "candidate[21] = conditional_candidate" in l2_union,
        "Logic 2 union must publish N1 and N6 as distinct candidates")
require("fixed_candidates[20] = candidate[20]" in l2_union and
        "fixed_candidates[21] = candidate[21]" in l2_union,
        "Logic 2 Fixed-Share must include the Active N1/N6 candidates")
require("f->TxL3UsingIncumbent" in select and
        "f->RxL3UsingIncumbent" in select,
        "Logic 3 incumbent promotion gate must remain authoritative")
require("#define WDNP_GB_L2_MAX_BLEND_EXPERT_COUNT 22u" in math and
        "#define WDNP_GB_TECH_FIXED_SHARE_EXPERTS 22u" in tech,
        "L2 blend and Fixed-Share capacities must cover the two additive experts")

print("PASS: N1/N6 are independently scored and wired for Logic 1/2/3 without bypassing the Logic 3 gate.")
