#!/usr/bin/env python3
"""Summarize deterministic production GameBubble replay CSV and wall-clock timings."""
from __future__ import annotations

import argparse
import csv
import json
import math
import pathlib
from collections import defaultdict


def percentile(values: list[float], pct: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    rank = max(1, math.ceil((pct / 100.0) * len(ordered)))
    return ordered[min(rank - 1, len(ordered) - 1)]


def read_rows(path: pathlib.Path) -> list[dict[str, int]]:
    with path.open("r", newline="", encoding="utf-8") as stream:
        reader = csv.DictReader(stream)
        required = {
            "session", "flow", "dir", "logic", "pos_in_burst", "timestamp_us",
            "actual_interval_us", "next_arrival_us", "eligible_deadline_us", "window_us",
        }
        missing = required.difference(reader.fieldnames or [])
        if missing:
            raise ValueError(f"{path}: missing CSV fields: {', '.join(sorted(missing))}")
        return [
            {
                "session": int(row["session"]),
                "flow": int(row["flow"]),
                "dir": 0 if row["dir"] == "OUT" else 1,
                "logic": int(row["logic"]),
                "pos_in_burst": int(row["pos_in_burst"]),
                "timestamp_us": int(row["timestamp_us"]),
                "actual_interval_us": int(row["actual_interval_us"]),
                "next_arrival_us": int(row["next_arrival_us"]),
                "eligible_deadline_us": int(row["eligible_deadline_us"]),
                "window_us": int(row["window_us"]),
            }
            for row in reader
        ]


def read_timing_rows(path: pathlib.Path | None) -> list[dict[str, object]]:
    if path is None:
        return []
    with path.open("r", newline="", encoding="utf-8") as stream:
        reader = csv.DictReader(stream)
        if "process_us" not in (reader.fieldnames or []):
            raise ValueError(f"{path}: missing process_us")
        return [dict(row) for row in reader]


def read_processing_times(path: pathlib.Path | None) -> list[float]:
    return [float(row["process_us"]) for row in read_timing_rows(path)]


def summarize_spin_metrics(timing_rows: list[dict[str, object]]) -> dict[str, object]:
    fields = {"dir", "spin_mode", "previous_forecast", "prearrival_coverage_us"}
    if not timing_rows or not fields.issubset(timing_rows[0]):
        return {"spin_metrics_available": False}
    result: dict[str, object] = {"spin_metrics_available": True}
    modes = sorted({int(row["spin_mode"] or 0) for row in timing_rows})
    result["spin_mode_values"] = modes
    for direction, suffix in (("OUT", "out"), ("IN", "in")):
        direction_rows = [row for row in timing_rows if row.get("dir") == direction]
        coverage = [int(row["prearrival_coverage_us"] or 0)
                    for row in direction_rows]
        forecast_rows = [row for row in direction_rows
                         if int(row["previous_forecast"] or 0) != 0]
        forecast_coverage = [int(row["prearrival_coverage_us"] or 0)
                             for row in forecast_rows]
        covered = sum(value > 0 for value in forecast_coverage)
        result[f"prearrival_packets_{suffix}"] = len(direction_rows)
        result[f"forecast_intervals_{suffix}"] = len(forecast_rows)
        result[f"forecast_covered_packets_{suffix}"] = covered
        result[f"prearrival_coverage_pct_{suffix}"] = (
            100.0 * covered / len(forecast_rows) if forecast_rows else 0.0
        )
        result[f"spin_poll_active_us_{suffix}"] = sum(coverage)
        result[f"spin_poll_active_us_forecast_{suffix}"] = sum(forecast_coverage)
        result[f"spin_poll_p50_interval_us_{suffix}"] = percentile(
            forecast_coverage, 50)
        result[f"spin_poll_p95_interval_us_{suffix}"] = percentile(
            forecast_coverage, 95)
        result[f"spin_poll_max_interval_us_{suffix}"] = (
            max(forecast_coverage) if forecast_coverage else 0
        )
    return result


def summarize(csv_path: pathlib.Path, timing_path: pathlib.Path | None,
              require_deadlines: bool, require_spin_metrics: bool = False) -> dict[str, object]:
    rows = read_rows(csv_path)
    if not rows:
        raise ValueError(f"{csv_path}: replay emitted no rows")

    groups: dict[tuple[int, int, int], list[dict[str, int]]] = defaultdict(list)
    forecasts_by_direction = [0, 0]
    deadlines_by_direction = [0, 0]
    for row in rows:
        groups[(row["session"], row["flow"], row["dir"])].append(row)
        direction = row["dir"]
        if row["next_arrival_us"] != 0:
            forecasts_by_direction[direction] += 1
        if row["eligible_deadline_us"] != 0:
            deadlines_by_direction[direction] += 1

    errors: list[float] = []
    hits = 0
    evaluated = 0
    false_arms = 0
    estimated_spin_us = 0
    for group_rows in groups.values():
        group_rows.sort(key=lambda item: item["timestamp_us"])
        for previous, current in zip(group_rows, group_rows[1:]):
            if previous["next_arrival_us"] == 0:
                continue
            actual_interval = current["timestamp_us"] - previous["timestamp_us"]
            predicted_interval = previous["next_arrival_us"] - previous["timestamp_us"]
            if actual_interval <= 0 or predicted_interval <= 0:
                continue
            error = abs(actual_interval - predicted_interval)
            errors.append(float(error))
            evaluated += 1
            window = max(0, previous["window_us"])
            if error <= window:
                hits += 1
            eligible = previous["eligible_deadline_us"]
            if eligible:
                if current["timestamp_us"] > eligible + window:
                    false_arms += 1
                estimated_spin_us += max(
                    0,
                    min(window, previous["next_arrival_us"] - eligible),
                )

    if require_deadlines and (
        forecasts_by_direction[0] == 0 or forecasts_by_direction[1] == 0 or
        deadlines_by_direction[0] == 0 or deadlines_by_direction[1] == 0
    ):
        raise ValueError(
            "production replay produced no usable forecast/deadline for a direction: "
            f"forecasts OUT/IN={forecasts_by_direction}, "
            f"deadlines OUT/IN={deadlines_by_direction}"
        )
    if require_deadlines and not evaluated:
        raise ValueError("production replay emitted no scored next-arrival forecasts")

    timing_rows = read_timing_rows(timing_path)
    processing = [float(row["process_us"]) for row in timing_rows]
    spin_metrics = summarize_spin_metrics(timing_rows)
    if require_spin_metrics and not spin_metrics.get("spin_metrics_available", False):
        raise ValueError("timing CSV is missing production Spin Poll metrics")
    result: dict[str, object] = {
        "rows": len(rows),
        "sessions": len({row["session"] for row in rows}),
        "flows": len({(row["session"], row["flow"]) for row in rows}),
        "forecasts_out": forecasts_by_direction[0],
        "forecasts_in": forecasts_by_direction[1],
        "deadlines_out": deadlines_by_direction[0],
        "deadlines_in": deadlines_by_direction[1],
        "mae_us": (sum(errors) / len(errors)) if errors else 0.0,
        "p50_abs_error_us": percentile(errors, 50),
        "p95_abs_error_us": percentile(errors, 95),
        "p99_abs_error_us": percentile(errors, 99),
        "hit_inside_window_pct": (100.0 * hits / evaluated) if evaluated else 0.0,
        "false_arm_proxy_count": false_arms,
        "estimated_spin_time_us": estimated_spin_us,
        "processing_p99_us": percentile(processing, 99),
    }
    result.update(spin_metrics)
    print(
        "REPLAY rows={rows} sessions={sessions} flows={flows} "
        "MAE_us={mae_us:.2f} p50={p50_abs_error_us:.2f} "
        "p95={p95_abs_error_us:.2f} p99={p99_abs_error_us:.2f} "
        "hit_in_window={hit_inside_window_pct:.2f}% false_arm_proxy={false_arm_proxy_count} "
        "estimated_spin_us={estimated_spin_time_us} processing_p99_us={processing_p99_us:.2f} "
        "deadlines_OUT/IN={deadlines_out}/{deadlines_in} "
        "spin_mode={spin_mode_values} prearrival_coverage_OUT/IN={prearrival_coverage_pct_out:.2f}/{prearrival_coverage_pct_in:.2f}% "
        "spin_poll_active_us_OUT/IN={spin_poll_active_us_out}/{spin_poll_active_us_in}".format(
            **result,
            spin_mode_values=result.get("spin_mode_values", []),
            prearrival_coverage_pct_out=result.get("prearrival_coverage_pct_out", 0.0),
            prearrival_coverage_pct_in=result.get("prearrival_coverage_pct_in", 0.0),
            spin_poll_active_us_out=result.get("spin_poll_active_us_out", 0),
            spin_poll_active_us_in=result.get("spin_poll_active_us_in", 0),
        )
    )
    return result


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--csv", required=True, type=pathlib.Path)
    parser.add_argument("--timings", type=pathlib.Path)
    parser.add_argument("--json-out", type=pathlib.Path)
    parser.add_argument("--require-deadlines", action="store_true")
    parser.add_argument("--require-spin-metrics", action="store_true")
    args = parser.parse_args()
    try:
        result = summarize(args.csv, args.timings, args.require_deadlines,
                           args.require_spin_metrics)
        if args.json_out:
            args.json_out.parent.mkdir(parents=True, exist_ok=True)
            args.json_out.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        return 0
    except (OSError, ValueError, KeyError) as error:
        print(f"FAIL: {error}")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
