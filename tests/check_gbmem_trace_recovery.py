#!/usr/bin/env python3
"""Regression test for interrupted GBTR recovery."""
from __future__ import annotations

import struct
import sys
import tempfile
import warnings
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import gbmem_format as fmt


def main() -> int:
    header = fmt.GBTR_HEADER.pack(
        fmt.GBTR_MAGIC, 1, fmt.GBTR_HEADER.size,
        fmt.GBTR_RECORD.size, 0, 0, 0)
    record = fmt.GBTR_RECORD.pack(1000, 7, 1200, 0, 17, 0)
    with tempfile.TemporaryDirectory(prefix="gbtr-recovery-") as temp:
        root = Path(temp)
        recovered = root / "killed.bin"
        recovered.write_bytes(header + record + b"partial")
        with warnings.catch_warnings(record=True) as caught:
            warnings.simplefilter("always")
            rows = list(fmt.iter_trace(recovered))
        assert len(rows) == 1, rows
        assert rows[0].get("recovered") is True, rows
        assert caught and "missing GBTR footer" in str(caught[0].message)
        assert "discarding 7 trailing bytes" in str(caught[0].message)

        valid = root / "closed.bin"
        footer = fmt.GBTR_FOOTER.pack(
            fmt.GBTR_FOOTER_MAGIC, fmt.GBTR_FOOTER.size, 1, 0)
        valid.write_bytes(header + record + footer)
        rows = list(fmt.iter_trace(valid))
        assert len(rows) == 1 and rows[0].get("recovered") is False, rows

        dropped = root / "dropped.bin"
        footer_dropped = fmt.GBTR_FOOTER.pack(
            fmt.GBTR_FOOTER_MAGIC, fmt.GBTR_FOOTER.size, 1, 1)
        dropped.write_bytes(header + record + footer_dropped)
        with warnings.catch_warnings(record=True) as caught:
            warnings.simplefilter("always")
            rows = list(fmt.iter_trace(dropped))
        assert len(rows) == 1, rows
        assert rows[0].get("recovered") is True, rows
        assert caught and "1 dropped records; recovering 1 complete records" in str(caught[0].message)
    print("GBTR recovery tests: PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
