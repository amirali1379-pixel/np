#!/usr/bin/env python3
"""Reject repository-layout-specific or parent-relative C/C++ include paths."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE_SUFFIXES = {".c", ".h", ".cc", ".cpp", ".cxx", ".hpp", ".hh", ".inc"}
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)[">]', re.MULTILINE)
FORBIDDEN = ("DNSM-C/", "QOS-c/", "np-c/", "../")

violations = []
for path in ROOT.rglob("*"):
    if not path.is_file() or path.suffix.lower() not in SOURCE_SUFFIXES:
        continue
    if any(part in {".git", ".vs", "build", "out"} for part in path.parts):
        continue
    try:
        source = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        print(f"cannot read {path}: {exc}", file=sys.stderr)
        sys.exit(2)
    for match in INCLUDE.finditer(source):
        target = match.group(1).replace("\\", "/")
        if any(token in target for token in FORBIDDEN):
            line = source.count("\n", 0, match.start()) + 1
            violations.append(f"{path.relative_to(ROOT)}:{line}: #include {match.group(1)}")

if violations:
    print("Forbidden include paths found:")
    print("\n".join(violations))
    sys.exit(1)

EXPECTED_INCLUDES = {
    "windivert_relay_core.c": (
        '"config/windivert_dns_mux.h"',
        '"windivert_engine.h"',
        '"windivert_dispatch.h"',
        '"config/windivert_control_center.h"',
    ),
    "windivert_dns_cache.c": (
        '"config/dns_mux/windivert_dns_mux_core.h"',
        '"config/dns_mux/windivert_dns_mux_cache.h"',
        '"config/dns_mux/windivert_dns_mux_parse.h"',
        '"config/windivert_control_center.h"',
    ),
    "windivert_mt_runtime.c": ('"windivert_relay_core.h"',),
    "DNSM-C/dns_mux/windivert_dns_mux_core.c": (
        '"config/dns_mux/windivert_dns_mux_core.h"',
        '"config/windivert_control_center.h"',
    ),
    "DNSM-C/dns_mux/windivert_dns_mux_control.c": (
        '"config/windivert_control_center.h"',
        '"config/dns_mux/windivert_dns_mux_control.h"',
    ),
    "DNSM-C/dns_mux/windivert_dns_mux_parse.c": (
        '"config/windivert_control_center.h"',
        '"config/dns_mux/windivert_dns_mux_core.h"',
    ),
    "DNSM-C/dns_mux/windivert_dns_mux_cache.c": (
        '"config/windivert_control_center.h"',
        '"config/dns_mux/windivert_dns_mux_core.h"',
    ),
    "DNSM-C/dns_mux/windivert_dns_mux_policy.c": (
        '"config/windivert_control_center.h"',
        '"config/dns_mux/windivert_dns_mux_core.h"',
    ),
    "DNSM-C/dns_mux/windivert_dns_mux_resolver.c": (
        '"config/windivert_control_center.h"',
        '"config/dns_mux/windivert_dns_mux_core.h"',
    ),
    "DNSM-C/dns_mux/windivert_dns_mux_calibration.c": (
        '"config/windivert_control_center.h"',
        '"config/dns_mux/windivert_dns_mux_core.h"',
    ),
}
for relative, expected in EXPECTED_INCLUDES.items():
    source_path = ROOT / relative
    source = source_path.read_text(encoding="utf-8", errors="replace")
    for include in expected:
        if include not in source:
            violations.append(f"{relative}: required local-layout include missing: {include}")

project = (ROOT / "windivert.vcxproj").read_text(encoding="utf-8", errors="replace")
for include_root in ("..\\include\\config", "..\\include\\relay", "..\\include\\np"):
    if include_root not in project:
        violations.append(f"windivert.vcxproj: missing include root {include_root}")

staging = (ROOT / "tools/build/build_win_divert.ps1").read_text(encoding="utf-8", errors="replace")
for mapping in ("DNSM-C/dns_mux/", "DNSM-C/", "QOS-c/qos_engine/", "np-c/"):
    if mapping not in staging:
        violations.append(f"build_win_divert.ps1: missing staging map {mapping}")

if violations:
    print("Local-layout contract failures:")
    print("\n".join(violations))
    sys.exit(1)

print("Include-layout gate passed: no DNSM-C, QOS-c, np-c, or ../ include paths.")
