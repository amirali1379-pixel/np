#!/usr/bin/env python3
"""Shared GBPM Prefix-Trie format, training and replay primitives.

Trace files contain metadata only. A trace file is treated as one independent
capture session; raw IP addresses and packet payloads are never decoded.
"""
from __future__ import annotations

import json
import math
import os
import shutil
import struct
import sqlite3
import tempfile
import zlib
from collections import defaultdict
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
GBPM_VERSION = 6
GAP_BUCKETS = 24
SIZE_BUCKETS = 16
MAX_DEPTH = 8
MAX_NODES_PER_DIRECTION = 4096
MAX_BUILD_CANDIDATES_PER_DIRECTION = 16 * MAX_NODES_PER_DIRECTION
MAX_TOTAL_TRAINING_RECORDS = 1_500_000
MAX_HISTOGRAM_ENTRIES = 2_000_000
TRAINING_BLOCK_US = 10_000_000
GBPM_MAX_SECTION_BYTES = 0xFFFFFFFF
CHILD_BUCKETS = GAP_BUCKETS * SIZE_BUCKETS
GBPM_NODE_V5 = struct.Struct(f"<{CHILD_BUCKETS + 7}I")
GBPM_NODE = struct.Struct(f"<{CHILD_BUCKETS + 10}I")
GBPM_RAW_RECORD = struct.Struct("<QIIIBBH")
GBPM_HIST_MAGIC = b"GBMH"
GBPM_HIST_HEADER = struct.Struct("<4sIIII")
GBPM_HIST_RECORD = struct.Struct("<III")
GBPM_HASH_MAGIC = b"GBTH"
GBPM_HASH_HEADER = struct.Struct("<4sIIII")
GBPM_HASH_BYTES = 32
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
    gaps: dict[int, int] = field(default_factory=dict)
    sample_count: int = 0
    bursts: int = 0
    sessions: int = 0
    p10: int = 0
    p50: int = 0
    p90: int = 0
    flags: int = 0
    suffix_link: int = 0
    mode2_us: int = 0
    mode2_permille: int = 0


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
    processed_trace_hashes: list[str] = field(default_factory=list)
    training_block_count: int | None = None


@dataclass
class _BuildNode:
    direction: int
    sample_count: int
    gaps: dict[int, int] = field(default_factory=dict)
    bursts: int = 0
    sessions: int = 0
    observed_count: int = 0
    last_block: tuple[int, int] | None = None
    last_session: int | None = None


def _rebuild_suffix_links(db: Database) -> Database:
    """Recompute suffix links after node selection/reindexing."""
    index_by_key: dict[tuple[int, tuple[int, ...]], int] = {}
    stack = [
        (slot, root, ())
        for slot, root in enumerate(db.roots) if root
    ]
    while stack:
        root_slot, node_index, path = stack.pop()
        if node_index <= 0 or node_index >= len(db.nodes):
            raise ValueError("suffix-link rebuild found an invalid trie node")
        key = (root_slot, path)
        if key in index_by_key:
            raise ValueError("suffix-link rebuild found a duplicate trie context")
        index_by_key[key] = node_index
        for edge, child in enumerate(db.nodes[node_index].children):
            if child:
                stack.append((root_slot, child, path + (edge,)))
    if len(index_by_key) != len(db.nodes) - 1:
        if not (not index_by_key and len(db.nodes) == 2):
            raise ValueError("suffix-link rebuild found orphaned trie nodes")

    for (root_slot, path), node_index in index_by_key.items():
        node = db.nodes[node_index]
        if not path:
            node.suffix_link = 0
            continue
        suffix_root = (root_slot - (root_slot % SIZE_BUCKETS) +
                       (path[0] % SIZE_BUCKETS))
        suffix_key = (suffix_root, path[1:])
        suffix_index = index_by_key.get(suffix_key, 0)
        if not suffix_index or suffix_index >= node_index:
            raise ValueError("suffix context is missing or is not shallower than its node")
        node.suffix_link = suffix_index
    return db


