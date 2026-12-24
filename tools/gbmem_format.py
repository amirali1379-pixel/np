#!/usr/bin/env python3
"""Shared GBPM Prefix-Trie format, training and replay primitives.

Trace files contain metadata only. A trace file is treated as one independent
capture session; raw IP addresses and packet payloads are never decoded.
"""
from __future__ import annotations

import json
import math
import struct
import zlib
from collections import defaultdict, deque
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable, Iterator

GBTR_HEADER = struct.Struct("<IHHIIQQ")
GBTR_RECORD = struct.Struct("<QII BBH")
GBTR_FOOTER = struct.Struct("<IIQQ")
GBTR_MAGIC = 0x52544247
GBTR_FOOTER_MAGIC = 0x46544247

GBPM_HEADER = struct.Struct("<4sHHIIIIIIIIIII")
GBPM_MAGIC = b"GBPM"
GBPM_VERSION = 4
GAP_BUCKETS = 24
SIZE_BUCKETS = 16
MAX_DEPTH = 8
MAX_NODES_PER_DIRECTION = 4096
RAW_SAMPLE_CAP_BYTES = 8 * 1024 * 1024
CHILD_BUCKETS = GAP_BUCKETS * SIZE_BUCKETS
GBPM_NODE = struct.Struct(f"<{CHILD_BUCKETS + 7}I")
GBPM_RAW_RECORD = struct.Struct("<QIIIBBH")
ROOT_COUNT = 2 * 256 * SIZE_BUCKETS
FLAG_ELIGIBLE = 1
FLAG_DIRECTION_IN = 1 << 16
ACTIVE_SHIFT = 8
GAP_EDGES_US = (
    50, 75, 100, 150, 200, 300, 400, 600, 800, 1200, 1600, 2400,
    3200, 4800, 6400, 9600, 12800, 19200, 25600, 38400, 51200,
    76800, 102400, 153600,
)


@dataclass
class Node:
    children: list[int] = field(default_factory=lambda: [0] * CHILD_BUCKETS)
    gaps: list[int] = field(default_factory=list)
    bursts: set[int] = field(default_factory=set)
    sessions: set[int] = field(default_factory=set)
    p10: int = 0
    p50: int = 0
    p90: int = 0
    flags: int = 0


@dataclass
class Database:
    gap_split_us: int
    min_bursts: int
    min_sessions: int
    max_cv_permille: int
    training_session_count: int
    roots: list[int]
    nodes: list[Node]  # index 0 is reserved
    raw_records: list[tuple[int, int, int, int, int, int, int]] = field(default_factory=list)


def size_bucket(size: int) -> int:
    return min(15, max(0, int(size).bit_length() - 1))


def gap_bucket(gap: int) -> int:
    for i, edge in enumerate(GAP_EDGES_US):
        if gap <= edge:
            return i
    return GAP_BUCKETS - 1


def _quantile(values: list[int], fraction: float) -> int:
    ordered = sorted(values)
    return ordered[max(0, math.ceil(fraction * len(ordered)) - 1)]


