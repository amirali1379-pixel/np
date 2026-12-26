#!/usr/bin/env python3
"""Build a bounded GBPM Prefix Trie from independent GBTR capture sessions."""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import tempfile
import warnings
from collections import defaultdict
from pathlib import Path

try:
    from .gbmem_format import (FLAG_DIRECTION_IN, GBPM_RAW_RECORD, GBTR_HEADER, GBTR_RECORD, GBTR_FOOTER, GBTR_MAGIC, GBTR_FOOTER_MAGIC, build_database, iter_trace, trace_drop_stats, load_database, merge_databases, save_database, set_active_masks, _backup_legacy_database)
except ImportError:  # direct script execution
    from gbmem_format import (FLAG_DIRECTION_IN, GBPM_RAW_RECORD, GBTR_HEADER, GBTR_RECORD, GBTR_FOOTER, GBTR_MAGIC, GBTR_FOOTER_MAGIC, build_database, iter_trace, trace_drop_stats, load_database, merge_databases, save_database, set_active_masks, _backup_legacy_database)


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def _filter_trainable_traces(traces, require_complete):
    """Validate each capture independently so one bad old trace cannot poison every rebuild."""
    accepted = []
    recovered = []
    rejected = []
    for trace_path in traces:
        try:
            with warnings.catch_warnings(record=True) as trace_warnings:
                warnings.simplefilter("always")
                for _ in iter_trace(trace_path):
                    pass
            drop_stats = trace_drop_stats(trace_path)
        except (OSError, ValueError) as exc:
            rejected.append((trace_path.name, str(exc)))
            continue
        if trace_warnings:
            recovered.append(trace_path.name)
            if require_complete:
                rejected.append((trace_path.name, "incomplete trace footer"))
                continue
        if drop_stats is not None:
            complete_records, dropped_records = drop_stats
            total_records = complete_records + dropped_records
            if dropped_records and dropped_records * 100 > total_records:
                drop_pct = dropped_records * 100.0 / total_records
                rejected.append((
                    trace_path.name,
                    f"reported drop rate {drop_pct:.3f}% exceeds 1.000% "
                    f"({dropped_records}/{total_records} records)",
                ))
                continue
        accepted.append(trace_path)
    return accepted, recovered, rejected


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("traces", nargs="*", type=Path, help="training GBTR trace files")
    parser.add_argument("--merge-database", type=Path,
                        help="merge this prior GBPM's exact sufficient statistics with the new traces")
    parser.add_argument("--from-database", type=Path,
                        help="rebuild from legacy GBPM files that still contain raw samples")
    parser.add_argument("-o", "--output", type=Path, required=True, help="output .gbpm database")
    parser.add_argument("--gap-split-us", type=int)
    parser.add_argument("--min-bursts", type=int)
    parser.add_argument("--min-sessions", type=int)
    parser.add_argument("--max-cv-permille", type=int)
    parser.add_argument("--decay-permille", type=int, default=900,
                        help="retained fraction of prior node statistics, 0..1000 (default 900)")
    parser.add_argument("--promotion-report", type=Path,
                        help="Replay JSON report; only individually passing prefix nodes get Active flags")
    parser.add_argument("--require-eligible", action="store_true",
                        help="refuse to write/replace the output unless at least one node passes eligibility")
    parser.add_argument("--require-complete-traces", action="store_true",
                        help="reject traces without a clean footer; never train from recovered/incomplete sessions")
    parser.add_argument("--require-training-data", action="store_true",
                        help="refuse to publish a database unless at least one learned pattern observation exists")
    parser.add_argument("--consumed-manifest", type=Path,
                        help="atomically write the exact consumed/duplicate file names and SHA256 values")
    parser.add_argument("--quarantine-directory", type=Path,
                        help="move unreadable traces here after recording their reason")
    args = parser.parse_args()

    if not 0 <= args.decay_permille <= 1000:
        parser.error("--decay-permille must be in 0..1000")
    if bool(args.traces) == bool(args.from_database):
        parser.error("provide either GBTR trace files or --from-database, not both")
    if args.from_database and args.merge_database:
        parser.error("choose either --from-database or --merge-database")
    if args.from_database and args.promotion_report:
        parser.error("Active promotion requires original ordered Train trace files, not a GBPM raw-sample rebuild")

    temp = None
    duplicate_files = []
    quarantined_files = []

    def write_manifest(consumed, duplicates):
        manifest = (args.consumed_manifest or
                    args.output.with_suffix(args.output.suffix + ".consumed.tsv"))
        manifest.parent.mkdir(parents=True, exist_ok=True)
        lines = ["GBPM-CONSUMED-V1"]
        lines.extend(f"consumed\t{path.resolve()}\t{digest}"
                     for path, digest in consumed)
        lines.extend(f"duplicate\t{path.resolve()}\t{digest}"
                     for path, digest in duplicates)
        temporary = manifest.with_name(manifest.name + ".tmp")
        temporary.write_text("\n".join(lines) + "\n", encoding="utf-8")
        temporary.replace(manifest)
        return manifest

    try:
        if args.from_database:
            source_path = args.from_database.resolve()
            source = load_database(source_path)
            grouped = defaultdict(list)
            for record in source.raw_records:
                grouped[int(record[3])].append(record)
            if not grouped:
                parser.error(f"{source_path}: GBPM contains no persisted raw samples")
            temp = tempfile.TemporaryDirectory(prefix="gbpm-raw-rebuild-")
            temp_root = Path(temp.name)
            traces = []
            for new_session, old_session in enumerate(sorted(grouped)):
                rows = sorted(grouped[old_session],
                              key=lambda r: (int(r[0]), int(r[4]), int(r[1])))
                trace_path = temp_root / f"raw-session-{new_session:06d}.bin"
                with trace_path.open("wb") as stream:
                    stream.write(GBTR_HEADER.pack(
                        GBTR_MAGIC, 1, GBTR_HEADER.size, GBTR_RECORD.size, 0, 0, 0))
                    for timestamp, flow_id, packet_size, _session, direction, protocol, _reserved in rows:
                        stream.write(GBTR_RECORD.pack(
                            timestamp, flow_id, packet_size, direction, protocol, 0))
                    stream.write(GBTR_FOOTER.pack(
                        GBTR_FOOTER_MAGIC, GBTR_FOOTER.size, len(rows), 0))
                traces.append(trace_path)
            gap_split_us = args.gap_split_us if args.gap_split_us is not None else source.gap_split_us
            min_bursts = args.min_bursts if args.min_bursts is not None else source.min_bursts
            min_sessions = args.min_sessions if args.min_sessions is not None else source.min_sessions
            max_cv_permille = args.max_cv_permille if args.max_cv_permille is not None else source.max_cv_permille
        else:
            traces = [p.resolve() for p in args.traces]
            if len({p.name for p in traces}) != len(traces):
                parser.error("trace basenames must be unique so session identities remain unambiguous")
            # The same completed capture may be discovered by more than one
            # periodic training cycle or copied under another filename. Treat
            # byte-identical GBTR files as one session, deterministically.
            unique_traces = []
            seen_trace_hashes = set()
            for trace_path in sorted(traces, key=lambda item: item.name):
                trace_hash = _sha256_file(trace_path)
                if trace_hash in seen_trace_hashes:
                    duplicate_files.append((trace_path, trace_hash))
                    continue
                seen_trace_hashes.add(trace_hash)
                unique_traces.append(trace_path)
            traces = unique_traces
            if not traces:
                parser.error("no unique trace sessions remain; output was left untouched")
            gap_split_us = args.gap_split_us if args.gap_split_us is not None else 200_000
            min_bursts = args.min_bursts if args.min_bursts is not None else 5
            min_sessions = args.min_sessions if args.min_sessions is not None else 2
            max_cv_permille = args.max_cv_permille if args.max_cv_permille is not None else 500

        expected_hashes = ({p.name: _sha256_file(p) for p in traces}
                            if not args.from_database else None)
        recovered_sessions = []
        rejected_sessions = []
        if not args.from_database:
            candidate_traces = list(traces)
            traces, recovered_sessions, rejected_sessions = _filter_trainable_traces(
                traces, args.require_complete_traces)
            if rejected_sessions:
                if args.quarantine_directory:
                    args.quarantine_directory.mkdir(parents=True, exist_ok=True)
                    by_name = {path.name: path for path in candidate_traces}
                    for name, reason in rejected_sessions:
                        source = by_name.get(name)
                        if source is None or not source.exists():
                            continue
                        digest = _sha256_file(source)
                        target = args.quarantine_directory / source.name
                        if target.exists():
                            target = args.quarantine_directory / f"{source.stem}-{digest[:12]}{source.suffix}"
                        shutil.move(str(source), str(target))
                        quarantined_files.append({"name": target.name, "sha256": digest,
                                                  "reason": reason})
                print(json.dumps({
                    "event": "trace_filter",
                    "accepted_sessions": len(traces),
                    "recovered_sessions": recovered_sessions,
                    "rejected_sessions": [
                        {"trace": name, "reason": reason}
                        for name, reason in rejected_sessions
                    ],
                }), file=__import__("sys").stderr)
            if not traces:
                parser.error("no valid trainable trace sessions remain; output was left untouched")
            expected_hashes = {p.name: _sha256_file(p) for p in traces}
        previous = load_database(args.merge_database) if args.merge_database else None
        if previous is not None:
            processed = set(previous.processed_trace_hashes)
            unseen = [(path, digest) for path, digest in expected_hashes.items()
                      if digest not in processed]
            if not unseen:
                path_by_name = {path.name: path for path in traces}
                duplicate_files.extend((path_by_name[name], digest)
                                       for name, digest in expected_hashes.items())
                args.output.parent.mkdir(parents=True, exist_ok=True)
                duplicate_staging = args.output.with_name(
                    args.output.name + ".duplicate.tmp")
                shutil.copyfile(args.merge_database, duplicate_staging)
                duplicate_staging.replace(args.output)
                load_database(args.output)
                manifest = write_manifest([], duplicate_files)
                print(json.dumps({
                    "database": str(args.output),
                    "status": "duplicate-only",
                    "skipped_duplicate_traces": len(traces),
                    "processed_trace_count": len(processed),
                    "consumed_files": [],
                    "duplicate_files": [{"name": p.name, "path": str(p.resolve()), "sha256": h}
                                        for p, h in duplicate_files],
                    "consumed_manifest": str(manifest),
                }, indent=2))
                return 0
            unseen_names = {name for name, _ in unseen}
            path_by_name = {path.name: path for path in traces}
            duplicate_files.extend((path_by_name[name], digest)
                                   for name, digest in expected_hashes.items()
                                   if digest in processed)
            traces = [path for path in traces if path.name in unseen_names]
            expected_hashes = {path.name: _sha256_file(path) for path in traces}
        db = build_database(traces, gap_split_us, min_bursts,
                            min_sessions, max_cv_permille)
        db.processed_trace_hashes = sorted(set(expected_hashes.values())) if expected_hashes else []
        if previous is not None:
            db = merge_databases(previous, db, decay_permille=args.decay_permille)
        if expected_hashes is not None and expected_hashes != {
                p.name: _sha256_file(p) for p in traces}:
            parser.error("a training trace changed while the GBPM database was being built")
        eligible_before_save = sum(bool(node.flags & 1) for node in db.nodes[1:])
        learned_observations = sum(node.sample_count for node in db.nodes[1:])
        if args.require_training_data and learned_observations == 0:
            parser.error("training produced zero learned pattern observations; output was left untouched")
        if args.require_eligible and eligible_before_save == 0:
            parser.error(
                "training produced zero eligible nodes; output was left untouched. "
                "Capture more independent sessions or review MinBursts/MinSessions/MaxCvPermille."
            )
        if args.promotion_report:
            report = json.loads(args.promotion_report.read_text(encoding="utf-8"))
            expected_order = [p.name for p in traces]
            if report.get("sessions_disjoint") is not True:
                parser.error("promotion report does not prove disjoint Train/Test sessions")
            if report.get("training_session_order") != expected_order:
                parser.error("promotion report was generated from a different ordered Train session list")
            if report.get("training_session_sha256") != expected_hashes:
                parser.error("promotion report does not match the exact training trace contents")
            set_active_masks(db, report)
        staging = args.output.with_name(args.output.name + ".training.tmp")
        try:
            if staging.exists():
                staging.unlink()
            save_database(db, staging)
            # Validate the staged GBPM before the atomic replacement of the
            # current database. A malformed build must never destroy a good DB.
            load_database(staging)
            # Preserve a legacy v4/v5 file before the validated v6 image replaces it.
            _backup_legacy_database(args.output)
            staging.replace(args.output)
        except Exception:
            try:
                staging.unlink(missing_ok=True)
            except OSError:
                pass
            raise
        recovery_metadata = {
            "recovered": bool(recovered_sessions),
            "recovered_sessions": recovered_sessions,
            "rejected_sessions": [
                {"trace": name, "reason": reason}
                for name, reason in rejected_sessions
            ],
        }
        recovery_path = args.output.with_suffix(args.output.suffix + ".recovered.json")
        recovery_path.write_text(json.dumps(recovery_metadata, indent=2) + "\n",
                                 encoding="utf-8")
        checked = load_database(args.output)
        manifest = write_manifest(
            [(path, expected_hashes[path.name]) for path in traces]
                if expected_hashes else [],
            duplicate_files,
        )
        eligible = sum(bool(n.flags & 1) for n in checked.nodes[1:])
        burst_count = db.training_block_count
        max_node_blocks = max((n.bursts for n in db.nodes[1:]), default=0)
        node_block_support = sum(n.bursts for n in db.nodes[1:])
        active = {f"{d}_logic{logic}": sum(
            bool(n.flags & (1 << (8 + logic))) and
            bool(n.flags & FLAG_DIRECTION_IN) == (d == "in")
            for n in checked.nodes[1:]
        ) for d in ("out", "in") for logic in range(4)}
        print(json.dumps({
            "database": str(args.output),
            "training_sessions": len(traces),
            "source": str(args.from_database.resolve()) if args.from_database else "trace_files",
            "merged_previous_database": str(args.merge_database.resolve()) if args.merge_database else None,
            "nodes": len(checked.nodes) - 1,
            "bursts": burst_count,
            "max_node_blocks": max_node_blocks,
            "node_block_support": node_block_support,
            "recovered": bool(recovered_sessions),
            "recovered_sessions": recovered_sessions,
            "rejected_sessions": [
                {"trace": name, "reason": reason}
                for name, reason in rejected_sessions
            ],
            "recovery_metadata": str(recovery_path),
            "raw_sample_count": 0,
            "raw_sample_bytes": 0,
            "pattern_observations": learned_observations,
            "persisted_packet_records": len(checked.raw_records),
            "eligible_nodes": eligible,
            "active_nodes_by_direction_logic": active,
            "gap_split_us": checked.gap_split_us,
            "min_bursts": checked.min_bursts,
            "min_sessions": checked.min_sessions,
            "training_session_count": checked.training_session_count,
            "max_cv_permille": checked.max_cv_permille,
            "decay_permille": args.decay_permille,
            "active_flags_require_promotion_report": True,
            "consumed_files": [{"name": p.name, "path": str(p.resolve()), "sha256": h}
                               for p, h in ([(path, expected_hashes[path.name])
                                             for path in traces] if expected_hashes else [])],
            "duplicate_files": [{"name": p.name, "path": str(p.resolve()), "sha256": h}
                                for p, h in duplicate_files],
            "quarantined_files": quarantined_files,
            "consumed_manifest": str(manifest),
        }, indent=2))
        return 0
    finally:
        if temp is not None:
            temp.cleanup()


if __name__ == "__main__":
    raise SystemExit(main())
