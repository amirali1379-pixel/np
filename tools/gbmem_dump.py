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
READ_RECORDS = 4096


def inspect_trace(path: Path):
    """Read only the fixed header/footer and return validated file boundaries."""
    file_size = path.stat().st_size
    if file_size < HEADER.size:
        raise ValueError("file is shorter than the GBTR header")
    with path.open("rb") as stream:
        raw = stream.read(HEADER.size)
        magic, version, header_size, record_size, flags, salt, reserved = HEADER.unpack(raw)
        if magic != MAGIC:
            raise ValueError("bad GBTR magic")
        if version != VERSION:
            raise ValueError(f"unsupported trace version: {version}")
        if header_size != HEADER.size or record_size != RECORD.size:
            raise ValueError("header/record size does not match GBTR v1")
        if flags != 0 or salt != 0 or reserved != 0:
            raise ValueError("privacy-unsafe GBTR header: flags, salt and reserved fields must be zero")

        body_end = file_size
        footer = None
        if file_size >= HEADER.size + FOOTER.size:
            stream.seek(file_size - FOOTER.size)
            candidate = FOOTER.unpack(stream.read(FOOTER.size))
            if candidate[0] == FOOTER_MAGIC and candidate[1] == FOOTER.size:
                footer = candidate
                body_end -= FOOTER.size

    payload_bytes = body_end - HEADER.size
    complete_bytes = payload_bytes - (payload_bytes % RECORD.size)
    return {
        "complete_bytes": complete_bytes,
        "truncated_bytes": payload_bytes - complete_bytes,
        "footer": footer,
        "salt": salt,
    }


def iter_records(path: Path, complete_bytes: int):
    """Stream records in capture order; memory use is independent of file size."""
    remaining = complete_bytes
    with path.open("rb") as stream:
        stream.seek(HEADER.size)
        while remaining:
            count = min(READ_RECORDS, remaining // RECORD.size)
            block = stream.read(count * RECORD.size)
            if len(block) != count * RECORD.size:
                raise ValueError("trace changed or was truncated while being decoded")
            remaining -= len(block)
            for offset in range(0, len(block), RECORD.size):
                ts, flow_id, size, direction, protocol, reserved = RECORD.unpack_from(block, offset)
                if not ts or not size or direction not in (0, 1) or reserved != 0:
                    raise ValueError("invalid or reserved GBTR packet record field")
                yield {
                    "timestamp_us": ts,
                    "flow_id": f"{flow_id:08x}",
                    "packet_size": size,
                    "direction": "OUT" if direction == 0 else "IN",
                    "protocol": protocol,
                }


def decode(path: Path):
    """Convenience materializing decoder used by unit tests and small traces."""
    metadata = inspect_trace(path)
    records = list(iter_records(path, metadata["complete_bytes"]))
    return records, metadata["footer"], metadata["truncated_bytes"], metadata["salt"]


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
    ordered = sorted(gaps)
    def pct(fraction: float) -> int:
        return ordered[round((len(ordered) - 1) * fraction)]
    lines.append(
        "  gap_us: min={0} p50={1} p90={2} p99={3} max={4}".format(
            ordered[0], pct(.50), pct(.90), pct(.99), ordered[-1]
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

    metadata = inspect_trace(args.trace)
    csv_path = args.output or args.trace.with_suffix(".csv")
    report_path = csv_path.with_suffix(".report.txt")
    csv_path.parent.mkdir(parents=True, exist_ok=True)

    last_timestamp = {}
    grouped_gaps = defaultdict(list)
    by_direction = {"OUT": [], "IN": []}
    record_count = 0
    out_of_order = 0
    columns = ("timestamp_us", "flow_id", "packet_size", "direction", "protocol", "gap_us")
    with csv_path.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=columns)
        writer.writeheader()
        for row in iter_records(args.trace, metadata["complete_bytes"]):
            record_count += 1
            key = (row["flow_id"], row["direction"])
            previous = last_timestamp.get(key)
            gap = "" if previous is None else row["timestamp_us"] - previous
            if gap != "" and gap < 0:
                out_of_order += 1
                gap = ""
            else:
                last_timestamp[key] = row["timestamp_us"]
            row["gap_us"] = gap
            if gap != "":
                grouped_gaps[key].append(gap)
                by_direction[row["direction"]].append(gap)
            writer.writerow(row)

    unique_flows = len({flow_id for flow_id, _direction in last_timestamp})
    footer = metadata["footer"]
    report = [
        f"Trace: {args.trace}",
        f"Records decoded: {record_count}",
        f"Unique anonymous flows: {unique_flows}",
        f"Out-of-order records skipped for gap stats: {out_of_order}",
        f"Trailing incomplete bytes: {metadata['truncated_bytes']}",
    ]
    if footer:
        report.extend([
            f"Writer records written: {footer[2]}",
            f"Writer records dropped: {footer[3]}",
            "Footer present: yes",
        ])
    else:
        report.append("Footer present: no (capture may have been interrupted)")
    report.append("")
    report.extend(describe("OUT aggregate", by_direction["OUT"]))
    report.append("")
    report.extend(describe("IN aggregate", by_direction["IN"]))
    report.append("")
    for (flow_id, direction), gaps in sorted(grouped_gaps.items()):
        report.extend(describe(f"{direction} flow={flow_id}", gaps))
        report.append("")
    report_path.write_text("\n".join(report) + "\n", encoding="utf-8")
    print(f"CSV: {csv_path}")
    print(f"Report: {report_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
