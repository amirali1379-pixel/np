#!/usr/bin/env python3
"""Fail-closed held-out-session acceptance for GameBubble Off/Shadow/Active runs.

Manifest paths are relative to the manifest file unless absolute. N1-N6,
MemoryExpert, and SoftBlend provide replay and timing CSVs for Off/Shadow/Active
against the same ordered held-out GBTR sessions. PatternMemory is checked using
the hash-bound gbmem_replay.py report; DriftGuard has its separate T12 gate.
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import json
import math
import pathlib
import struct
from collections import Counter, defaultdict
from typing import Any

REPLAY_FIELDS = (
    "session", "flow", "dir", "logic", "pos_in_burst", "timestamp_us",
    "actual_interval_us", "next_arrival_us", "eligible_deadline_us", "window_us",
)
IDENTITY_FIELDS = (
    "session", "flow", "dir", "logic", "pos_in_burst", "timestamp_us",
)
COMPARE_FIELDS = REPLAY_FIELDS
TIMING_FIELDS = (
    "session", "flow", "dir", "logic", "process_us", "spin_mode",
    "previous_forecast", "prearrival_coverage_us",
)
ALL_LOGICS = {0, 1, 2, 3}
ALL_GROUPS = {(logic, direction) for logic in ALL_LOGICS for direction in (0, 1)}
TECHNIQUE_LOGICS = {
    "PatternMemory": (0, 1, 2, 3),
    "N1": (1, 2, 3),
    "N2": (0, 1, 2, 3),
    "N3": (0, 1, 2, 3),
    "N4": (2, 3),
    "N5": (2,),
    "N6": (1, 2, 3),
    "MemoryExpert": (2,),
    "SoftBlend": (0, 1, 3),
}
SPIN_TECHNIQUES = {"N3", "SoftBlend"}
WINDOW_TECHNIQUES = {"N2"}
DEADLINE_TECHNIQUES = {"PatternMemory", "SoftBlend"}


class AcceptanceError(ValueError):
    pass


GBTR_HEADER = struct.Struct("<IHHIIQQ")
GBTR_RECORD = struct.Struct("<QIIBBH")
GBTR_FOOTER = struct.Struct("<IIQQ")
GBTR_MAGIC = 0x52544247
GBTR_VERSION = 1
GBTR_FOOTER_MAGIC = 0x46544247


def read_gbtr_packet_identity(path: pathlib.Path) -> Counter[tuple[int, int, int]]:
    """Validate GBTR v1 and return packet identities accepted by the production replay tracker."""
    if path.suffix.lower() != ".gbtr":
        raise AcceptanceError(f"{path}: held-out predictor traces must use the .gbtr format")
    try:
        file_size = path.stat().st_size
        with path.open("rb") as stream:
            raw_header = stream.read(GBTR_HEADER.size)
            if len(raw_header) != GBTR_HEADER.size:
                raise AcceptanceError(f"{path}: truncated GBTR header")
            magic, version, header_bytes, record_bytes, _flags, _salt, _reserved = (
                GBTR_HEADER.unpack(raw_header)
            )
            if (magic != GBTR_MAGIC or version != GBTR_VERSION or
                    header_bytes < GBTR_HEADER.size or
                    record_bytes < GBTR_RECORD.size or record_bytes > 65536):
                raise AcceptanceError(f"{path}: unsupported or invalid GBTR v1 header")
            if file_size < header_bytes + GBTR_FOOTER.size:
                raise AcceptanceError(f"{path}: truncated GBTR container")
            stream.seek(file_size - GBTR_FOOTER.size)
            raw_footer = stream.read(GBTR_FOOTER.size)
            if len(raw_footer) != GBTR_FOOTER.size:
                raise AcceptanceError(f"{path}: truncated GBTR footer")
            footer_magic, footer_bytes, records_written, records_dropped = (
                GBTR_FOOTER.unpack(raw_footer)
            )
            if footer_magic != GBTR_FOOTER_MAGIC or footer_bytes != GBTR_FOOTER.size:
                raise AcceptanceError(f"{path}: missing or invalid GBTR footer")
            data_bytes = file_size - header_bytes - GBTR_FOOTER.size
            if data_bytes % record_bytes:
                raise AcceptanceError(f"{path}: GBTR record area is not record-aligned")
            actual_records = data_bytes // record_bytes
            if records_written != actual_records:
                raise AcceptanceError(
                    f"{path}: GBTR footer record count mismatch "
                    f"(footer={records_written}, actual={actual_records})"
                )
            if records_dropped:
                raise AcceptanceError(
                    f"{path}: incomplete GBTR capture reports {records_dropped} dropped records"
                )
            if actual_records == 0:
                raise AcceptanceError(f"{path}: GBTR trace contains no packet records")

            stream.seek(header_bytes)
            identities: Counter[tuple[int, int, int]] = Counter()
            last_timestamp_by_flow: dict[tuple[int, int, int], int] = {}
            for index in range(actual_records):
                raw_record = stream.read(record_bytes)
                if len(raw_record) != record_bytes:
                    raise AcceptanceError(f"{path}: truncated GBTR record {index}")
                timestamp_us, flow_id, _packet_size, direction, protocol, _reserved = (
                    GBTR_RECORD.unpack(raw_record[:GBTR_RECORD.size])
                )
                if timestamp_us == 0 or direction > 1 or protocol == 0:
                    raise AcceptanceError(
                        f"{path}: invalid GBTR record {index} timestamp/direction/protocol"
                    )
                # Match gbtr_tracker_accept() in tests/portable/gbtr_replay_io.c:
                # concurrent capture producers can interleave equal or regressing
                # timestamps; replay intentionally drops those records per flow.
                tracker_key = (flow_id, protocol, direction)
                previous_timestamp = last_timestamp_by_flow.get(tracker_key)
                if previous_timestamp is not None and timestamp_us <= previous_timestamp:
                    continue
                last_timestamp_by_flow[tracker_key] = timestamp_us
                identities[(flow_id, direction, timestamp_us)] += 1
            return identities
    except OSError as error:
        raise AcceptanceError(f"{path}: cannot read GBTR trace: {error}") from error


def percentile(values: list[float], pct: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    rank = max(1, math.ceil((pct / 100.0) * len(ordered)))
    return ordered[min(rank - 1, len(ordered) - 1)]


def resolve(base: pathlib.Path, value: str) -> pathlib.Path:
    path = pathlib.Path(value)
    return path if path.is_absolute() else (base / path).resolve()


def sha256_file(path: pathlib.Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def load_traces(manifest: dict[str, Any], base: pathlib.Path) -> tuple[list[pathlib.Path], list[pathlib.Path], list[Counter[tuple[int, int, int]]]]:
    train_values = manifest.get("train_traces")
    test_values = manifest.get("test_traces")
    if not isinstance(train_values, list) or not train_values:
        raise AcceptanceError("manifest must list at least one train_traces GBTR file")
    if not isinstance(test_values, list) or len(test_values) < 2:
        raise AcceptanceError("T13 requires at least two unseen test_traces GBTR sessions")
    train = [resolve(base, str(value)) for value in train_values]
    test = [resolve(base, str(value)) for value in test_values]
    for label, paths in (("train", train), ("test", test)):
        for path in paths:
            if not path.is_file():
                raise AcceptanceError(f"{label} GBTR file not found: {path}")
    for path in train:
        read_gbtr_packet_identity(path)
    test_packet_identities = [read_gbtr_packet_identity(path) for path in test]
    train_hash_list = [sha256_file(path) for path in train]
    if len(set(train_hash_list)) != len(train_hash_list):
        raise AcceptanceError("train_traces contains duplicate GBTR content")
    train_hashes = set(train_hash_list)
    test_hashes = [sha256_file(path) for path in test]
    if len(set(test_hashes)) != len(test_hashes):
        raise AcceptanceError("test_traces contains duplicate GBTR content")
    overlap = train_hashes.intersection(test_hashes)
    if overlap:
        raise AcceptanceError("train/test GBTR overlap detected by SHA-256")
    return train, test, test_packet_identities


def load_replay(path: pathlib.Path) -> list[dict[str, int | str]]:
    if not path.is_file():
        raise AcceptanceError(f"replay CSV not found: {path}")
    with path.open("r", newline="", encoding="utf-8-sig") as stream:
        reader = csv.DictReader(stream)
        missing = set(REPLAY_FIELDS).difference(reader.fieldnames or [])
        if missing:
            raise AcceptanceError(f"{path}: missing replay columns {sorted(missing)}")
        rows: list[dict[str, int | str]] = []
        seen: set[tuple[int | str, ...]] = set()
        for line, raw in enumerate(reader, 2):
            try:
                row = {
                    field: int(raw[field])
                    for field in REPLAY_FIELDS if field not in ("dir", "flow")
                }
                direction = raw["dir"].strip().upper()
                if direction not in ("OUT", "IN"):
                    raise ValueError("dir must be OUT or IN")
                flow_id = raw["flow"].strip().lower()
                if not flow_id:
                    raise ValueError("flow id is empty")
                row["flow"] = flow_id
                row["dir"] = 0 if direction == "OUT" else 1
            except (TypeError, ValueError) as error:
                raise AcceptanceError(f"{path}:{line}: invalid replay row: {error}") from error
            identity = tuple(row[field] for field in IDENTITY_FIELDS)
            if identity in seen:
                raise AcceptanceError(f"{path}:{line}: duplicate packet identity {identity}")
            seen.add(identity)
            rows.append(row)
    if not rows:
        raise AcceptanceError(f"{path}: replay CSV contains no packets")
    return rows


def load_timings(path: pathlib.Path, replay_rows: list[dict[str, int | str]]) -> list[dict[str, float | int | str]]:
    if not path.is_file():
        raise AcceptanceError(f"timing CSV not found: {path}")
    with path.open("r", newline="", encoding="utf-8-sig") as stream:
        reader = csv.DictReader(stream)
        missing = set(TIMING_FIELDS).difference(reader.fieldnames or [])
        if missing:
            raise AcceptanceError(f"{path}: missing timing columns {sorted(missing)}")
        rows: list[dict[str, float | int | str]] = []
        for line, raw in enumerate(reader, 2):
            try:
                direction = raw["dir"].strip().upper()
                if direction not in ("OUT", "IN"):
                    raise ValueError("dir must be OUT or IN")
                process_us = float(raw["process_us"])
                if not math.isfinite(process_us) or process_us < 0:
                    raise ValueError("process_us must be finite and non-negative")
                previous_forecast = int(raw["previous_forecast"])
                if previous_forecast not in (0, 1):
                    raise ValueError("previous_forecast must be 0 or 1")
                spin_mode = int(raw["spin_mode"])
                if spin_mode < 0:
                    raise ValueError("spin_mode must be non-negative")
                prearrival_coverage_us = int(raw["prearrival_coverage_us"])
                if prearrival_coverage_us < 0:
                    raise ValueError("prearrival_coverage_us must be non-negative")
                rows.append({
                    "session": int(raw["session"]),
                    "flow": raw["flow"].strip().lower(),
                    "dir": 0 if direction == "OUT" else 1,
                    "logic": int(raw["logic"]),
                    "process_us": process_us,
                    "spin_mode": spin_mode,
                    "previous_forecast": previous_forecast,
                    "prearrival_coverage_us": prearrival_coverage_us,
                })
            except (TypeError, ValueError) as error:
                raise AcceptanceError(f"{path}:{line}: invalid timing row: {error}") from error
    if len(rows) != len(replay_rows):
        raise AcceptanceError(
            f"{path}: timing rows ({len(rows)}) do not match replay rows ({len(replay_rows)})"
        )
    for index, (timing, replay) in enumerate(zip(rows, replay_rows), 1):
        for field in ("session", "flow", "dir", "logic"):
            if timing[field] != replay[field]:
                raise AcceptanceError(
                    f"{path}: timing/replay row {index} mismatch in {field}"
                )
    return rows


def validate_sessions(rows: list[dict[str, int | str]], test_count: int, path: pathlib.Path) -> None:
    expected = set(range(1, test_count + 1))
    actual = {row["session"] for row in rows}
    if actual != expected:
        raise AcceptanceError(
            f"{path}: replay sessions {sorted(actual)} do not match ordered held-out sessions "
            f"{sorted(expected)}"
        )


def validate_full_logic_matrix(
    rows: list[dict[str, int | str]],
    test_packet_identities: list[Counter[tuple[int, int, int]]],
    path: pathlib.Path,
) -> None:
    seen: set[tuple[int | str, ...]] = set()
    for row in rows:
        identity = tuple(row[field] for field in IDENTITY_FIELDS)
        if identity in seen:
            raise AcceptanceError(f"{path}: duplicate replay row across CSV parts: {identity}")
        seen.add(identity)
    for session, expected_packets in enumerate(test_packet_identities, 1):
        session_rows = [row for row in rows if row["session"] == session]
        actual_groups = {(row["logic"], row["dir"]) for row in session_rows}
        if actual_groups != ALL_GROUPS:
            missing = sorted(ALL_GROUPS.difference(actual_groups))
            raise AcceptanceError(
                f"{path}: held-out session {session} missing Logic/direction groups {missing}"
            )
        for logic in sorted(ALL_LOGICS):
            actual_packets: Counter[tuple[int, int, int]] = Counter()
            for row in session_rows:
                if row["logic"] != logic:
                    continue
                try:
                    flow_id = int(str(row["flow"]), 10)
                except ValueError as error:
                    raise AcceptanceError(
                        f"{path}: replay flow id must be the decimal FlowId emitted by Production"
                    ) from error
                actual_packets[(flow_id, int(row["dir"]), int(row["timestamp_us"]))] += 1
            if actual_packets != expected_packets:
                missing_packets = sum((expected_packets - actual_packets).values())
                extra_packets = sum((actual_packets - expected_packets).values())
                raise AcceptanceError(
                    f"{path}: session {session} Logic {logic} does not match its GBTR source "
                    f"(missing={missing_packets}, extra={extra_packets})"
                )


def row_signature(row: dict[str, int | str]) -> tuple[int | str, ...]:
    return tuple(row[field] for field in COMPARE_FIELDS)


def metrics(rows: list[dict[str, int | str]], expected_groups: set[tuple[int, int]]) -> dict[tuple[int, int], dict[str, float | int]]:
    by_flow: dict[tuple[int, str, int, int], list[dict[str, int | str]]] = defaultdict(list)
    for row in rows:
        by_flow[(row["session"], row["flow"], row["dir"], row["logic"])].append(row)

    accum: dict[tuple[int, int], dict[str, Any]] = {
        group: {"errors": [], "hits": 0, "evaluated": 0, "false_arms": 0}
        for group in expected_groups
    }
    for (session, flow, direction, logic), flow_rows in by_flow.items():
        del session, flow
        flow_rows.sort(key=lambda item: (item["timestamp_us"], item["pos_in_burst"]))
        if (logic, direction) not in accum:
            continue
        bucket = accum[(logic, direction)]
        for previous, current in zip(flow_rows, flow_rows[1:]):
            if previous["next_arrival_us"] == 0:
                continue
            actual = current["timestamp_us"] - previous["timestamp_us"]
            predicted = previous["next_arrival_us"] - previous["timestamp_us"]
            if actual <= 0 or predicted <= 0:
                continue
            error = abs(actual - predicted)
            window = max(0, previous["window_us"])
            bucket["errors"].append(float(error))
            bucket["evaluated"] += 1
            if error <= window:
                bucket["hits"] += 1
            deadline = previous["eligible_deadline_us"]
            if deadline and current["timestamp_us"] > deadline + window:
                bucket["false_arms"] += 1

    result: dict[tuple[int, int], dict[str, float | int]] = {}
    for group, bucket in accum.items():
        errors = bucket["errors"]
        if not errors:
            raise AcceptanceError(
                f"no scored predictions for Logic {group[0]} "
                f"{'OUT' if group[1] == 0 else 'IN'}"
            )
        result[group] = {
            "evaluated": int(bucket["evaluated"]),
            "mae_us": sum(errors) / len(errors),
            "p95_abs_error_us": percentile(errors, 95),
            "hit_inside_window_pct": 100.0 * bucket["hits"] / bucket["evaluated"],
            "false_arm_proxy_count": int(bucket["false_arms"]),
        }
    return result


def spin_metrics(timings: list[dict[str, float | int | str]]) -> dict[tuple[int, int], dict[str, float]]:
    coverage_by_group: dict[tuple[int, int], list[float]] = {
        group: [] for group in ALL_GROUPS
    }
    for timing in timings:
        if not int(timing["previous_forecast"]):
            continue
        group = (int(timing["logic"]), int(timing["dir"]))
        if group not in coverage_by_group:
            continue
        coverage_by_group[group].append(float(timing["prearrival_coverage_us"]))

    result: dict[tuple[int, int], dict[str, float]] = {}
    for group, values in coverage_by_group.items():
        if not values:
            raise AcceptanceError(
                f"no Spin Poll forecast samples for Logic {group[0]} "
                f"{'OUT' if group[1] == 0 else 'IN'}"
            )
        result[group] = {
            "prearrival_coverage_pct": 100.0 * sum(value > 0 for value in values) / len(values),
            "spin_poll_active_us_forecast": sum(values),
            "spin_poll_p95_interval_us": percentile(values, 95),
        }
    return result


def timing_control_signature(timings: list[dict[str, float | int | str]]) -> list[tuple[int | str, ...]]:
    fields = ("session", "flow", "dir", "logic", "spin_mode", "previous_forecast")
    return [tuple(row[field] for field in fields) for row in timings]


def timing_spin_signature(timings: list[dict[str, float | int | str]]) -> list[tuple[int | str, ...]]:
    fields = (
        "session", "flow", "dir", "logic", "spin_mode",
        "previous_forecast", "prearrival_coverage_us",
    )
    return [tuple(row[field] for field in fields) for row in timings]


def compare_metrics(off: dict[str, float | int],
                    active: dict[str, float | int]) -> tuple[bool, bool]:
    no_regression = (
        active["mae_us"] <= off["mae_us"] and
        active["p95_abs_error_us"] <= off["p95_abs_error_us"] and
        active["hit_inside_window_pct"] >= off["hit_inside_window_pct"] and
        active["false_arm_proxy_count"] <= off["false_arm_proxy_count"]
    )
    improved = (
        active["mae_us"] < off["mae_us"] or
        active["p95_abs_error_us"] < off["p95_abs_error_us"] or
        active["hit_inside_window_pct"] > off["hit_inside_window_pct"] or
        active["false_arm_proxy_count"] < off["false_arm_proxy_count"]
    )
    return no_regression, improved


def check_l2_timing(rows: list[dict[str, int | str]],
                    timings: list[dict[str, float | int | str]]) -> dict[str, dict[str, float]]:
    result: dict[str, dict[str, float]] = {}
    for direction, label in ((0, "out"), (1, "in")):
        process = [
            float(timing["process_us"])
            for timing in timings
            if int(timing["logic"]) == 2 and int(timing["dir"]) == direction
        ]
        leads = [
            float(row["next_arrival_us"] - row["timestamp_us"])
            for row in rows
            if row["logic"] == 2 and row["dir"] == direction and
            row["next_arrival_us"] > row["timestamp_us"]
        ]
        if not process or not leads:
            raise AcceptanceError(
                f"Logic 2 {label.upper()} p99 timing or prediction-lead samples are missing"
            )
        p99 = percentile(process, 99)
        minimum_lead = min(leads)
        if p99 >= minimum_lead:
            raise AcceptanceError(
                f"Logic 2 {label.upper()} processing p99 {p99:.3f}us is not below "
                f"minimum prediction lead {minimum_lead:.3f}us"
            )
        result[label] = {
            "processing_p99_us": p99,
            "minimum_prediction_lead_us": minimum_lead,
        }
    return result


def path_values(base: pathlib.Path, value: Any, label: str) -> list[pathlib.Path]:
    values = [value] if isinstance(value, str) else value
    if not isinstance(values, list) or not values:
        raise AcceptanceError(f"{label}: expected a path or non-empty path list")
    return [resolve(base, str(item)) for item in values]


def validate_pattern_memory_report(manifest: dict[str, Any],
                                   base: pathlib.Path) -> tuple[dict[str, Any], list[str]]:
    section = manifest.get("pattern_memory")
    if not isinstance(section, dict):
        raise AcceptanceError("manifest must include a pattern_memory replay report section")
    train_values = section.get("train_traces")
    test_values = section.get("test_traces")
    if not isinstance(train_values, list) or not train_values:
        raise AcceptanceError("pattern_memory.train_traces must be a non-empty .bin list")
    if not isinstance(test_values, list) or len(test_values) < 2:
        raise AcceptanceError("Pattern Memory T13 requires at least two held-out .bin sessions")
    train_paths = [resolve(base, str(value)) for value in train_values]
    test_paths = [resolve(base, str(value)) for value in test_values]
    for label, paths in (("pattern_memory train", train_paths),
                         ("pattern_memory test", test_paths)):
        for path in paths:
            if not path.is_file():
                raise AcceptanceError(f"{label} trace not found: {path}")
    train_names = [path.name for path in train_paths]
    test_names = [path.name for path in test_paths]
    if len(set(train_names)) != len(train_names) or len(set(test_names)) != len(test_names):
        raise AcceptanceError("Pattern Memory train/test trace basenames must be unique")
    if set(train_names).intersection(test_names):
        raise AcceptanceError("Pattern Memory train/test session names overlap")
    train_hashes = {path.name: sha256_file(path) for path in train_paths}
    test_hashes = {path.name: sha256_file(path) for path in test_paths}
    if len(set(train_hashes.values())) != len(train_hashes):
        raise AcceptanceError("Pattern Memory train_traces contains duplicate GBPM content")
    if len(set(test_hashes.values())) != len(test_hashes):
        raise AcceptanceError("Pattern Memory test_traces contains duplicate GBPM content")
    if set(train_hashes.values()).intersection(test_hashes.values()):
        raise AcceptanceError("Pattern Memory train/test GBPM session hashes overlap")
    baseline_values = section.get("baseline_sidecars")
    if not isinstance(baseline_values, list) or len(baseline_values) != len(test_paths):
        raise AcceptanceError(
            "pattern_memory.baseline_sidecars must contain exactly one sidecar per held-out test trace"
        )
    baseline_paths = [resolve(base, str(value)) for value in baseline_values]
    for path in baseline_paths:
        if not path.is_file():
            raise AcceptanceError(f"Pattern Memory baseline sidecar not found: {path}")
    baseline_names = [path.name for path in baseline_paths]
    if len(set(baseline_names)) != len(baseline_names):
        raise AcceptanceError("Pattern Memory baseline sidecar basenames must be unique")
    sidecar_sessions = set()
    for name in baseline_names:
        suffix = "-baseline.csv"
        if not name.endswith(suffix):
            raise AcceptanceError(f"Pattern Memory baseline sidecar has invalid name: {name}")
        sidecar_sessions.add(name[:-len(suffix)] + ".bin")
    if sidecar_sessions != set(test_names):
        raise AcceptanceError(
            "Pattern Memory baseline sidecars must map one-to-one to held-out test traces"
        )
    baseline_hashes = {path.name: sha256_file(path) for path in baseline_paths}

    report_path = resolve(base, str(section.get("report", "")))
    if not report_path.is_file():
        raise AcceptanceError(f"Pattern Memory gbmem-replay report not found: {report_path}")
    replay_report = json.loads(report_path.read_text(encoding="utf-8"))
    if replay_report.get("format") != "gbmem-replay-v1":
        raise AcceptanceError("Pattern Memory report format must be gbmem-replay-v1")
    min_samples_value = replay_report.get("min_samples")
    if not isinstance(min_samples_value, int) or isinstance(min_samples_value, bool):
        raise AcceptanceError("Pattern Memory report min_samples must be an integer")
    min_samples = min_samples_value
    if min_samples < 100:
        raise AcceptanceError(
            f"Pattern Memory report min_samples must be at least 100 (got {min_samples})"
        )
    if replay_report.get("training_sessions") != sorted(train_names):
        raise AcceptanceError("Pattern Memory report training session list does not match manifest")
    if replay_report.get("training_session_order") != train_names:
        raise AcceptanceError("Pattern Memory report training session order does not match manifest")
    if replay_report.get("test_sessions") != sorted(test_names):
        raise AcceptanceError("Pattern Memory report test session list does not match manifest")
    if replay_report.get("training_session_sha256") != train_hashes:
        raise AcceptanceError("Pattern Memory report training SHA-256 does not match manifest traces")
    if replay_report.get("test_session_sha256") != test_hashes:
        raise AcceptanceError("Pattern Memory report test SHA-256 does not match manifest traces")
    if replay_report.get("baseline_sidecar_sha256") != baseline_hashes:
        raise AcceptanceError("Pattern Memory report baseline sidecar SHA-256 does not match manifest")

    expected = {
        f"{direction}_logic{logic}"
        for logic in range(4) for direction in ("out", "in")
    }
    aggregate_flags = replay_report.get("promotion_eligible")
    aggregate_results = replay_report.get("results")
    node_flags = replay_report.get("node_promotion_eligible")
    node_results = replay_report.get("node_results")
    if not isinstance(aggregate_flags, dict) or not expected.issubset(aggregate_flags):
        raise AcceptanceError("Pattern Memory report is missing aggregate Logic/direction gates")
    if not isinstance(aggregate_results, dict) or not expected.issubset(aggregate_results):
        raise AcceptanceError("Pattern Memory report is missing aggregate Logic/direction metrics")
    if not isinstance(node_flags, dict) or not node_flags:
        raise AcceptanceError("Pattern Memory report has no prefix-node promotion gates")
    if not isinstance(node_results, dict) or set(node_results) != set(node_flags):
        raise AcceptanceError("Pattern Memory node promotion flags/results are inconsistent")
    if any(not isinstance(stats, dict) for stats in aggregate_results.values()):
        raise AcceptanceError("Pattern Memory aggregate metrics contain a non-object entry")
    if any(not isinstance(stats, dict) for stats in node_results.values()):
        raise AcceptanceError("Pattern Memory prefix-node metrics contain a non-object entry")

    failures: list[str] = []
    if replay_report.get("sessions_disjoint") is not True:
        failures.append("Pattern Memory replay report does not confirm disjoint sessions")

    def validate_stats_values(label: str, stats: dict[str, Any]) -> dict[str, float | int | None]:
        paired_samples = stats.get("paired_samples")
        if (not isinstance(paired_samples, int) or isinstance(paired_samples, bool) or
                paired_samples < 0):
            failures.append(
                f"Pattern Memory {label}: paired_samples must be a non-negative integer"
            )

        values: dict[str, float | int | None] = {}
        for key in (
            "memory_p50_abs_error_us", "baseline_p50_abs_error_us",
            "memory_p95_abs_error_us", "baseline_p95_abs_error_us",
        ):
            value = stats.get(key)
            if (isinstance(value, bool) or not isinstance(value, (int, float)) or
                    not math.isfinite(float(value)) or value < 0):
                failures.append(
                    f"Pattern Memory {label}: {key} must be a finite non-negative number"
                )
                values[key] = None
            else:
                values[key] = float(value)

        for key in (
            "memory_misses", "baseline_misses",
            "memory_false_arms", "baseline_false_arms",
        ):
            value = stats.get(key)
            if not isinstance(value, int) or isinstance(value, bool) or value < 0:
                failures.append(
                    f"Pattern Memory {label}: {key} must be a non-negative integer"
                )
                values[key] = None
            else:
                values[key] = value
        return values

    def check_stats(label: str, stats: dict[str, Any]) -> None:
        paired_samples = stats.get("paired_samples")
        if (not isinstance(paired_samples, int) or isinstance(paired_samples, bool) or
                paired_samples < min_samples):
            failures.append(
                f"Pattern Memory {label}: paired_samples below min_samples "
                f"({paired_samples} < {min_samples})"
            )
        values = validate_stats_values(label, stats)
        if stats.get("promotion_eligible") is not True:
            failures.append(f"Pattern Memory {label}: promotion_eligible is false")
        for memory_key, baseline_key, metric_name in (
            ("memory_p50_abs_error_us", "baseline_p50_abs_error_us", "P50"),
            ("memory_p95_abs_error_us", "baseline_p95_abs_error_us", "P95"),
        ):
            memory_value = values[memory_key]
            baseline_value = values[baseline_key]
            if (memory_value is not None and baseline_value is not None and
                    memory_value >= baseline_value):
                failures.append(
                    f"Pattern Memory {label}: {metric_name} did not improve "
                    f"(memory={memory_value}, baseline={baseline_value})"
                )
        for memory_key, baseline_key, metric_name in (
            ("memory_misses", "baseline_misses", "misses"),
            ("memory_false_arms", "baseline_false_arms", "false arms"),
        ):
            memory_value = values[memory_key]
            baseline_value = values[baseline_key]
            if (memory_value is not None and baseline_value is not None and
                    memory_value > baseline_value):
                failures.append(
                    f"Pattern Memory {label}: {metric_name} regressed "
                    f"(memory={memory_value}, baseline={baseline_value})"
                )

    for key in sorted(expected):
        if aggregate_flags.get(key) is not True:
            failures.append(f"Pattern Memory aggregate gate failed: {key}")
        check_stats(key, aggregate_results[key])
    eligible_nodes = [
        key for key, passed in node_flags.items() if passed is True
    ]
    if not eligible_nodes:
        failures.append("Pattern Memory report has no eligible prefix node to promote")
    for key, passed in node_flags.items():
        stats = node_results[key]
        if passed is True:
            check_stats(key, stats)
        elif passed is False:
            validate_stats_values(key, stats)
            if stats.get("promotion_eligible") is not False:
                failures.append(
                    f"Pattern Memory prefix-node flag/result mismatch: {key}"
                )
        else:
            failures.append(f"Pattern Memory prefix-node gate is not Boolean: {key}")

    summary = {
        "report": str(report_path),
        "training_sessions": train_names,
        "test_sessions": test_names,
        "baseline_sidecar_sha256": baseline_hashes,
        "min_samples": min_samples,
        "aggregate_promotion_eligible": aggregate_flags,
        "aggregate_results": aggregate_results,
        "node_promotion_eligible": node_flags,
        "node_results": node_results,
        "eligible_prefix_node_count": len(eligible_nodes),
        "unpromoted_prefix_node_count": len(node_flags) - len(eligible_nodes),
        "passed": not failures,
    }
    return summary, failures


def run_acceptance(manifest_path: pathlib.Path) -> dict[str, Any]:
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    base = manifest_path.resolve().parent
    train, test, test_packet_identities = load_traces(manifest, base)
    pattern_memory_summary, pattern_memory_failures = validate_pattern_memory_report(
        manifest, base
    )
    runs = manifest.get("techniques")
    if not isinstance(runs, dict) or not runs:
        raise AcceptanceError("manifest must contain a non-empty techniques object")
    missing_techniques = set(TECHNIQUE_LOGICS).difference(runs)
    unknown_techniques = set(runs).difference(TECHNIQUE_LOGICS)
    if missing_techniques or unknown_techniques:
        raise AcceptanceError(
            "manifest technique coverage mismatch; "
            f"missing={sorted(missing_techniques)}, unknown={sorted(unknown_techniques)}"
        )
    report: dict[str, Any] = {
        "train_sessions": len(train),
        "held_out_test_sessions": len(test),
        "train_trace_sha256": {str(path): sha256_file(path) for path in train},
        "test_trace_sha256": {str(path): sha256_file(path) for path in test},
        "pattern_memory": pattern_memory_summary,
        "techniques": {},
        "failures": list(pattern_memory_failures),
        "passed": False,
    }
    failures: list[str] = report["failures"]
    for technique, modes in runs.items():
        if not isinstance(modes, dict) or not all(mode in modes for mode in ("off", "shadow", "active")):
            raise AcceptanceError(f"{technique}: requires off, shadow, and active run entries")
        loaded: dict[str, list[dict[str, int | str]]] = {}
        replay_parts: dict[str, list[list[dict[str, int | str]]]] = {}
        for mode in ("off", "shadow", "active"):
            entry = modes[mode]
            if not isinstance(entry, dict) or "csv" not in entry:
                raise AcceptanceError(f"{technique}/{mode}: missing csv path")
            csv_paths = path_values(base, entry["csv"], f"{technique}/{mode}/csv")
            parts = [load_replay(csv_path) for csv_path in csv_paths]
            for csv_path, part in zip(csv_paths, parts):
                validate_sessions(part, len(test), csv_path)
            replay_parts[mode] = parts
            loaded[mode] = [row for part in parts for row in part]
            validate_full_logic_matrix(loaded[mode], test_packet_identities, csv_paths[0])

        off, shadow, active = loaded["off"], loaded["shadow"], loaded["active"]
        signatures = {
            mode: [row_signature(row) for row in loaded[mode]]
            for mode in ("off", "shadow", "active")
        }
        off_shadow_identical = signatures["off"] == signatures["shadow"]
        if not off_shadow_identical:
            failures.append(
                f"{technique}: Off and Shadow production replay rows are not bit-identical"
            )
        # Active may change only predictions/deadlines; packet identity,
        # actual interval, and configured window must remain invariant.
        stable_fields = ("session", "flow", "dir", "logic", "pos_in_burst",
                         "timestamp_us", "actual_interval_us")
        if technique not in WINDOW_TECHNIQUES:
            stable_fields += ("window_us",)
        def stable_signature(row: dict[str, int | str]) -> tuple[int | str, ...]:
            return tuple(row[field] for field in stable_fields)
        active_input_stable = (
            [stable_signature(row) for row in off] ==
            [stable_signature(row) for row in active]
        )
        if not active_input_stable:
            failures.append(
                f"{technique}: Active replay changed input packet identity, actual interval, or window"
            )

        if technique in WINDOW_TECHNIQUES:
            if any(
                off_row["next_arrival_us"] != active_row["next_arrival_us"] or
                off_row["eligible_deadline_us"] != active_row["eligible_deadline_us"]
                for off_row, active_row in zip(off, active)
            ):
                failures.append(
                    f"{technique}: Active changed the forecast/deadline; N2 may adjust Window only"
                )
        if technique in SPIN_TECHNIQUES and technique not in DEADLINE_TECHNIQUES:
            if any(
                off_row["next_arrival_us"] != active_row["next_arrival_us"] or
                off_row["eligible_deadline_us"] != active_row["eligible_deadline_us"] or
                off_row["window_us"] != active_row["window_us"]
                for off_row, active_row in zip(off, active)
            ):
                failures.append(
                    f"{technique}: Active changed forecast/deadline/window; N3 is Spin-End only"
                )
        if technique in DEADLINE_TECHNIQUES:
            if any(
                off_row["next_arrival_us"] != active_row["next_arrival_us"] or
                off_row["window_us"] != active_row["window_us"]
                for off_row, active_row in zip(off, active)
            ):
                failures.append(
                    f"{technique}: Active changed forecast/window; SoftBlend may change Deadline only"
                )

        applicable_logics = set(TECHNIQUE_LOGICS[str(technique)])
        expected_groups = {
            (logic, direction)
            for logic in applicable_logics for direction in (0, 1)
        }
        if technique in WINDOW_TECHNIQUES:
            mode_effect = any(
                off_row["logic"] in applicable_logics and
                off_row["window_us"] != active_row["window_us"]
                for off_row, active_row in zip(off, active)
            )
            if not mode_effect:
                failures.append(f"{technique}: Active did not change Window on an applicable Logic")
        elif technique in DEADLINE_TECHNIQUES:
            mode_effect = any(
                off_row["logic"] in applicable_logics and
                off_row["eligible_deadline_us"] != active_row["eligible_deadline_us"]
                for off_row, active_row in zip(off, active)
            )
            if not mode_effect:
                failures.append(f"{technique}: Active did not change Deadline on an applicable Logic")
        elif technique not in SPIN_TECHNIQUES:
            mode_effect = any(
                off_row["logic"] in applicable_logics and
                off_row["next_arrival_us"] != active_row["next_arrival_us"]
                for off_row, active_row in zip(off, active)
            )
            if not mode_effect:
                failures.append(f"{technique}: Active did not change its forecast on an applicable Logic")
        if active_input_stable:
            for off_row, active_row in zip(off, active):
                if off_row["logic"] not in applicable_logics and (
                    off_row["next_arrival_us"] != active_row["next_arrival_us"] or
                    off_row["eligible_deadline_us"] != active_row["eligible_deadline_us"] or
                    off_row["window_us"] != active_row["window_us"]
                ):
                    failures.append(
                        f"{technique}: Active changed non-applicable Logic {off_row['logic']} "
                        f"{'OUT' if off_row['dir'] == 0 else 'IN'} output"
                    )
        off_metrics = metrics(off, expected_groups)
        active_metrics = metrics(active, expected_groups)
        group_report: dict[str, Any] = {}
        any_improvement = False
        for logic, direction in sorted(expected_groups):
            baseline = off_metrics[(logic, direction)]
            candidate = active_metrics[(logic, direction)]
            no_regression, improved = compare_metrics(baseline, candidate)
            if not no_regression:
                failures.append(
                    f"{technique}: Active regressed Logic {logic} "
                    f"{'OUT' if direction == 0 else 'IN'}: off={baseline}, active={candidate}"
                )
            any_improvement = any_improvement or improved
            group_report[f"logic{logic}_{'out' if direction == 0 else 'in'}"] = {
                "off": baseline,
                "active": candidate,
                "no_regression": no_regression,
                "improved": improved,
            }
        timings_by_mode: dict[str, list[dict[str, float | int | str]]] = {}
        for mode in ("off", "shadow", "active"):
            entry = modes[mode]
            try:
                if "timings" not in entry:
                    raise AcceptanceError(f"{technique}/{mode}: missing production timing CSV")
                timing_paths = path_values(base, entry["timings"],
                                           f"{technique}/{mode}/timings")
                if len(timing_paths) == 1:
                    timings_by_mode[mode] = load_timings(
                        timing_paths[0], loaded[mode]
                    )
                elif len(timing_paths) == len(replay_parts[mode]):
                    combined: list[dict[str, float | int | str]] = []
                    for timing_path, replay_part in zip(
                        timing_paths, replay_parts[mode]
                    ):
                        combined.extend(load_timings(timing_path, replay_part))
                    timings_by_mode[mode] = combined
                elif len(replay_parts[mode]) == 1 and len(timing_paths) == 4:
                    combined = []
                    for logic, timing_path in enumerate(timing_paths):
                        replay_part = [
                            row for row in loaded[mode] if row["logic"] == logic
                        ]
                        combined.extend(load_timings(timing_path, replay_part))
                    timings_by_mode[mode] = combined
                else:
                    raise AcceptanceError(
                        f"{technique}/{mode}: timing CSV count must be one combined file "
                        "or match the replay CSV count"
                    )
            except AcceptanceError as error:
                timings_by_mode[mode] = []
                failures.append(str(error))

        off_shadow_spin_identical = False
        if timings_by_mode["off"] and timings_by_mode["shadow"]:
            off_shadow_spin_identical = (
                timing_spin_signature(timings_by_mode["off"]) ==
                timing_spin_signature(timings_by_mode["shadow"])
            )
            if not off_shadow_spin_identical:
                failures.append(
                    f"{technique}: Off and Shadow Spin Poll behavior is not identical"
                )
        if timings_by_mode["off"] and timings_by_mode["active"]:
            if timing_control_signature(timings_by_mode["off"]) != timing_control_signature(
                timings_by_mode["active"]
            ):
                failures.append(
                    f"{technique}: Active changed Spin mode or forecast availability"
                )

        if timings_by_mode["off"] and timings_by_mode["active"]:
            for off_timing, active_timing in zip(
                timings_by_mode["off"], timings_by_mode["active"]
            ):
                if int(off_timing["logic"]) not in applicable_logics and (
                    off_timing["prearrival_coverage_us"] !=
                    active_timing["prearrival_coverage_us"]
                ):
                    failures.append(
                        f"{technique}: Active changed non-applicable Logic "
                        f"{off_timing['logic']} "
                        f"{'OUT' if off_timing['dir'] == 0 else 'IN'} Spin Poll coverage"
                    )

        spin_group_report: dict[str, Any] = {}
        spin_improvement = False
        try:
            off_spin = spin_metrics(timings_by_mode["off"])
            active_spin = spin_metrics(timings_by_mode["active"])
            for logic, direction in sorted(ALL_GROUPS):
                baseline = off_spin[(logic, direction)]
                candidate = active_spin[(logic, direction)]
                no_regression = (
                    candidate["prearrival_coverage_pct"] >= baseline["prearrival_coverage_pct"] and
                    candidate["spin_poll_active_us_forecast"] <= baseline["spin_poll_active_us_forecast"] and
                    candidate["spin_poll_p95_interval_us"] <= baseline["spin_poll_p95_interval_us"]
                )
                improved = (
                    candidate["spin_poll_active_us_forecast"] < baseline["spin_poll_active_us_forecast"] or
                    candidate["spin_poll_p95_interval_us"] < baseline["spin_poll_p95_interval_us"]
                )
                if not no_regression:
                    failures.append(
                        f"{technique}: Spin Poll regressed Logic {logic} "
                        f"{'OUT' if direction == 0 else 'IN'}: off={baseline}, active={candidate}"
                    )
                if technique in SPIN_TECHNIQUES:
                    spin_improvement = spin_improvement or improved
                spin_group_report[f"logic{logic}_{'out' if direction == 0 else 'in'}"] = {
                    "off": baseline,
                    "active": candidate,
                    "no_regression": no_regression,
                    "improved": improved,
                }
        except (AcceptanceError, KeyError) as error:
            failures.append(f"{technique}: Spin Poll metrics unavailable: {error}")

        if technique in SPIN_TECHNIQUES:
            strict_improvement = spin_improvement
            if not strict_improvement:
                failures.append(
                    f"{technique}: Active did not improve Spin Poll active time or p95"
                )
        elif technique == "PatternMemory":
            strict_improvement = bool(pattern_memory_summary["passed"])
        else:
            strict_improvement = any_improvement
            if not strict_improvement:
                failures.append(
                    f"{technique}: Active did not improve any Logic/direction prediction metric"
                )

        l2: dict[str, Any]
        try:
            if not timings_by_mode["active"]:
                raise AcceptanceError(f"{technique}/active: production timing CSV unavailable")
            l2 = check_l2_timing(active, timings_by_mode["active"])
        except AcceptanceError as error:
            l2 = {"error": str(error)}
            failures.append(str(error))
        report["techniques"][str(technique)] = {
            "off_shadow_bit_identical": off_shadow_identical,
            "off_shadow_spin_identical": off_shadow_spin_identical,
            "active_input_stable": active_input_stable,
            "groups": group_report,
            "spin_groups": spin_group_report,
            "logic2_timing": l2,
            "strict_improvement": strict_improvement,
        }
    report["passed"] = not failures
    return report


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", required=True, type=pathlib.Path)
    parser.add_argument("--json-out", type=pathlib.Path)
    args = parser.parse_args()
    try:
        report = run_acceptance(args.manifest)
        rendered = json.dumps(report, indent=2, sort_keys=True)
        print(rendered)
        if args.json_out:
            output = resolve(pathlib.Path.cwd(), str(args.json_out))
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text(rendered + "\n", encoding="utf-8")
        return 0 if report["passed"] else 1
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"FAIL: {error}")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