def _prune_database_nodes(db: Database,
                          max_nodes_per_direction: int = MAX_NODES_PER_DIRECTION) -> Database:
    """Keep the strongest nodes per direction while preserving every parent."""
    if max_nodes_per_direction < 1:
        raise ValueError("max_nodes_per_direction must be positive")
    if len(db.nodes) <= 1:
        return db

    depths: dict[int, int] = {}
    parents: dict[int, int] = {}
    contexts: dict[tuple[int, tuple[int, ...]], int] = {}
    paths: dict[int, tuple[int, ...]] = {}
    node_root_slots: dict[int, int] = {}
    stack = [
        (slot, root, (), 0)
        for slot, root in reversed(list(enumerate(db.roots))) if root
    ]
    while stack:
        root_slot, node_index, path, parent_index = stack.pop()
        if node_index <= 0 or node_index >= len(db.nodes):
            raise ValueError("database trie contains an out-of-range node")
        if node_index in depths:
            if parents[node_index] != parent_index:
                raise ValueError("database trie node has multiple parents")
            continue
        depths[node_index] = len(path)
        parents[node_index] = parent_index
        paths[node_index] = path
        node_root_slots[node_index] = root_slot
        contexts[(root_slot, path)] = node_index
        for edge in reversed(range(len(db.nodes[node_index].children))):
            child = db.nodes[node_index].children[edge]
            if child:
                stack.append((root_slot, child, path + (edge,), node_index))

    selected: set[int] = set()
    for direction in (0, 1):
        candidates = [
            index for index in depths
            if db.nodes[index].sample_count > 0 and
            bool(db.nodes[index].flags & FLAG_DIRECTION_IN) == bool(direction)
        ]
        candidates.sort(key=lambda index: (
            -db.nodes[index].sample_count, depths[index], index
        ))
        selected.update(candidates[:max_nodes_per_direction])

    # Parent and suffix dependencies must both survive pruning. Suffix
    # contexts are one level shallower, so a shallow-to-deep pass closes the
    # selected set without retaining orphan nodes or failing the whole merge.
    for index in sorted(selected, key=lambda item: (depths[item], item)):
        path = paths[index]
        parent_index = parents[index]
        if parent_index and parent_index not in selected:
            selected.discard(index)
            continue
        if path:
            root_slot = node_root_slots[index]
            suffix_root = (root_slot - (root_slot % SIZE_BUCKETS) +
                           (path[0] % SIZE_BUCKETS))
            suffix_index = contexts.get((suffix_root, path[1:]), 0)
            if not suffix_index or suffix_index not in selected:
                selected.discard(index)

    order = sorted(selected, key=lambda index: (depths[index], index))
    remap = {old_index: new_index
             for new_index, old_index in enumerate(order, start=1)}
    nodes = [Node()]
    for old_index in order:
        old = db.nodes[old_index]
        nodes.append(Node(
            children=[0] * CHILD_BUCKETS,
            gaps=dict(old.gaps),
            sample_count=old.sample_count,
            bursts=old.bursts,
            sessions=old.sessions,
            p10=old.p10,
            p50=old.p50,
            p90=old.p90,
            flags=old.flags,
            suffix_link=0,
            mode2_us=old.mode2_us,
            mode2_permille=old.mode2_permille,
        ))
    for old_index in order:
        new_index = remap[old_index]
        for edge, child in enumerate(db.nodes[old_index].children):
            if child in remap:
                nodes[new_index].children[edge] = remap[child]

    roots = [remap.get(root, 0) if root else 0 for root in db.roots]
    if len(nodes) == 1:
        nodes.append(Node())
    return Database(
        db.gap_split_us, db.min_bursts, db.min_sessions, db.max_cv_permille,
        db.training_session_count, roots, nodes, list(db.raw_records),
        list(db.processed_trace_hashes), db.training_block_count,
    )


def size_bucket(size: int) -> int:
    return min(15, max(0, int(size).bit_length() - 1))


def gap_bucket(gap: int) -> int:
    for i, edge in enumerate(GAP_EDGES_US):
        if gap <= edge:
            return i
    return GAP_BUCKETS - 1


def _quantile(counts: dict[int, int], fraction: float) -> int:
    """Exact integer quantile from a frequency map, without retaining repeats."""
    total = sum(counts.values())
    target = max(1, math.ceil(fraction * total))
    cumulative = 0
    for value, count in sorted(counts.items()):
        cumulative += count
        if cumulative >= target:
            return value
    raise ValueError("cannot calculate a quantile from an empty pattern")


