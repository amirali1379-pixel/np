#!/usr/bin/env python3
"""Session-separated offline replay and promotion gate for GameBubble memory.

Baseline predictions must be exported from the real production Logic 0/1/2/3
path. This tool deliberately does not substitute a synthetic predictor for
those baselines.
"""
from __future__ import annotations

import argparse
import csv
import json
import math
from collections import defaultdict
from pathlib import Path

try:
    from .gbmem_format import build_database, iter_trace, predict_rows
except ImportError:  # direct script execution
    from gbmem_format import build_database, iter_trace, predict_rows


def _direction(value: str) -> int:
    value = value.strip().lower()
    if value in ("out", "tx", "0"):
        return 0
    if value in ("in", "rx", "1"):
        return 1
    raise ValueError(f"invalid direction: {value}")


def _flow_id(value: str) -> int:
    value = str(value).strip().lower()
    return int(value, 16)


def _quantile(values: list[int], q: float):
    if not values:
        return None
    ordered = sorted(values)
    return ordered[max(0, math.ceil(q * len(ordered)) - 1)]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--train", nargs="+", type=Path, required=True)
    parser.add_argument("--test", nargs="+", type=Path, required=True)
    parser.add_argument("--baseline-csv", type=Path, nargs="+", required=True,
                        help="real per-packet production forecast CSV")
    parser.add_argument("--report", type=Path, required=True)
    parser.add_argument("--gap-split-us", type=int, default=200_000)
    parser.add_argument("--min-samples", type=int, default=100)
    parser.add_argument("--tolerance-us", type=int, default=1_000)
    args = parser.parse_args()

    train = [p.resolve() for p in args.train]
    test = [p.resolve() for p in args.test]
    train_ids = {p.name for p in train}
    test_ids = {p.name for p in test}
    if len(train_ids) != len(train) or len(test_ids) != len(test):
        parser.error("trace basenames must be unique within train and test sessions")
    if train_ids & test_ids:
        parser.error("training and test sessions must be disjoint")
    db = build_database(train, gap_split_us=args.gap_split_us)

    baseline = {}
    baseline_sessions = set()
    for baseline_path in args.baseline_csv:
        suffix = "-baseline.csv"
        if not baseline_path.name.endswith(suffix):
            parser.error(f"{baseline_path}: expected a *-baseline.csv sidecar")
        sidecar_session = baseline_path.name[:-len(suffix)] + ".bin"
        if sidecar_session not in test_ids:
            parser.error(f"{baseline_path}: sidecar session is not in --test")
        rows_in_file = 0
        footer_seen = False
        with baseline_path.open(newline="", encoding="utf-8") as stream:
            reader = csv.DictReader(stream)
            required = {"session_id", "flow_id", "direction", "logic",
                        "timestamp_us", "baseline_deadline_us"}
            if not required.issubset(reader.fieldnames or set()):
                parser.error(f"{baseline_path}: baseline CSV header is invalid")
            for row in reader:
                session = (row.get("session_id") or "").strip()
                if session.startswith("#GBPM_BASELINE_FOOTER"):
                    written = int(row.get("flow_id") or 0)
                    dropped = int(row.get("direction") or 0)
                    if written != rows_in_file or dropped != 0:
                        parser.error(f"{baseline_path}: incomplete baseline sidecar (written={written}, rows={rows_in_file}, dropped={dropped})")
                    footer_seen = True
                    continue
                if session != sidecar_session:
                    parser.error(f"{baseline_path}: row session_id does not match sidecar filename")
                logic = int(row["logic"])
                if logic not in range(4):
                    continue
                key = (session, _flow_id(row["flow_id"]),
                       _direction(row["direction"]), logic, int(row["timestamp_us"]))
                raw_deadline = (row.get("baseline_deadline_us") or "").strip()
                baseline[key] = int(raw_deadline) if raw_deadline else None
                rows_in_file += 1
        if not footer_seen:
            parser.error(f"{baseline_path}: baseline sidecar has no completion footer")
        baseline_sessions.add(sidecar_session)
    if baseline_sessions != test_ids:
        missing = sorted(test_ids - baseline_sessions)
        parser.error("missing baseline sidecars for test sessions: " + ", ".join(missing))

    accum = {
        (logic, direction): {
            "memory_errors": [], "baseline_errors": [], "paired_memory_errors": [], "paired_baseline_errors": [],
            "memory_misses": 0, "baseline_misses": 0,
            "memory_false_arms": 0, "baseline_false_arms": 0,
            "compared": 0, "memory_predictions": 0, "baseline_predictions": 0,
        }
        for logic in range(4) for direction in range(2)
    }
    for path in test:
        rows = list(iter_trace(path))
        rows.sort(key=lambda r: (r["timestamp_us"], r["direction"], r["flow_id"]))
        by_flow = defaultdict(list)
        for row in rows:
            by_flow[(row["flow_id"], row["direction"], row["protocol"])].append(row)
        actual_next = {}
        for (_flow, flow_direction, _protocol), group in by_flow.items():
            group.sort(key=lambda r: r["timestamp_us"])
            for i, row in enumerate(group):
                nxt = group[i + 1]["timestamp_us"] if i + 1 < len(group) else None
                if nxt is not None and (nxt <= row["timestamp_us"] or
                                        nxt - row["timestamp_us"] > db.gap_split_us):
                    nxt = None
                actual_next[(row["session_id"], row["flow_id"], row["direction"],
                             row["protocol"], row["timestamp_us"])] = nxt

        predicted = list(predict_rows(db, rows))
        for row in predicted:
            d = row["direction"]
            next_ts = actual_next.get((row["session_id"], row["flow_id"], d,
                                       row["protocol"], row["timestamp_us"]))
            mem_deadline = row["memory_deadline_us"]
            for logic in range(4):
                key = (row["session_id"], row["flow_id"], d, logic, row["timestamp_us"])
                if key not in baseline:
                    continue
                base_deadline = baseline[key]
                stats = accum[(logic, d)]
                stats["compared"] += 1
                if mem_deadline is not None:
                    stats["memory_predictions"] += 1
                if base_deadline is not None:
                    stats["baseline_predictions"] += 1
                if next_ts is None:
                    if mem_deadline is not None:
                        stats["memory_false_arms"] += 1
                    if base_deadline is not None:
                        stats["baseline_false_arms"] += 1
                    continue
                mem_error = None
                base_error = None
                if mem_deadline is not None:
                    mem_error = abs(mem_deadline - next_ts)
                    stats["memory_errors"].append(mem_error)
                if base_deadline is not None:
                    base_error = abs(base_deadline - next_ts)
                    stats["baseline_errors"].append(base_error)
                if mem_error is not None and base_error is not None:
                    stats["paired_memory_errors"].append(mem_error)
                    stats["paired_baseline_errors"].append(base_error)
                    stats["memory_misses"] += int(mem_error > args.tolerance_us)
                    stats["baseline_misses"] += int(base_error > args.tolerance_us)

    report = {
        "format": "gbmem-replay-v1",
        "training_sessions": sorted(train_ids),
        "test_sessions": sorted(test_ids),
        "sessions_disjoint": not bool(train_ids & test_ids),
        "tolerance_us": args.tolerance_us,
        "min_samples": args.min_samples,
        "promotion_eligible": {},
        "results": {},
        "promotion_policy": "memory p50 and p95 absolute error must both improve; misses and false arms must not increase; minimum paired samples required",
    }
    for (logic, direction), s in accum.items():
        key = f"{'out' if direction == 0 else 'in'}_logic{logic}"
        paired = len(s["paired_memory_errors"])
        mem_p50 = _quantile(s["paired_memory_errors"], .50)
        mem_p95 = _quantile(s["paired_memory_errors"], .95)
        base_p50 = _quantile(s["paired_baseline_errors"], .50)
        base_p95 = _quantile(s["paired_baseline_errors"], .95)
        passed = (
            paired >= args.min_samples and
            mem_p50 is not None and base_p50 is not None and
            mem_p95 is not None and base_p95 is not None and
            mem_p50 < base_p50 and mem_p95 < base_p95 and
            s["memory_misses"] <= s["baseline_misses"] and
            s["memory_false_arms"] <= s["baseline_false_arms"]
        )
        report["promotion_eligible"][key] = bool(passed)
        report["results"][key] = {
            "paired_samples": paired,
            "memory_p50_abs_error_us": mem_p50,
            "baseline_p50_abs_error_us": base_p50,
            "memory_p95_abs_error_us": mem_p95,
            "baseline_p95_abs_error_us": base_p95,
            "memory_misses": s["memory_misses"],
            "baseline_misses": s["baseline_misses"],
            "memory_false_arms": s["memory_false_arms"],
            "baseline_false_arms": s["baseline_false_arms"],
            "memory_predictions": s["memory_predictions"],
            "baseline_predictions": s["baseline_predictions"],
            "promotion_eligible": bool(passed),
        }

    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
