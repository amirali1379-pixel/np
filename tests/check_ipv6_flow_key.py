#!/usr/bin/env python3
"""Guard the production IPv6 flow-key constructor and 128-bit table identity."""
from pathlib import Path

np_h = Path("np-c/windivert_np.h").read_text(encoding="utf-8")
np_c = Path("np-c/windivert_np.c").read_text(encoding="utf-8")
helper = Path("include/np/windivert_np_flow_key.h").read_text(encoding="utf-8")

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
print("PASS: IPv6 constructor API, wire byte order and 128-bit flow identity.")