def iter_trace(path: Path) -> Iterator[dict]:
    path = Path(path)
    size = path.stat().st_size
    if size < GBTR_HEADER.size:
        raise ValueError(f"{path}: truncated GBTR header")
    with path.open("rb") as stream:
        raw = stream.read(GBTR_HEADER.size)
        magic, version, hsize, rsize, flags, salt, reserved = GBTR_HEADER.unpack(raw)
        if (magic != GBTR_MAGIC or version != 1 or hsize != GBTR_HEADER.size or
                rsize != GBTR_RECORD.size or flags != 0 or salt != 0 or reserved != 0):
            raise ValueError(f"{path}: unsupported, invalid or privacy-unsafe GBTR header")
        body_end = size
        footer = None
        if size >= GBTR_HEADER.size + GBTR_FOOTER.size:
            stream.seek(size - GBTR_FOOTER.size)
            tail = stream.read(GBTR_FOOTER.size)
            candidate = GBTR_FOOTER.unpack(tail)
            if candidate[0] == GBTR_FOOTER_MAGIC:
                if candidate[1] != GBTR_FOOTER.size:
                    raise ValueError(f"{path}: malformed GBTR footer")
                footer = candidate
                body_end -= GBTR_FOOTER.size
        payload = body_end - GBTR_HEADER.size
        complete = payload - payload % GBTR_RECORD.size
        partial_bytes = payload - complete
        recovered = footer is None
        if recovered:
            import warnings
            warnings.warn(
                f"{path}: missing GBTR footer; recovering {complete // GBTR_RECORD.size} complete records"
                + (f" and discarding {partial_bytes} trailing bytes" if partial_bytes else ""),
                RuntimeWarning,
            )
        elif partial_bytes:
            raise ValueError(f"{path}: footer exists but trace body ends with a partial record")
        if footer is not None:
            if footer[3] != 0:
                raise ValueError(f"{path}: trace reports {footer[3]} dropped records; exclude it from training")
            if footer[2] != complete // GBTR_RECORD.size:
                raise ValueError(f"{path}: footer record count does not match file contents")
        stream.seek(GBTR_HEADER.size)
        remaining = complete
        while remaining:
            block = stream.read(min(4096 * GBTR_RECORD.size, remaining))
            if not block:
                break
            remaining -= len(block)
            usable = len(block) - len(block) % GBTR_RECORD.size
            for offset in range(0, usable, GBTR_RECORD.size):
                ts, flow, pkt_size, direction, proto, reserved = GBTR_RECORD.unpack_from(block, offset)
                if not ts or not pkt_size or direction not in (0, 1) or reserved != 0:
                    raise ValueError(f"{path}: invalid or reserved GBTR record field")
                yield {
                    "timestamp_us": ts, "flow_id": flow,
                    "packet_size": pkt_size, "direction": direction,
                    "protocol": proto, "session_id": path.name,
                    "recovered": recovered,
                }


def _collect_bursts(paths: Iterable[Path], gap_split_us: int):
    burst_id = 0
    for session_index, path in enumerate(paths, 1):
        groups: dict[tuple[int, int, int], list[dict]] = defaultdict(list)
        for row in iter_trace(Path(path)):
            groups[(row["flow_id"], row["direction"], row["protocol"])].append(row)
        for (flow_id, direction, protocol), rows in groups.items():
            rows.sort(key=lambda x: x["timestamp_us"])
            current: list[dict] = []
            previous = 0
            for row in rows:
                ts = row["timestamp_us"]
                if previous and (ts <= previous or ts - previous > gap_split_us):
                    if len(current) >= 2:
                        burst_id += 1
                        yield burst_id, session_index, direction, protocol, current
                    current = []
                if not current or ts > previous:
                    current.append(row)
                previous = ts
            if len(current) >= 2:
                burst_id += 1
                yield burst_id, session_index, direction, protocol, current


