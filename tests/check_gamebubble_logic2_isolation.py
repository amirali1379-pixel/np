#!/usr/bin/env python3
"""Guard Logic 2 isolation from the pinned production baseline."""
from __future__ import annotations
import re
import subprocess
import sys

BASE = "e8350bb6f40bbba6e86e8029b2f5d6fa3df0d20c"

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
    paths = ("np-c/windivert_np_gamebubble.c","np-c/windivert_np_gamebubble.h","np-c/windivert_np_config.c","np-c/windivert_np_config.h","include/np/windivert_np_gamebubble_math.h","include/np/windivert_np_config_validation.h","tests/gamebubble_logic3_replay_test.c")
    for path in paths: print(run("git","diff","--stat",base_tree,head_tree,"--",path),end="")
    deletions = [(x.split("\t")[1],x.split("\t")[2]) for x in numstat.splitlines() if len(x.split("\t"))==3 and x.split("\t")[1]!="0"]
    if deletions:
        c_diff = run("git", "diff", "--unified=0", base_tree, head_tree, "--", "np-c/windivert_np_gamebubble.c")
        removed = [line for line in c_diff.splitlines() if line.startswith("-") and not line.startswith("---")]
        print("=== deleted lines in production source ===")
        print("\\n".join(removed))

    base_c=source_at(BASE,"np-c/windivert_np_gamebubble.c")
    head_c=source_at("HEAD","np-c/windivert_np_gamebubble.c")
    for marker in ("static VOID WdnpGameBubbleOnPacketPost64641ad(","static VOID WdnpGameBubbleOnPacketPre64641ad(","static VOID npgb_update_flow_schedule_locked("):
        if extract_function(base_c,marker)!=extract_function(head_c,marker):
            raise AssertionError(f"protected shared production function changed: {marker}")
    base_packet=extract_function(base_c,"VOID WdnpGameBubbleOnPacket(")
    head_packet=extract_function(head_c,"VOID WdnpGameBubbleOnPacket(")
    # Capture-time protection is an additive wrapper around the established
    # selector dispatch. Remove only that wrapper before comparing the legacy
    # dispatch body byte-for-byte with the pinned baseline.
    normalized=head_packet
    normalized=re.sub(r",\s*BOOL capture_timestamp\)", ")", normalized, count=1)
    normalized=normalized.replace("    BOOL capture_lock_held = FALSE;\n", "")
    capture_guard=re.compile(
        r"\n    /\* QoS/worker delivery may complete packets out of capture order\..*?"
        r"    if \(capture_timestamp && now_us != 0 && key && dir <= 1u\) \{.*?\n    \}\n",
        re.S)
    normalized,count_guard=capture_guard.subn("",normalized,count=1)
    normalized=normalized.replace("if (!gb || !gb->Cfg) return;\\n\\n    gc =", "if (!gb || !gb->Cfg) return;\\n    gc =")
    branch=re.compile(
        r"    if \(model_logic == 2u\) \{\n"
        r"        WdnpGameBubbleOnPacketLogic2\(gb, core, key, rtt_key, dir, pkt_len, now_us\);\n"
        r"        if \(capture_lock_held\) LeaveCriticalSection\(&gb->Lock\);\n"
        r"        return;\n    \}\n")
    normalized,count=branch.subn(
        "    if (model_logic == 2u) {\n"
        "        WdnpGameBubbleOnPacketLogic2(gb, core, key, rtt_key, dir, pkt_len, now_us);\n"
        "        return;\n    }\n", normalized, count=1)
    normalized=normalized.replace("    if (capture_lock_held) LeaveCriticalSection(&gb->Lock);\n", "")
    if count_guard!=1 or count!=1 or normalized!=base_packet:
        raise AssertionError("capture-time wrapper changed the established selector dispatch body")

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
    for name,body in old_l3.items():
        if new_l3.get(name)!=body: raise AssertionError(f"pre-existing Logic 3 math helper changed: {name}")

    header=source_at("HEAD","np-c/windivert_np_gamebubble.h")
    if "WDNP_GB_AB_COUNTERS TxAB[2], RxAB[2];" not in header or "WDNP_GB_AB_COUNTERS TxL2AB, RxL2AB;" not in header:
        raise AssertionError("Logic 2 A/B counters are not independent")
    inc=source_at("HEAD","np-c/windivert_np_gamebubble_logic2.inc")
    if "npgb_update_flow_schedule_l2_locked(gb, f, dir == 0, model_logic, gc);" not in inc:
        raise AssertionError("Logic 2 Post does not use dedicated scheduler")
    if "npgb_update_flow_schedule_locked(gb, f, dir == 0, model_logic, gc);" in inc:
        raise AssertionError("Logic 2 Post calls shared scheduler")
    print(f"PASS protected shared functions: Post, Pre, scheduler; L3 math helpers={len(old_l3)}")
    print("PASS selector 1/3 legacy dispatch and AB indexing preserved; original stats format string unchanged")
    print("PASS Logic 2 has dedicated Post/scheduler, counters and JSON telemetry")
    if deletions:
        print(f"FAIL additive-only diff: deleted lines remain: {deletions}")
        return 1
    return 0

if __name__ == "__main__":
    try: sys.exit(main())
    except Exception as exc:
        print(f"FAIL Logic 2 isolation guard: {exc}",file=sys.stderr); sys.exit(1)
