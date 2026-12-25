#!/usr/bin/env python3
"""Create deterministic GBTR v1 sessions for the production replay integration test."""
from __future__ import annotations

import argparse
import pathlib
import struct

HEADER = struct.Struct("<IHHIIQQ")
RECORD = struct.Struct("<QII BBH")
FOOTER = struct.Struct("<IIQQ")
MAGIC = 0x52544247
FOOTER_MAGIC = 0x46544247
VERSION = 1


def build_session(path: pathlib.Path, session: int) -> int:
    rows: list[tuple[int, int, int, int, int]] = []
    intervals = (7800, 7800, 16000)
    for flow_index in range(3):
        for direction in (0, 1):
            timestamp = 1_000_000 + session * 20_000_000 + flow_index * 400 + direction * 180
            flow_id = 0x12000000 + session * 100 + flow_index
            for packet_index in range(420):
                if packet_index == 210:
                    timestamp += 3_000_000
                jitter = ((packet_index * 37 + flow_index * 71 + direction * 29) % 401) - 200
                interval = intervals[(packet_index + flow_index + direction) % len(intervals)]
                timestamp += interval + jitter
                packet_size = 72 + ((packet_index * 13 + flow_index * 17 + direction) % 9) * 16
                rows.append((timestamp, flow_id, packet_size, direction, 17))

    rows.sort(key=lambda row: (row[0], row[1], row[3]))
    with path.open("wb") as stream:
        stream.write(HEADER.pack(MAGIC, VERSION, HEADER.size, RECORD.size, 0, 0, 0))
        for timestamp, flow_id, packet_size, direction, protocol in rows:
            stream.write(RECORD.pack(timestamp, flow_id, packet_size, direction, protocol, 0))
        stream.write(FOOTER.pack(FOOTER_MAGIC, FOOTER.size, len(rows), 0))
    return len(rows)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--output-dir", required=True)
    args = parser.parse_args()
    root = pathlib.Path(args.output_dir)
    root.mkdir(parents=True, exist_ok=True)
    for session in (1, 2):
        path = root / f"session-{session:02d}.gbtr"
        count = build_session(path, session)
        print(f"PASS: {path.name} records={count} session={session}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
