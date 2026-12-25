#!/usr/bin/env python3
"""Guard the production IPv6 flow-key constructor and 128-bit table identity."""
from pathlib import Path

np_h = Path("np-c/windivert_np.h").read_text(encoding="utf-8")
np_c = Path("dll/np/windivert_np.c").read_text(encoding="utf-8")
helper = Path("include/np/windivert_np_flow_key.h").read_text(encoding="utf-8")
gameflow = Path("np-c/windivert_np_gameflow.h").read_text(encoding="utf-8")
core = Path("np-c/windivert_np_core.c").read_text(encoding="utf-8")

def require(condition, message):
    if not condition:
        raise SystemExit("FAIL: " + message)

require("VOID   WdnpKeyFromIpv6(" in np_h and "const UINT8 src_ip[16]" in np_h,
        "public IPv6 constructor must accept two exact 16-byte addresses")
start = np_c.index("VOID WdnpKeyFromIpv6(")
end = np_c.index("\n}", start) + 2
constructor = np_c[start:end]
require("WdnpFlowKeyDecodeIpv6(k->SrcIP, src_ip)" in constructor and
        "WdnpFlowKeyDecodeIpv6(k->DstIP, dst_ip)" in constructor and
        "k->Family = 6" in constructor,
        "IPv6 constructor must fill both 128-bit addresses and mark family 6")
require("WdnpFlowKeyDecodeIpv6" in helper and "p[0] << 24" in helper and
        "p[3]" in helper,
        "IPv6 wire bytes must decode in explicit network byte order")
equal_start = np_c.index("BOOL WdnpKeyEqual(")
equal_end = np_c.index("\n}", equal_start) + 2
equal = np_c[equal_start:equal_end]
require(all(f"SrcIP[{i}]" in equal and f"DstIP[{i}]" in equal for i in range(4)) and
        "a->Family" in equal and "b->Family" in equal,
        "flow equality must compare all 128 address bits and address family")
hash_start = np_c.index("UINT32 WdnpKeyHash(")
hash_end = np_c.index("\n}", hash_start) + 2
hash_fn = np_c[hash_start:hash_end]
require("i < 4" in hash_fn and "a->Family" in hash_fn,
        "flow hash must include all four words and address family")
require("typedef struct _WDNP_GAMEFLOW_TUPLE {" in gameflow and
        "uint32_t SrcIP;" in gameflow,
        "legacy IPv4-only GameFlow tuple must remain source-compatible")
require("typedef struct _WDNP_GAMEFLOW_TUPLE_V2 {" in gameflow and
        "uint32_t SrcIP[4]" in gameflow and
        "uint32_t DstIP[4]" in gameflow and
        "tuple->Family != 6u" in gameflow,
        "new GameFlow tuple API must represent full 128-bit IPv6 addresses")
require("tuple->Family == 4u" in gameflow and
        "tuple->SrcIP[0] == fake_ipv4" in gameflow,
        "NAT source rewrite must remain IPv4-only in the new API")
parser_start = core.index("BOOL WdnpCoreParseIpv6(")
parser_end = core.index("\n}", parser_start) + 2
parser_wrapper = core[parser_start:parser_end]
require("WdnpIpv6ParseL3(raw" in parser_wrapper and
        "WDNP_IPV6_MAX_EXT_HEADERS" in parser_wrapper,
        "NP core must use the bounded extension-aware IPv6 parser helper")
print("PASS: IPv6 constructor API, wire byte order and 128-bit flow identity.")
