#!/usr/bin/env python3
"""Decode a GameBubble GBTR v1 binary trace into CSV and gap report."""
from __future__ import annotations

import argparse
import csv
import struct
from collections import defaultdict
from pathlib import Path

HEADER = struct.Struct("<IHHIIQQ")
RECORD = struct.Struct("<QII BBH")
FOOTER = struct.Struct("<IIQQ")
MAGIC = 0x52544247
FOOTER_MAGIC = 0x46544247
VERSION = 1
THRESHOLDS_US = (20_000, 50_000, 200_000)


def percentile(values: list[int], pct: float) -> int:
    if not values:
        return 0
    ordered = sorted(values)
    index = round((len(ordered) - 1) * pct)
    return ordered[index]


def decode(path: Path):
    data = path.read_bytes()
    if len(data) < HEADER.size:
        raise ValueError("file is shorter than the GBTR header")
    magic, version, header_size, record_size, flags, salt, reserved = HEADER.unpack_from(data)
    if magic != MAGIC:
        raise ValueError("bad GBTR magic")
    if version != VERSION:
        raise ValueError(f"unsupported trace version: {version}")
    if header_size != HEADER.size or record_size != RECORD.size:
        raise ValueError("header/record size does not match GBTR v1")

    body_end = len(data)
    footer = None
    if len(data) >= HEADER.size + FOOTER.size:
        candidate = FOOTER.unpack_from(data, len(data) - FOOTER.size)
        if candidate[0] == FOOTER_MAGIC and candidate[1] == FOOTER.size:
            footer = candidate
            body_end -= FOOTER.size

    payload = data[HEADER.size:body_end]
    complete_bytes = len(payload) - (len(payload) % RECORD.size)
    truncated_bytes = len(payload) - complete_bytes
    records = []
    for offset in range(0, complete_bytes, RECORD.size):
        ts, flow_id, size, direction, protocol, _ = RECORD.unpack_from(payload, offset)
        if direction not in (0, 1):
            continue
        records.append({
            "timestamp_us": ts,
            "flow_id": f"{flow_id:08x}",
            "packet_size": size,
            "direction": "OUT" if direction == 0 else "IN",
            "protocol": protocol,
        })
    return records, footer, truncated_bytes, salt


def add_gaps(records):
    grouped = defaultdict(list)
    for row in records:
        grouped[(row["flow_id"], row["direction"])].append(row)
    output = []
    gap_groups = {}
    for key, rows in grouped.items():
        rows.sort(key=lambda r: r["timestamp_us"])
        previous = None
        gaps = []
        for row in rows:
            gap = "" if previous is None else row["timestamp_us"] - previous
            row["gap_us"] = gap
            if gap != "":
                gaps.append(gap)
            previous = row["timestamp_us"]
            output.append(row)
        gap_groups[key] = gaps
    output.sort(key=lambda r: (r["timestamp_us"], r["direction"], r["flow_id"]))
    return output, gap_groups


def describe(name: str, gaps: list[int]) -> list[str]:
    lines = [f"{name}: gaps={len(gaps)}"]
    if not gaps:
        return lines
    lines.append(
        "  gap_us: min={0} p50={1} p90={2} p99={3} max={4}".format(
            min(gaps), percentile(gaps, .50), percentile(gaps, .90),
            percentile(gaps, .99), max(gaps)
        )
    )
    for threshold in THRESHOLDS_US:
        lines.append(f"  >{threshold // 1000}ms: {sum(g > threshold for g in gaps)}")
    lines.append(f"  bursts (gap >200ms split): {1 + sum(g > 200_000 for g in gaps)}")
    return lines


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path, help="traffic-trace-*.bin file")
    parser.add_argument("-o", "--output", type=Path,
                        help="CSV output path (default: same name with .csv)")
    args = parser.parse_args()

    records, footer, truncated, _salt = decode(args.trace)
    rows, grouped = add_gaps(records)
    csv_path = args.output or args.trace.with_suffix(".csv")
    report_path = csv_path.with_suffix(".report.txt")
    csv_path.parent.mkdir(parents=True, exist_ok=True)

    columns = ("timestamp_us", "flow_id", "packet_size", "direction", "protocol", "gap_us")
    with csv_path.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=columns)
        writer.writeheader()
        writer.writerows(rows)

    by_direction = {"OUT": [], "IN": []}
    for (_, direction), gaps in grouped.items():
        by_direction[direction].extend(gaps)

    report = [
        f"Trace: {args.trace}",
        f"Records decoded: {len(records)}",
        f"Unique anonymous flows: {len({r['flow_id'] for r in records})}",
        f"Trailing incomplete bytes: {truncated}",
    ]
    if footer:
        report.extend([
            f"Writer records written: {footer[2]}",
            f"Writer records dropped: {footer[3]}",
            f"Footer present: yes",
        ])
    else:
        report.append("Footer present: no (capture may have been interrupted)")
    report.append("")
    report.extend(describe("OUT aggregate", by_direction["OUT"]))
    report.append("")
    report.extend(describe("IN aggregate", by_direction["IN"]))
    report.append("")
    for (flow_id, direction), gaps in sorted(grouped.items()):
        report.extend(describe(f"{direction} flow={flow_id}", gaps))
        report.append("")
    report_path.write_text("\n".join(report) + "\n", encoding="utf-8")
    print(f"CSV: {csv_path}")
    print(f"Report: {report_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