def _distribution_summary(counts: dict[int, int], max_cv_permille: int):
    """Return dominant-cluster quantiles, secondary-mode metadata and stability.

    A two-cluster split is selected by minimum weighted squared error in log
    gap space. Both clusters must contain at least 25% of samples and their
    geometric-mean centers must differ by strictly more than 30%. Equal-size
    clusters use the lower-gap cluster as the primary cluster.
    """
    points = [(int(gap), int(count)) for gap, count in sorted(counts.items())
              if int(gap) > 0 and int(count) > 0]
    total = sum(count for _, count in points)
    if not total:
        return 0, 0, 0, 0, 0, False

    def cluster_summary(cluster):
        p10 = _quantile(cluster, 0.10)
        p50 = _quantile(cluster, 0.50)
        p90 = _quantile(cluster, 0.90)
        stable = (p50 > 0 and
                  (p90 - p10) * 1000 <= max_cv_permille * p50)
        return p10, p50, p90, stable

    best = None
    if len(points) >= 2:
        logs = [math.log(gap) for gap, _ in points]
        prefix_weight = [0]
        prefix_sum = [0.0]
        prefix_square = [0.0]
        for value, (_, weight) in zip(logs, points):
            prefix_weight.append(prefix_weight[-1] + weight)
            prefix_sum.append(prefix_sum[-1] + value * weight)
            prefix_square.append(prefix_square[-1] + value * value * weight)
        total_sum = prefix_sum[-1]
        total_square = prefix_square[-1]
        separation_log = math.log(1.30)
        for split in range(1, len(points)):
            left_count = prefix_weight[split]
            right_count = total - left_count
            if left_count * 4 < total or right_count * 4 < total:
                continue
            left_sum = prefix_sum[split]
            right_sum = total_sum - left_sum
            left_center_log = left_sum / left_count
            right_center_log = right_sum / right_count
            if right_center_log - left_center_log <= separation_log:
                continue
            left_cost = prefix_square[split] - left_sum * left_sum / left_count
            right_square = total_square - prefix_square[split]
            right_cost = right_square - right_sum * right_sum / right_count
            candidate = (left_cost + right_cost, split, left_count,
                         right_count, left_center_log, right_center_log)
            if best is None or candidate[:2] < best[:2]:
                best = candidate

    if best is None:
        p10, p50, p90, stable = cluster_summary(dict(points))
        return p10, p50, p90, 0, 0, stable

    _, split, left_count, right_count, left_center_log, right_center_log = best
    left_hist = dict(points[:split])
    right_hist = dict(points[split:])
    if left_count >= right_count:
        primary, secondary = left_hist, right_hist
        secondary_center = math.exp(right_center_log)
        secondary_count = right_count
    else:
        primary, secondary = right_hist, left_hist
        secondary_center = math.exp(left_center_log)
        secondary_count = left_count
    p10, p50, p90, primary_stable = cluster_summary(primary)
    _, _, _, secondary_stable = cluster_summary(secondary)
    mode2_us = int(math.floor(secondary_center + 0.5))
    mode2_permille = (secondary_count * 1000 + total // 2) // total
    return (p10, p50, p90, mode2_us, mode2_permille,
            primary_stable and secondary_stable)


def trace_drop_stats(path: Path) -> tuple[int, int] | None:
    """Return (complete records, reported drops) for a validated-footer trace."""
    path = Path(path)
    size = path.stat().st_size
    if size < GBTR_HEADER.size + GBTR_FOOTER.size:
        return None
    with path.open("rb") as stream:
        stream.seek(-GBTR_FOOTER.size, 2)
        raw = stream.read(GBTR_FOOTER.size)
    if len(raw) != GBTR_FOOTER.size:
        return None
    footer = GBTR_FOOTER.unpack(raw)
    if footer[0] != GBTR_FOOTER_MAGIC:
        return None
    return int(footer[2]), int(footer[3])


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
        recovered = footer is None or (footer is not None and footer[3] > 0)
        if footer is None:
            import warnings
            warnings.warn(
                f"{path}: missing GBTR footer; recovering {complete // GBTR_RECORD.size} complete records"
                + (f" and discarding {partial_bytes} trailing bytes" if partial_bytes else ""),
                RuntimeWarning,
            )
        elif partial_bytes:
            raise ValueError(f"{path}: trace body ends with a partial record before its footer")
        if footer is not None:
            if footer[2] != complete // GBTR_RECORD.size:
                raise ValueError(f"{path}: footer record count does not match file contents")
            if footer[3] > 0:
                import warnings
                warnings.warn(
                    f"{path}: trace reports {footer[3]} dropped records; recovering "
                    f"{complete // GBTR_RECORD.size} complete records",
                    RuntimeWarning,
                )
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

    def emit_batch(rows: list[dict], session_index: int):
        nonlocal burst_id
        groups: dict[tuple[int, int, int], list[dict]] = defaultdict(list)
        for row in rows:
            groups[(row["flow_id"], row["direction"], row["protocol"])].append(row)
        for (_flow_id, direction, protocol), flow_rows in sorted(groups.items()):
            flow_rows.sort(key=lambda x: x["timestamp_us"])
            current: list[dict] = []
            previous = 0
            for row in flow_rows:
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

    # Bound the per-file working set too. An oversized trace is consumed as
    # consecutive record chunks; every chunk keeps the source session identity.
    for session_index, path in enumerate(paths, 1):
        batch: list[dict] = []
        for row in iter_trace(Path(path)):
            batch.append(row)
            if len(batch) >= MAX_TOTAL_TRAINING_RECORDS:
                yield from emit_batch(batch, session_index)
                batch = []
        if batch:
            yield from emit_batch(batch, session_index)


def _encode_context_key(root_slot: int, path: tuple[int, ...]) -> bytes:
    path_bytes = struct.pack(f"<{len(path)}H", *path) if path else b""
    return struct.pack("<HB", root_slot, len(path)) + path_bytes


def _decode_context_key(key: bytes) -> tuple[int, tuple[int, ...]]:
    if len(key) < 3:
        raise ValueError("invalid training context key")
    root_slot, depth = struct.unpack_from("<HB", key, 0)
    if len(key) != 3 + depth * 2:
        raise ValueError("invalid training context key length")
    path = struct.unpack_from(f"<{depth}H", key, 3) if depth else ()
    return root_slot, tuple(path)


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
    if len(paths) > 0xFFFFFFFF:
        raise ValueError("GBPM training session count exceeds its 32-bit format field")
    # Trace iteration is chunked by _collect_bursts; aggregate backlog may
    # exceed the per-chunk bound without rejecting otherwise valid captures.
    for trace_path in paths:
        drop_stats = trace_drop_stats(trace_path)
        if drop_stats is None:
            continue
        complete_records, dropped_records = drop_stats
        total_records = complete_records + dropped_records
        if dropped_records and dropped_records * 100 > total_records:
            drop_pct = dropped_records * 100.0 / total_records
            raise ValueError(
                f"{trace_path}: reported drop rate {drop_pct:.3f}% exceeds 1.000% "
                f"({dropped_records}/{total_records} records)"
            )

    # First pass: bounded Space-Saving candidate selection. Native C uses
    # the same per-direction bounded 16384-slot min-heaps and slot-index tie break.
    training_block_count = 0
    candidate_by_key: dict[bytes, int] = {}
    slot_keys: list[bytes | None] = []
    slot_counts: list[int] = []
    slot_versions: list[int] = []
    heaps: tuple[list[tuple[int, int, int]], list[tuple[int, int, int]]] = ([], [])
    direction_counts = [0, 0]
    import heapq

    for burst_id, session_id, direction, protocol, rows in _collect_bursts(paths, gap_split_us):
        last_block_index = None
        for row in rows[:-1]:
            block_index = (row["timestamp_us"] - rows[0]["timestamp_us"]) // TRAINING_BLOCK_US
            if block_index != last_block_index:
                training_block_count += 1
                last_block_index = block_index
        for start in range(len(rows) - 1):
            root_slot = ((direction * 256 + protocol) * SIZE_BUCKETS) + size_bucket(rows[start]["packet_size"])
            path: tuple[int, ...] = ()
            for depth in range(1, MAX_DEPTH + 1):
                i = start + depth - 1
                if i + 1 >= len(rows):
                    break
                gap = rows[i + 1]["timestamp_us"] - rows[i]["timestamp_us"]
                if gap <= 0 or gap > gap_split_us:
                    break
                key = _encode_context_key(root_slot, path)
                slot = candidate_by_key.get(key)
                if slot is not None:
                    slot_counts[slot] += 1
                    slot_versions[slot] += 1
                    heapq.heappush(heaps[direction], (slot_counts[slot], slot, slot_versions[slot]))
                elif direction_counts[direction] < MAX_BUILD_CANDIDATES_PER_DIRECTION:
                    slot = len(slot_keys)
                    candidate_by_key[key] = slot
                    slot_keys.append(key); slot_counts.append(1); slot_versions.append(1)
                    direction_counts[direction] += 1
                    heapq.heappush(heaps[direction], (1, slot, 1))
                else:
                    heap = heaps[direction]
                    while heap:
                        count, candidate_slot, version = heapq.heappop(heap)
                        if (slot_keys[candidate_slot] is not None and
                                slot_versions[candidate_slot] == version and
                                slot_counts[candidate_slot] == count):
                            break
                    else:
                        raise ValueError("bounded candidate heap became empty")
                    evicted_key = slot_keys[candidate_slot]
                    if evicted_key is not None:
                        del candidate_by_key[evicted_key]
                    slot = candidate_slot
                    slot_keys[slot] = key
                    slot_counts[slot] = count + 1
                    slot_versions[slot] += 1
                    candidate_by_key[key] = slot
                    heapq.heappush(heap, (slot_counts[slot], slot, slot_versions[slot]))
                if len(heaps[direction]) > 4 * MAX_BUILD_CANDIDATES_PER_DIRECTION:
                    heaps[direction][:] = [
                        (slot_counts[s], s, slot_versions[s])
                        for s, active_key in enumerate(slot_keys)
                        if active_key is not None and
                        _decode_context_key(active_key)[0] // (256 * SIZE_BUCKETS) == direction
                    ]
                    heapq.heapify(heaps[direction])
                if depth >= MAX_DEPTH:
                    break
                edge = gap_bucket(gap) * SIZE_BUCKETS + size_bucket(rows[i + 1]["packet_size"])
                path = path + (edge,)

    selected: dict[bytes, tuple[int, tuple[int, ...], int, int]] = {}
    for key, slot in candidate_by_key.items():
        root_slot, path = _decode_context_key(key)
        direction = root_slot // (256 * SIZE_BUCKETS)
        selected[key] = (root_slot, path, direction, slot_counts[slot])
    # Remove any candidate whose ancestor was evicted by the bounded stream
    # sketch. Iterate shallow-to-deep so descendants of a removed parent go too.
    for key in sorted(tuple(selected), key=lambda item: len(selected[item][1])):
        root_slot, path, _direction, _estimated_count = selected[key]
        if path and _encode_context_key(root_slot, path[:-1]) not in selected:
            del selected[key]

    # Second pass: retain exact histograms and support counts only for
    # selected nodes. Per-node block/session IDs arrive in sorted order.
    stats = {
        key: _BuildNode(direction=direction, sample_count=0)
        for key, (_root_slot, _path, direction, _estimated_count) in selected.items()
    }
    histogram_entries = 0
    for burst_id, session_id, direction, protocol, rows in _collect_bursts(
            paths, gap_split_us):
        for start in range(len(rows) - 1):
            first_size_bucket = size_bucket(rows[start]["packet_size"])
            root_slot = ((direction * 256 + protocol) * SIZE_BUCKETS) + first_size_bucket
            path = ()
            for depth in range(1, MAX_DEPTH + 1):
                i = start + depth - 1
                if i + 1 >= len(rows):
                    break
                gap = rows[i + 1]["timestamp_us"] - rows[i]["timestamp_us"]
                if gap <= 0 or gap > gap_split_us:
                    break
                key = _encode_context_key(root_slot, path)
                node = stats.get(key)
                if node is not None:
                    if gap not in node.gaps:
                        reserve = MAX_HISTOGRAM_ENTRIES // 2
                        soft_limit = max(0, MAX_HISTOGRAM_ENTRIES - reserve)
                        if histogram_entries >= soft_limit and node.gaps:
                            # Match native pressure-only 64-us quantization;
                            # retain exact microsecond gaps before the cap is near.
                            quantized = max(64, ((gap + 32) // 64) * 64)
                            gap = min(node.gaps, key=lambda value: abs(value - quantized))
                        else:
                            histogram_entries += 1
                    node.gaps[gap] = node.gaps.get(gap, 0) + 1
                    node.observed_count += 1
                    block = (
                        burst_id,
                        (rows[i]["timestamp_us"] - rows[0]["timestamp_us"]) //
                        TRAINING_BLOCK_US,
                    )
                    if node.last_block != block:
                        node.bursts += 1
                        node.last_block = block
                    if node.last_session != session_id:
                        node.sessions += 1
                        node.last_session = session_id
                if depth >= MAX_DEPTH:
                    break
                edge = (gap_bucket(gap) * SIZE_BUCKETS +
                        size_bucket(rows[i + 1]["packet_size"]))
                path = path + (edge,)

    for key, node in stats.items():
        if sum(node.gaps.values()) != node.observed_count:
            raise ValueError("selected context histogram is incomplete")

    # Match the native second-stage exact Top-K selection after the bounded
    # Space-Saving candidate pass. Rank by exact observed support, then depth,
    # root slot, and path; remove descendants whose parent did not survive.
    final_keys: set[bytes] = set()
    for direction in (0, 1):
        ranked = sorted(
            (key for key, value in selected.items()
             if value[2] == direction),
            key=lambda key: (
                -stats[key].observed_count,
                len(selected[key][1]),
                selected[key][0],
                selected[key][1],
            ),
        )
        final_keys.update(ranked[:MAX_NODES_PER_DIRECTION])
    for key in sorted(tuple(final_keys), key=lambda item: len(selected[item][1])):
        root_slot, path, _direction, _estimated_count = selected[key]
        if path and _encode_context_key(root_slot, path[:-1]) not in final_keys:
            final_keys.remove(key)
    selected = {key: value for key, value in selected.items() if key in final_keys}
    stats = {key: value for key, value in stats.items() if key in final_keys}

    # Native keeps a 4x online candidate pool, then ranks exact second-pass
    # counts and retains the strongest 4096 nodes per direction.
    exact_selected: set[bytes] = set()
    for direction in (0, 1):
        ranked = sorted(
            (key for key, value in selected.items() if value[2] == direction),
            key=lambda key: (
                -stats[key].observed_count,
                len(selected[key][1]),
                selected[key][0],
                selected[key][1],
            ),
        )[:MAX_NODES_PER_DIRECTION]
        exact_selected.update(ranked)
    for key in sorted(tuple(exact_selected), key=lambda item: len(selected[item][1])):
        root_slot, path, _direction, _estimated_count = selected[key]
        if path and _encode_context_key(root_slot, path[:-1]) not in exact_selected:
            exact_selected.remove(key)
    selected = {key: selected[key] for key in exact_selected}
    stats = {key: stats[key] for key in exact_selected}

    order = sorted(
        selected,
        key=lambda key: (len(selected[key][1]), selected[key][0],
                         selected[key][1]),
    )
    roots = [0] * ROOT_COUNT
    nodes = [Node()]
    index_by_key: dict[bytes, int] = {}
    for key in order:
        root_slot, path, direction, _sample_count = selected[key]
        values = stats[key]
        node = Node(
            gaps=dict(values.gaps),
            sample_count=values.observed_count,
            bursts=values.bursts,
            sessions=values.sessions,
            flags=FLAG_DIRECTION_IN if direction == 1 else 0,
        )
        (node.p10, node.p50, node.p90,
         node.mode2_us, node.mode2_permille, stable) = (
            _distribution_summary(node.gaps, max_cv_permille)
        )
        if (node.bursts >= min_bursts and
                node.sessions >= min_sessions and stable):
            node.flags |= FLAG_ELIGIBLE

        node_index = len(nodes)
        nodes.append(node)
        index_by_key[key] = node_index
        if not path:
            roots[root_slot] = node_index
        else:
            parent_key = _encode_context_key(root_slot, path[:-1])
            parent_index = index_by_key.get(parent_key)
            if not parent_index:
                raise ValueError(
                    "completed training trie lost a parent during materialization"
                )
            edge = path[-1]
            nodes[parent_index].children[edge] = node_index

    if len(nodes) == 1:
        nodes.append(Node())
    result = Database(
        gap_split_us, min_bursts, min_sessions, max_cv_permille,
        len(paths), roots, nodes, [],
        training_block_count=training_block_count,
    )
    return _rebuild_suffix_links(result)


def merge_databases(previous: Database, incoming: Database,
                    decay_permille: int = 900) -> Database:
    """Decay old sufficient statistics, then merge one new batch."""
    if not 0 <= decay_permille <= 1000:
        raise ValueError("decay_permille must be in 0..1000")
    config = (previous.gap_split_us, previous.min_bursts,
              previous.min_sessions, previous.max_cv_permille)
    if config != (incoming.gap_split_us, incoming.min_bursts,
                  incoming.min_sessions, incoming.max_cv_permille):
        raise ValueError("cannot merge databases with different training configuration")
    if not previous.processed_trace_hashes or not incoming.processed_trace_hashes:
        raise ValueError("incremental merge requires persisted trace identities for idempotence")
    if any(not node.gaps and node.sample_count for node in previous.nodes[1:]):
        raise ValueError("previous GBPM has no exact gap histogram; full trace rebuild required")
    # This is an identity/diagnostic total, not a statistical support
    # counter. Keep it cumulative so it remains consistent with the unique
    # processed trace hashes; only per-node sufficient statistics decay.
    merged_training_sessions = (
        previous.training_session_count + incoming.training_session_count
    )
    if merged_training_sessions > 0xFFFFFFFF:
        raise ValueError("merged training session count exceeds GBPM format limit")

    roots = [0] * ROOT_COUNT
    nodes = [Node()]

    def combine(old_index: int, new_index: int) -> int:
        if not old_index and not new_index:
            return 0
        old_node = previous.nodes[old_index] if old_index else None
        new_node = incoming.nodes[new_index] if new_index else None
        template = old_node or new_node
        merged = Node()
        merged.flags = template.flags & FLAG_DIRECTION_IN
        old_gaps = ({
            gap: count * decay_permille // 1000
            for gap, count in old_node.gaps.items()
            if count * decay_permille // 1000 > 0
        } if old_node else {})
        old_sample_count = sum(old_gaps.values())
        active_flags = ((old_node.flags if old_node and old_sample_count else 0) |
                        (new_node.flags if new_node else 0)) & (0xF << ACTIVE_SHIFT)
        merged.gaps.update(old_gaps)
        if new_node:
            for gap, count in new_node.gaps.items():
                merged.gaps[gap] = merged.gaps.get(gap, 0) + count
        merged.sample_count = sum(merged.gaps.values())
        # Preserve one unit of positive support while decay is non-zero.
        # Flooring 1 * 900 / 1000 to zero erased single-session evidence.
        def decay_support(value: int) -> int:
            if value <= 0 or decay_permille == 0:
                return 0
            return max(1, value * decay_permille // 1000)

        old_bursts = decay_support(old_node.bursts) if old_node else 0
        new_bursts = new_node.bursts if new_node else 0
        old_sessions = decay_support(old_node.sessions) if old_node else 0
        new_sessions = new_node.sessions if new_node else 0
        # Histogram bins are decayed independently. Their integer floors can
        # retain fewer samples than the independently decayed support counts;
        # clamp support to the observations that actually survived so GBPM
        # invariants hold without inventing samples or eligibility evidence.
        merged.bursts = min(old_bursts + new_bursts, merged.sample_count)
        merged.sessions = min(old_sessions + new_sessions, merged.bursts)
        if merged.sample_count:
            (merged.p10, merged.p50, merged.p90,
             merged.mode2_us, merged.mode2_permille, stable) = (
                _distribution_summary(merged.gaps, previous.max_cv_permille)
            )
            if (merged.bursts >= previous.min_bursts and
                    merged.sessions >= previous.min_sessions and stable):
                merged.flags |= FLAG_ELIGIBLE | active_flags
        nodes.append(merged)
        result_index = len(nodes) - 1
        old_children = old_node.children if old_node else [0] * CHILD_BUCKETS
        new_children = new_node.children if new_node else [0] * CHILD_BUCKETS
        for edge, (old_child, new_child) in enumerate(zip(old_children, new_children)):
            child = combine(old_child, new_child)
            merged.children[edge] = child
        return result_index

    for slot, (old_root, new_root) in enumerate(zip(previous.roots, incoming.roots)):
        roots[slot] = combine(old_root, new_root)
    if len(nodes) == 1:
        nodes.append(Node())
    merged = Database(
        previous.gap_split_us, previous.min_bursts,
        previous.min_sessions, previous.max_cv_permille,
        merged_training_sessions,
        roots, nodes, [],
        sorted(set(previous.processed_trace_hashes) |
               set(incoming.processed_trace_hashes)),
        None,
    )
    return _rebuild_suffix_links(_prune_database_nodes(merged))


def _node_to_bytes(node: Node) -> bytes:
    return GBPM_NODE.pack(
        *node.children, node.p10, node.p50, node.p90,
        node.bursts, node.sessions, node.sample_count, node.flags,
        node.suffix_link, node.mode2_us, node.mode2_permille,
    )


def _backup_legacy_database(path: Path) -> None:
    if not path.exists():
        return
    with path.open("rb") as stream:
        header = stream.read(GBPM_HEADER.size)
    if len(header) >= GBPM_HEADER.size:
        try:
            magic, version, *_ = GBPM_HEADER.unpack(header)
        except struct.error:
            magic, version = None, 0
        if magic == GBPM_MAGIC and version == GBPM_VERSION:
            return
        if magic == GBPM_MAGIC and version > GBPM_VERSION:
            raise ValueError("refusing to overwrite a newer GBPM database")
    backup = path.with_name(path.name + ".v5.bak")
    if backup.exists():
        return
    temporary = backup.with_suffix(backup.suffix + ".tmp")
    with path.open("rb") as source, temporary.open("wb") as target:
        shutil.copyfileobj(source, target)
        target.flush()
        os.fsync(target.fileno())
    temporary.replace(backup)


def save_database(db: Database, path: Path) -> None:
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    _backup_legacy_database(path)
    roots_bytes = struct.pack(f"<{len(db.roots)}I", *db.roots)
    node_bytes = b"".join(_node_to_bytes(n) for n in db.nodes[1:])
    raw_bytes = b"".join(GBPM_RAW_RECORD.pack(*record) for record in db.raw_records)
    if len(raw_bytes) > GBPM_MAX_SECTION_BYTES:
        raise ValueError("GBPM raw sample section exceeds its 32-bit on-disk format limit")
    payload = roots_bytes + node_bytes + raw_bytes
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    header = GBPM_HEADER.pack(
        GBPM_MAGIC, GBPM_VERSION, GBPM_HEADER.size, GBPM_NODE.size,
        len(db.nodes) - 1, db.gap_split_us, db.min_bursts,
        db.min_sessions, db.max_cv_permille, len(db.roots),
        db.training_session_count, len(db.raw_records), len(raw_bytes), crc,
    )
    histogram = b"".join(
        GBPM_HIST_RECORD.pack(node_index, gap, count)
        for node_index, node in enumerate(db.nodes[1:], start=1)
        for gap, count in sorted(node.gaps.items())
    )
    if len(histogram) > GBPM_MAX_SECTION_BYTES:
        raise ValueError("GBPM gap histogram exceeds its 32-bit section limit")
    has_exact_histogram = all(
        not node.sample_count or sum(node.gaps.values()) == node.sample_count
        for node in db.nodes[1:]
    )
    hist_header = (GBPM_HIST_HEADER.pack(
        GBPM_HIST_MAGIC, 1, len(histogram) // GBPM_HIST_RECORD.size,
        len(histogram), zlib.crc32(histogram) & 0xFFFFFFFF,
    ) if has_exact_histogram else b"")
    if not has_exact_histogram and db.processed_trace_hashes:
        raise ValueError("cannot persist trace identities without exact mergeable histograms")
    if any(len(value) != GBPM_HASH_BYTES * 2 for value in db.processed_trace_hashes):
        raise ValueError("invalid processed trace SHA-256 entry")
    hash_payload = b"".join(bytes.fromhex(value)
                              for value in sorted(set(db.processed_trace_hashes)))
    hash_header = (GBPM_HASH_HEADER.pack(
        GBPM_HASH_MAGIC, 1, len(hash_payload) // GBPM_HASH_BYTES,
        len(hash_payload), zlib.crc32(hash_payload) & 0xFFFFFFFF,
    ) if hash_payload else b"")
    tmp = path.with_suffix(path.suffix + ".tmp")
    with tmp.open("wb") as stream:
        stream.write(header)
        stream.write(payload)
        if hist_header:
            stream.write(hist_header)
            stream.write(histogram)
        if hash_header:
            stream.write(hash_header)
            stream.write(hash_payload)
        stream.flush()
        os.fsync(stream.fileno())
    tmp.replace(path)

def load_database(path: Path) -> Database:
    raw = Path(path).read_bytes()
    if len(raw) < GBPM_HEADER.size:
        raise ValueError("truncated GBPM header")
    fields = GBPM_HEADER.unpack_from(raw)
    (magic, version, hsize, node_size, node_count, gap_split, min_bursts,
     min_sessions, max_cv, root_count, training_sessions, raw_count, raw_bytes, crc) = fields
    if magic != GBPM_MAGIC or version not in (4, 5, GBPM_VERSION) or hsize != GBPM_HEADER.size:
        raise ValueError("invalid GBPM magic/version/header")
    expected_node_size = GBPM_NODE.size if version == GBPM_VERSION else GBPM_NODE_V5.size
    node_struct = GBPM_NODE if version == GBPM_VERSION else GBPM_NODE_V5
    if node_size != expected_node_size or root_count != ROOT_COUNT:
        raise ValueError("GBPM layout mismatch")
    if not 1 <= node_count <= 2 * MAX_NODES_PER_DIRECTION:
        raise ValueError("invalid GBPM node count")
    if not 1_000 <= gap_split <= 20_000_000 or min_bursts < 1 or min_sessions < 1:
        raise ValueError("invalid GBPM training thresholds")
    if not 1 <= max_cv <= 1000 or training_sessions < 1:
        raise ValueError("GBPM invalid training session metadata")
    if (raw_count > GBPM_MAX_SECTION_BYTES // GBPM_RAW_RECORD.size or
            raw_bytes != raw_count * GBPM_RAW_RECORD.size):
        raise ValueError("GBPM raw sample section length invalid")
    payload = raw[hsize:]
    expected = root_count * 4 + node_count * node_size + raw_bytes
    if len(payload) < expected or (zlib.crc32(payload[:expected]) & 0xFFFFFFFF) != crc:
        raise ValueError("GBPM length or CRC mismatch")
    roots = list(struct.unpack_from(f"<{root_count}I", payload, 0))
    nodes = [Node()]
    offset = root_count * 4
    for _ in range(node_count):
        values = node_struct.unpack_from(payload, offset)
        offset += node_size
        nodes.append(Node(
            children=list(values[:CHILD_BUCKETS]),
            p10=values[CHILD_BUCKETS], p50=values[CHILD_BUCKETS + 1],
            p90=values[CHILD_BUCKETS + 2],
            bursts=values[CHILD_BUCKETS + 3],
            sessions=values[CHILD_BUCKETS + 4],
            gaps={},
            sample_count=values[CHILD_BUCKETS + 5],
            flags=values[CHILD_BUCKETS + 6],
            suffix_link=(values[CHILD_BUCKETS + 7] if version == GBPM_VERSION else 0),
            mode2_us=(values[CHILD_BUCKETS + 8] if version == GBPM_VERSION else 0),
            mode2_permille=(values[CHILD_BUCKETS + 9] if version == GBPM_VERSION else 0),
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
        if node.sessions > node.bursts or node.bursts > node.sample_count:
            raise ValueError("GBPM inconsistent node sample counts")
        if node.flags & ~(FLAG_ELIGIBLE | FLAG_DIRECTION_IN | (0xF << ACTIVE_SHIFT)):
            raise ValueError("GBPM contains unknown node flags")
        if (node.flags & (0xF << ACTIVE_SHIFT)) and not (node.flags & FLAG_ELIGIBLE):
            raise ValueError("GBPM Active flag set on ineligible node")
        node_direction = 1 if (node.flags & FLAG_DIRECTION_IN) else 0
        if (node.suffix_link > node_count or
                (node.suffix_link and node.suffix_link >= node_index)):
            raise ValueError("GBPM suffix link is out of range or cyclic")
        if (node.mode2_us > gap_split or node.mode2_permille > 1000 or
                ((node.mode2_us == 0) != (node.mode2_permille == 0))):
            raise ValueError("GBPM Mode2 fields are inconsistent")
        if node.suffix_link:
            suffix_direction = 1 if (nodes[node.suffix_link].flags & FLAG_DIRECTION_IN) else 0
            if suffix_direction != node_direction:
                raise ValueError("GBPM suffix link crosses direction boundary")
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
    extension = payload[expected:]
    if extension:
        if len(extension) < GBPM_HIST_HEADER.size:
            raise ValueError("truncated GBPM sufficient-statistics extension")
        hist_magic, hist_version, hist_count, hist_bytes, hist_crc = \
            GBPM_HIST_HEADER.unpack_from(extension)
        hist_payload = extension[GBPM_HIST_HEADER.size:]
        if (hist_magic != GBPM_HIST_MAGIC or hist_version != 1 or
                hist_bytes != hist_count * GBPM_HIST_RECORD.size or
                len(hist_payload) < hist_bytes):
            raise ValueError("invalid GBPM sufficient-statistics extension length or CRC")
        if (zlib.crc32(hist_payload[:hist_bytes]) & 0xFFFFFFFF) != hist_crc:
            raise ValueError("GBPM sufficient-statistics CRC mismatch")
        histogram_sums = [0] * (node_count + 1)
        for offset in range(0, hist_bytes, GBPM_HIST_RECORD.size):
            node_index, gap, count = GBPM_HIST_RECORD.unpack_from(hist_payload, offset)
            if (node_index == 0 or node_index > node_count or gap == 0 or
                    gap > gap_split or count == 0):
                raise ValueError("invalid GBPM gap histogram record")
            node = nodes[node_index]
            if gap in node.gaps:
                raise ValueError("duplicate GBPM gap histogram record")
            node.gaps[gap] = count
            histogram_sums[node_index] += count
        for node_index in range(1, node_count + 1):
            if histogram_sums[node_index] != nodes[node_index].sample_count:
                raise ValueError("GBPM gap histogram does not match node sample count")
    remaining_extension = hist_payload[hist_bytes:] if extension else b""
    processed_hashes = []
    if remaining_extension:
        if len(remaining_extension) < GBPM_HASH_HEADER.size:
            raise ValueError("truncated GBPM processed-trace hash extension")
        hash_magic, hash_version, hash_count, hash_bytes, hash_crc = \
            GBPM_HASH_HEADER.unpack_from(remaining_extension)
        hash_payload = remaining_extension[GBPM_HASH_HEADER.size:]
        if (hash_magic != GBPM_HASH_MAGIC or hash_version != 1 or
                hash_bytes != hash_count * GBPM_HASH_BYTES or
                len(hash_payload) != hash_bytes or
                (zlib.crc32(hash_payload) & 0xFFFFFFFF) != hash_crc):
            raise ValueError("invalid GBPM processed-trace hash extension")
        processed_hashes = [
            hash_payload[offset:offset + GBPM_HASH_BYTES].hex()
            for offset in range(0, hash_bytes, GBPM_HASH_BYTES)
        ]
        if len(set(processed_hashes)) != len(processed_hashes):
            raise ValueError("duplicate GBPM processed-trace hash")
    return Database(gap_split, min_bursts, min_sessions, max_cv,
                    training_sessions, roots, nodes, raw_records, processed_hashes)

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
    """Yield per-flow priors with the C runtime's suffix and cooldown behavior."""
    state = {}
    for row in rows:
        direction = int(row["direction"])
        protocol = int(row["protocol"])
        flow = (row["session_id"], row["flow_id"], direction, protocol)
        ts = int(row["timestamp_us"])
        packet_size = int(row["packet_size"])
        prior = state.get(flow)
        gap = None if prior is None else ts - prior["last_ts"]
        new_burst = (prior is None or gap is None or gap <= 0 or
                     gap > db.gap_split_us)

        cooldown_packets = 0 if prior is None else prior["cooldown_packets"]
        cooldown_this_packet = cooldown_packets > 0
        if cooldown_this_packet:
            cooldown_packets -= 1
        consecutive_misses = 0 if prior is None else prior["consecutive_misses"]

        if new_burst:
            consecutive_misses = 0
            size_bin = size_bucket(packet_size)
            root_slot = ((direction * 256 + protocol) * SIZE_BUCKETS) + size_bin
            node_index = db.roots[root_slot]
            packet_index = 1
        else:
            if prior["predicted_interval_us"]:
                if prior["p10_us"] <= gap <= prior["p90_us"]:
                    consecutive_misses = 0
                else:
                    consecutive_misses = min(2, consecutive_misses + 1)
                    if consecutive_misses >= 2 and cooldown_packets == 0:
                        cooldown_packets = 32
                        cooldown_this_packet = True
                        consecutive_misses = 0

            packet_index = prior["packet_index"] + 1
            node_index = 0
            current_index = prior["node"]
            gap_bin = gap_bucket(gap)
            size_bin = size_bucket(packet_size)
            for _ in range(MAX_DEPTH):
                if not current_index or current_index >= len(db.nodes):
                    break
                parent = db.nodes[current_index]
                for candidate_gap in (gap_bin, gap_bin - 1, gap_bin + 1):
                    if candidate_gap < 0 or candidate_gap >= GAP_BUCKETS:
                        continue
                    edge = candidate_gap * SIZE_BUCKETS + size_bin
                    child = parent.children[edge]
                    if child:
                        node_index = child
                        break
                if node_index:
                    break
                current_index = parent.suffix_link

            if not node_index:
                root_slot = ((direction * 256 + protocol) * SIZE_BUCKETS) + size_bin
                node_index = db.roots[root_slot]

        pred = None
        p10 = p50 = p90 = 0
        predicted_interval = 0
        if node_index and node_index < len(db.nodes):
            node = db.nodes[node_index]
            if node.flags & FLAG_ELIGIBLE and not cooldown_this_packet:
                p10, p50, p90 = node.p10, node.p50, node.p90
                pred = ts + p50
                predicted_interval = p50
        state[flow] = {
            "last_ts": ts,
            "node": node_index,
            "packet_index": min(packet_index, MAX_DEPTH),
            "predicted_interval_us": predicted_interval,
            "p10_us": p10,
            "p90_us": p90,
            "consecutive_misses": consecutive_misses,
            "cooldown_packets": cooldown_packets,
        }
        yield {
            **row,
            "packet_index": packet_index,
            "node_index": node_index,
            "memory_deadline_us": pred,
            "p10_us": p10,
            "p50_us": p50,
            "p90_us": p90,
            "active_logic_mask": ((db.nodes[node_index].flags >> ACTIVE_SHIFT) & 0xF)
                if node_index else 0,
        }
