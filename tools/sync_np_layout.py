#!/usr/bin/env python3
"""Generate the np-c compatibility copies from the actual local build paths.

Canonical files are dll/np/*.c and include/np/*.h. --write regenerates the
mirrors; --check (default) fails if a mirror is missing or byte-different.
"""
from __future__ import annotations
import argparse
from pathlib import Path
import shutil
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ("windivert_np.c", "windivert_np_config.c",
           "windivert_np_gamebubble.c", "windivert_np_gamebubble_memory.c",
           "windivert_np_gamebubble_trace.c")
HEADERS = ("windivert_np_config.h", "windivert_np_gamebubble_memory.h",
           "windivert_np_gamebubble_trace.h")


def main() -> int:
    parser = argparse.ArgumentParser()
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--write", action="store_true")
    group.add_argument("--check", action="store_true")
    args = parser.parse_args()
    pairs = [(ROOT / "dll" / "np" / n, ROOT / "np-c" / n) for n in SOURCES]
    pairs += [(ROOT / "include" / "np" / n, ROOT / "np-c" / n) for n in HEADERS]
    errors = []
    for source, mirror in pairs:
        if not source.is_file():
            errors.append(f"missing canonical: {source.relative_to(ROOT)}")
        elif args.write:
            mirror.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, mirror)
        elif not mirror.is_file():
            errors.append(f"missing mirror: {mirror.relative_to(ROOT)}")
        elif source.read_bytes() != mirror.read_bytes():
            errors.append(f"mismatch: {source.relative_to(ROOT)} != {mirror.relative_to(ROOT)}")
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    print(f"PASS NP layout sync: {len(pairs)} mirrors byte-identical")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