def build_database(paths: Iterable[Path], gap_split_us: int = 200_000,
                   min_bursts: int = 5, min_sessions: int = 2,
                   max_cv_permille: int = 500) -> Database:
    paths = [Path(p) for p in paths]
    if not paths:
        raise ValueError("at least one training trace is required")
    if not 1_000 <= gap_split_us <= 20_000_000:
        raise ValueError("gap_split_us must be in 1000..20000000")
    if min_bursts < 1 or min_sessions < 1 or not 1 <= max_cv_permille <= 1000:
        raise ValueError("invalid training eligibility thresholds")
    roots = [0] * ROOT_COUNT
    nodes = [Node()]
    per_direction = [0, 0]

    def allocate(direction: int) -> int:
        if per_direction[direction] >= MAX_NODES_PER_DIRECTION:
            return 0
        per_direction[direction] += 1
        node = Node()
        if direction == 1:
            node.flags |= FLAG_DIRECTION_IN
        nodes.append(node)
        return len(nodes) - 1

    for burst_id, session_id, direction, protocol, rows in _collect_bursts(paths, gap_split_us):
        first_size_bucket = size_bucket(rows[0]["packet_size"])
        root_slot = ((direction * 256 + protocol) * SIZE_BUCKETS) + first_size_bucket
        node_index = roots[root_slot]
        if node_index == 0:
            node_index = allocate(direction)
            if node_index == 0:
                continue
            roots[root_slot] = node_index
        depth = 1
        for i in range(len(rows) - 1):
            gap = rows[i + 1]["timestamp_us"] - rows[i]["timestamp_us"]
            if gap <= 0 or gap > gap_split_us:
                break
            node = nodes[node_index]
            node.gaps.append(gap)
            node.bursts.add(burst_id)
            node.sessions.add(session_id)
            if depth >= MAX_DEPTH:
                break
            edge = gap_bucket(gap) * SIZE_BUCKETS + size_bucket(rows[i + 1]["packet_size"])
            child = node.children[edge]
            if child == 0:
                child = allocate(direction)
                if child == 0:
                    break
                node.children[edge] = child
            node_index = child
            depth += 1

    for node in nodes[1:]:
        if not node.gaps:
            continue
        node.p10 = _quantile(node.gaps, .10)
        node.p50 = _quantile(node.gaps, .50)
        node.p90 = _quantile(node.gaps, .90)
        stable = node.p50 > 0 and (node.p90 - node.p10) * 1000 <= max_cv_permille * node.p50
        if (len(node.bursts) >= min_bursts and len(node.sessions) >= min_sessions and stable):
            node.flags |= FLAG_ELIGIBLE
    # Keep a single inert sentinel node when traces contain no usable Burst.
    # This produces a valid, fail-closed GBPM artifact instead of no file.
    if len(nodes) == 1:
        nodes.append(Node())
    max_raw_records = RAW_SAMPLE_CAP_BYTES // GBPM_RAW_RECORD.size
    if len(paths) > max_raw_records:
        raise ValueError(
            "training session count exceeds the GBPM raw-sample capacity; "
            "refusing to silently discard complete sessions"
        )
    per_session_limit = max(1, max_raw_records // len(paths))
    raw_records = []
    for session_index, path in enumerate(paths):
        session_records = deque(maxlen=per_session_limit)
        for row in iter_trace(path):
            session_records.append((
                int(row["timestamp_us"]), int(row["flow_id"]),
                int(row["packet_size"]), session_index,
                int(row["direction"]), int(row["protocol"]), 0,
            ))
        raw_records.extend(session_records)
    if len(raw_records) > max_raw_records:
        raise AssertionError("per-session raw-sample cap accounting failed")
    return Database(gap_split_us, min_bursts, min_sessions, max_cv_permille,
                    len(paths), roots, nodes, raw_records)


def _node_to_bytes(node: Node) -> bytes:
    return GBPM_NODE.pack(
        *node.children, node.p10, node.p50, node.p90,
        len(node.bursts), len(node.sessions), len(node.gaps), node.flags,
    )


def save_database(db: Database, path: Path) -> None:
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    roots_bytes = struct.pack(f"<{len(db.roots)}I", *db.roots)
    node_bytes = b"".join(_node_to_bytes(n) for n in db.nodes[1:])
    raw_bytes = b"".join(GBPM_RAW_RECORD.pack(*record) for record in db.raw_records)
    if len(raw_bytes) > RAW_SAMPLE_CAP_BYTES:
        raise ValueError("GBPM raw sample section exceeds its fixed cap")
    payload = roots_bytes + node_bytes + raw_bytes
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    header = GBPM_HEADER.pack(
        GBPM_MAGIC, GBPM_VERSION, GBPM_HEADER.size, GBPM_NODE.size,
        len(db.nodes) - 1, db.gap_split_us, db.min_bursts,
        db.min_sessions, db.max_cv_permille, len(db.roots),
        db.training_session_count, len(db.raw_records), len(raw_bytes), crc,
    )
    tmp = path.with_suffix(path.suffix + ".tmp")
    try:
        with tmp.open("wb") as stream:
            stream.write(header)
            stream.write(payload)
            stream.flush()
        # Validate the complete temporary artifact before replacing a known-good DB.
        load_database(tmp)
        tmp.replace(path)
    except Exception:
        try:
            tmp.unlink(missing_ok=True)
        except OSError:
            pass
        raise

def load_database(path: Path) -> Database:
    raw = Path(path).read_bytes()
    if len(raw) < GBPM_HEADER.size:
        raise ValueError("truncated GBPM header")
    fields = GBPM_HEADER.unpack_from(raw)
    (magic, version, hsize, node_size, node_count, gap_split, min_bursts,
     min_sessions, max_cv, root_count, training_sessions, raw_count, raw_bytes, crc) = fields
    if magic != GBPM_MAGIC or version != GBPM_VERSION or hsize != GBPM_HEADER.size:
        raise ValueError("invalid GBPM magic/version/header")
    if node_size != GBPM_NODE.size or root_count != ROOT_COUNT:
        raise ValueError("GBPM layout mismatch")
    if not 1 <= node_count <= 2 * MAX_NODES_PER_DIRECTION:
        raise ValueError("invalid GBPM node count")
    if not 1_000 <= gap_split <= 20_000_000 or min_bursts < 1 or min_sessions < 1:
        raise ValueError("invalid GBPM training thresholds")
    if not 1 <= max_cv <= 1000 or training_sessions < 1:
        raise ValueError("GBPM invalid training session metadata")
    if raw_bytes != raw_count * GBPM_RAW_RECORD.size or raw_bytes > RAW_SAMPLE_CAP_BYTES:
        raise ValueError("GBPM raw sample section length invalid")
    payload = raw[hsize:]
    expected = root_count * 4 + node_count * node_size + raw_bytes
    if len(payload) != expected or (zlib.crc32(payload) & 0xFFFFFFFF) != crc:
        raise ValueError("GBPM length or CRC mismatch")
    roots = list(struct.unpack_from(f"<{root_count}I", payload, 0))
    nodes = [Node()]
    offset = root_count * 4
    for _ in range(node_count):
        values = GBPM_NODE.unpack_from(payload, offset)
        offset += node_size
        nodes.append(Node(
            children=list(values[:CHILD_BUCKETS]),
            p10=values[CHILD_BUCKETS], p50=values[CHILD_BUCKETS + 1],
            p90=values[CHILD_BUCKETS + 2],
            bursts=set(range(values[CHILD_BUCKETS + 3])),
            sessions=set(range(values[CHILD_BUCKETS + 4])),
            gaps=[0] * values[CHILD_BUCKETS + 5],
            flags=values[CHILD_BUCKETS + 6],
        ))
    for slot, index in enumerate(roots):
        if index > node_count:
            raise ValueError("GBPM root index out of range")
        if index:
            expected_direction = slot // (256 * SIZE_BUCKETS)
            actual_direction = 1 if (nodes[index].flags & FLAG_DIRECTION_IN) else 0
            if actual_direction != expected_direction:
                raise ValueError("GBPM root crosses direction boundary")
    for node_index, node in enumerate(nodes[1:], start=1):
        if node.p10 > node.p50 or node.p50 > node.p90 or node.p90 > gap_split:
            raise ValueError("GBPM invalid quantile range")
        if len(node.sessions) > len(node.bursts) or len(node.bursts) > len(node.gaps):
            raise ValueError("GBPM inconsistent node sample counts")
        if node.flags & ~(FLAG_ELIGIBLE | FLAG_DIRECTION_IN | (0xF << ACTIVE_SHIFT)):
            raise ValueError("GBPM contains unknown node flags")
        if (node.flags & (0xF << ACTIVE_SHIFT)) and not (node.flags & FLAG_ELIGIBLE):
            raise ValueError("GBPM Active flag set on ineligible node")
        node_direction = 1 if (node.flags & FLAG_DIRECTION_IN) else 0
        for child in node.children:
            if child > node_count:
                raise ValueError("GBPM child index out of range")
            if child:
                if child <= node_index:
                    raise ValueError("GBPM child graph is not parent-before-child")
                child_direction = 1 if (nodes[child].flags & FLAG_DIRECTION_IN) else 0
                if child_direction != node_direction:
                    raise ValueError("GBPM child crosses direction boundary")
    raw_records = []
    raw_offset = root_count * 4 + node_count * node_size
    for offset in range(raw_offset, raw_offset + raw_bytes, GBPM_RAW_RECORD.size):
        record = GBPM_RAW_RECORD.unpack_from(payload, offset)
        if (record[0] == 0 or record[2] == 0 or record[3] >= training_sessions or
                record[4] > 1 or record[6] != 0):
            raise ValueError("GBPM raw sample record invalid")
        raw_records.append(record)
    return Database(gap_split, min_bursts, min_sessions, max_cv,
                    training_sessions, roots, nodes, raw_records)

def set_active_masks(db: Database, report: dict) -> None:
    """Promote only individual Prefix Trie nodes proven by held-out replay."""
    eligible = report.get("node_promotion_eligible", {})
    for node_index, node in enumerate(db.nodes[1:], start=1):
        if not (node.flags & FLAG_ELIGIBLE):
            continue
        node_direction = 1 if (node.flags & FLAG_DIRECTION_IN) else 0
        direction_name = "in" if node_direction else "out"
        for logic in range(4):
            key = f"{direction_name}_logic{logic}_node{node_index}"
            if eligible.get(key) is True:
                node.flags |= 1 << (ACTIVE_SHIFT + logic)

def predict_rows(db: Database, rows: Iterable[dict]):
    """Yield per-flow prefix-trie priors; each input sequence must be sorted."""
    state = {}
    for row in rows:
        direction = int(row["direction"])
        protocol = int(row["protocol"])
        flow = (row["session_id"], row["flow_id"], direction, protocol)
        ts = int(row["timestamp_us"])
        prior = state.get(flow)
        gap = None if prior is None else ts - prior["last_ts"]
        if prior is None or gap is None or gap <= 0 or gap > db.gap_split_us:
            size_bin = size_bucket(int(row["packet_size"]))
            root_slot = ((direction * 256 + protocol) * SIZE_BUCKETS) + size_bin
            node_index = db.roots[root_slot]
            packet_index = 1
        else:
            node_index = prior["node"]
            packet_index = prior["packet_index"] + 1
            if node_index:
                gap_edge = gap_bucket(gap)
                size_edge = size_bucket(int(row["packet_size"]))
                edge = gap_edge * SIZE_BUCKETS + size_edge
                parent = db.nodes[prior["node"]]
                node_index = parent.children[edge]
                if not node_index and gap_edge > 0:
                    node_index = parent.children[(gap_edge - 1) * SIZE_BUCKETS + size_edge]
                if not node_index and gap_edge + 1 < GAP_BUCKETS:
                    node_index = parent.children[(gap_edge + 1) * SIZE_BUCKETS + size_edge]
        pred = None
        p10 = p50 = p90 = 0
        if node_index and node_index < len(db.nodes):
            node = db.nodes[node_index]
            if node.flags & FLAG_ELIGIBLE:
                p10, p50, p90 = node.p10, node.p50, node.p90
                pred = ts + p50
        state[flow] = {"last_ts": ts, "node": node_index,
                       "packet_index": min(packet_index, MAX_DEPTH)}
        yield {**row, "packet_index": packet_index, "node_index": node_index,
               "memory_deadline_us": pred, "p10_us": p10,
               "p50_us": p50, "p90_us": p90,
               "active_logic_mask": ((db.nodes[node_index].flags >> ACTIVE_SHIFT) & 0xF)
                   if node_index else 0}
