#!/usr/bin/env python3
"""Regression guard for bidirectional Fingerprint flow identity."""
from pathlib import Path
import re

source = Path("np-c/windivert_np_core.c").read_text(encoding="utf-8")
start = source.index("/* Fingerprint — جهت واقعی */")
end = source.index("/* Cadence */", start)
block = source[start:end]

required = {
    "packet samples use canonical bidirectional GameBubble key":
        r"WdnpFingerprintOnPacket\(&c->Fingerprint,\s*&game_key,\s*len,\s*fp_dir,\s*now_ms\)",
    "classification reads the same canonical key":
        r"WdnpFingerprintGetType\(&c->Fingerprint,\s*&game_key\)",
    "confidence reads the same canonical key":
        r"WdnpFingerprintGetConfidence\(&c->Fingerprint,\s*&game_key\)",
    "rate statistics read the same canonical key":
        r"WdnpFingerprintGetRateStats\(&c->Fingerprint,\s*&game_key,",
    "packet direction remains explicit":
        r"fp_dir\s*=\s*\(dir\s*==\s*WDNP_TCPI_DIR_C2S\)\s*\?\s*0\s*:\s*1",
}
for description, pattern in required.items():
    if not re.search(pattern, block):
        raise SystemExit(f"FAIL: {description}")
if "!dpc_critical &&" in block:
    raise SystemExit("FAIL: DPC-critical state still suppresses Fingerprint learning")
if re.search(r"WdnpFingerprint(?:OnPacket|GetType|GetConfidence|GetRateStats)\([^;]*&key", block, re.S):
    raise SystemExit("FAIL: directional/original tuple is still used by Fingerprint in this block")
print("PASS: Fingerprint samples, classification and rate lookup share the canonical bidirectional key.")
print("PASS: TX/RX direction remains separately represented.")
