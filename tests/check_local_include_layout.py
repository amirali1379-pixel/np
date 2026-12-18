#!/usr/bin/env python3
"""Reject repository-layout-specific or parent-relative C/C++ include paths."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE_SUFFIXES = {".c", ".h", ".cc", ".cpp", ".cxx", ".hpp", ".hh", ".inc"}
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)[">]', re.MULTILINE)
FORBIDDEN = ("DNSM-C/", "DNSM-C\\", "QOS-c/", "QOS-c\\", "np-c/", "np-c\\", "../", r"..\\")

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
        target = match.group(1)
        if any(token in target for token in FORBIDDEN):
            line = source.count("\n", 0, match.start()) + 1
            violations.append(f"{path.relative_to(ROOT)}:{line}: #include {target}")

if violations:
    print("Forbidden include paths found:")
    print("\n".join(violations))
    sys.exit(1)
print("Include-layout gate passed: no DNSM-C, QOS-c, np-c, or ../ include paths.")
