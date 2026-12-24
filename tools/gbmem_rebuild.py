#!/usr/bin/env python3
"""Build a bounded GBPM Prefix Trie from independent GBTR capture sessions."""
from __future__ import annotations

import argparse
import json
from pathlib import Path

try:
    from .gbmem_format import FLAG_DIRECTION_IN, GBPM_RAW_RECORD, build_database, load_database, save_database, set_active_masks
except ImportError:  # direct script execution
    from gbmem_format import FLAG_DIRECTION_IN, GBPM_RAW_RECORD, build_database, load_database, save_database, set_active_masks


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("traces", nargs="+", type=Path, help="training GBTR trace files")
    parser.add_argument("-o", "--output", type=Path, required=True, help="output .gbpm database")
    parser.add_argument("--gap-split-us", type=int, default=200_000)
    parser.add_argument("--min-bursts", type=int, default=5)
    parser.add_argument("--min-sessions", type=int, default=2)
    parser.add_argument("--max-cv-permille", type=int, default=500)
    parser.add_argument("--promotion-report", type=Path,
                        help="replay JSON report; only individually passing prefix nodes get Active flags")
    args = parser.parse_args()

    traces = [p.resolve() for p in args.traces]
    if len({p.name for p in traces}) != len(traces):
        parser.error("trace basenames must be unique so session identities remain unambiguous")
    db = build_database(traces, args.gap_split_us, args.min_bursts,
                        args.min_sessions, args.max_cv_permille)
    if args.promotion_report:
        report = json.loads(args.promotion_report.read_text(encoding="utf-8"))
        set_active_masks(db, report)
    save_database(db, args.output)
    checked = load_database(args.output)
    eligible = sum(bool(n.flags & 1) for n in checked.nodes[1:])
    active = {f"{d}_logic{logic}": sum(
        bool(n.flags & (1 << (8 + logic))) and
        bool(n.flags & FLAG_DIRECTION_IN) == (d == "in")
        for n in checked.nodes[1:]
    ) for d in ("out", "in") for logic in range(4)}
    print(json.dumps({
        "database": str(args.output),
        "training_sessions": len(traces),
        "nodes": len(checked.nodes) - 1,
        "raw_sample_count": len(checked.raw_records),
        "raw_sample_bytes": len(checked.raw_records) * GBPM_RAW_RECORD.size,
        "eligible_nodes": eligible,
        "active_nodes_by_direction_logic": active,
        "gap_split_us": checked.gap_split_us,
        "min_bursts": checked.min_bursts,
        "min_sessions": checked.min_sessions,
        "training_session_count": checked.training_session_count,
        "max_cv_permille": checked.max_cv_permille,
        "active_flags_require_promotion_report": True,
    }, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
