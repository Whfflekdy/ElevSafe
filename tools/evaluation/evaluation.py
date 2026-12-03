"""Dataset, annotation and evaluation CLI for ElevSafe PCR recordings."""

import argparse
import json
import os
import struct
import subprocess
import sys
import uuid
from datetime import datetime, timezone
from pathlib import Path

from jsonschema import ValidationError

from annotations import import_templates, load_annotations, write_templates
from dataset import SOURCES, SPLITS, collect, load_reader, pcr_path, read_json, sha256, validate_manifest, write_json
from reporting import report
from runner import asset_path, locate_session, run_session
from scoring import extract_events, score


def dataset(args):
    manifest = read_json(args.manifest)
    root = (Path(args.data_root) if args.data_root else
            Path(args.manifest).resolve().parent / manifest["data_root"]).resolve(strict=True)
    references = []
    if reference_path := getattr(args, "reference_manifest", None):
        reference_path = Path(reference_path).resolve(strict=True)
        reference = read_json(reference_path)
        reference_root = (reference_path.parent / reference["data_root"]).resolve()
        references = list(validate_manifest(reference, reference_root).values())
    return manifest, root, validate_manifest(manifest, root, references)


def selected(args, entries):
    types = {"real": SOURCES - {"augmented"}, "augmented": {"augmented"}, "all": SOURCES}
    rows = [row for key, row in entries.items()
            if (not args.scenario or key in args.scenario)
            and (not args.date or row["capture_date"] == args.date)
            and (not getattr(args, "pcr", None) or row["pcr"] == args.pcr)
            and (getattr(args, "session", None) is None or row["session_id"] == args.session)
            and row["source_type"] in types[getattr(args, "cohort", "all")]]
    if not rows:
        raise ValueError("no matching scenarios")
    return rows


def run_selection(args, entries):
    if args.purpose == "final" and args.split != "test":
        raise ValueError("final evaluation requires --purpose final --split test")
    if args.split == "test" and args.purpose != "final":
        raise ValueError("protected EV_/test data require --purpose final --split test")
    allowed = {
        "evaluation": SPLITS - {"test"}, "tuning": {"development", "validation"},
        "regression": {"regression"}, "final": {"test"},
    }[args.purpose]
    if args.split and args.split not in allowed:
        raise ValueError(f"--purpose {args.purpose} does not allow the {args.split} split")
    candidates = selected(args, entries)
    rows, excluded = [], []
    for row in candidates:
        split = row["split"]
        if split == "test" and args.purpose != "final":
            reason = "protected EV_/test lineage requires --purpose final --split test"
        elif split not in allowed:
            reason = f"{split} is not allowed for {args.purpose}"
        elif args.purpose != "final" and row.get("lineage_review"):
            reason = "source lineage requires review before non-test use; supply a trusted --reference-manifest"
        elif args.split and split != args.split:
            continue
        else:
            rows.append(row)
            continue
        excluded.append((row["scenario_id"], reason))
    if excluded and (args.scenario or args.pcr or args.session is not None or not rows):
        scenario, reason = excluded[0]
        raise ValueError(f"{scenario}: {reason}")
    if not rows:
        raise ValueError("no scenarios match the requested purpose and split")
    return rows, len(excluded)


def output_directory(path):
    path = Path(path).resolve()
    path.mkdir(parents=True, exist_ok=False)
    return path


def json_line(stream, item):
    stream.write(json.dumps(item, ensure_ascii=False, allow_nan=False) + "\n")


def run(args):
    manifest, root, entries = dataset(args)
    labels = load_annotations(args.annotations, entries)
    rows, excluded = run_selection(args, entries)
    reader = load_reader(args.reader)
    executable = Path(args.runner).resolve(strict=True)
    assets = Path(args.asset_root or Path(args.manifest).resolve().parent).resolve(strict=True)
    directory = output_directory(args.output)
    metadata = {
        "schema_version": 1, "run_id": str(uuid.uuid4()),
        "started_utc": datetime.now(timezone.utc).isoformat(), "mode": "offline_pcr_observation_clock",
        "analysis_only": args.analysis, "data_root": str(root), "manifest_schema_version": manifest["schema_version"],
        "purpose": args.purpose, "requested_split": args.split,
        "selected_splits": sorted({row["split"] for row in rows}),
        "selected_scenarios": len(rows), "excluded_by_purpose": excluded,
        "reference_manifest_sha256": sha256(args.reference_manifest) if args.reference_manifest else None,
        "manifest_sha256": sha256(args.manifest),
        "annotation_schema_version": 1,
        "annotations_sha256": sha256(args.annotations) if args.annotations else None,
        "reader": str(Path(reader.__file__).resolve()), "reader_sha256": sha256(reader.__file__),
        "runner": str(executable), "runner_sha256": sha256(executable),
        "tool_file_sha256": {path.name: sha256(path) for path in sorted(Path(__file__).resolve().parent.iterdir())
                             if path.suffix in {".py", ".json", ".cpp"}},
        "product_git_sha": None, "configuration": None, "profiles": {},
    }
    if excluded:
        print(f"Excluded {excluded} scenario(s) by split or lineage policy", flush=True)
    results, detected_events = [], {}
    with (directory / "frame-results.jsonl").open("w", encoding="utf-8", newline="\n") as frames_out:
        for row in rows:
            scenario = row["scenario_id"]
            context = {"run_id": metadata["run_id"], "scenario_id": scenario, "pcr": row["pcr"],
                       "pcr_sha256": row["pcr_sha256"], "session_id": row["session_id"]}
            label = labels.get(scenario)
            result = {**row, "annotation_level": label["annotation_level"] if label else None,
                      "product_git_sha": None, "frames": 0, "observed_fall": None, "observed_immobile": None,
                      "status": "NOT_EVALUABLE", "reason": row["excluded_reason"]}
            try:
                if not pcr_path(root, row["pcr"]).is_file():
                    raise FileNotFoundError(f"PCR missing: {row['pcr']}")
                if row["config"] is None:
                    result["reason"] = "signal config not assigned or confirmed"
                elif row["environment_status"] != "verified" and not args.analysis:
                    result["reason"] = "config and background association not verified"
                elif row["frame_count"] == 0:
                    result["reason"] = "PCR session has no frames"
                else:
                    header, frames = run_session(reader, root, assets, row, executable, args.timeout)
                    product_sha = header["product_git_sha"]
                    if not args.analysis and header["configuration"] != "Release":
                        raise ValueError("formal evaluation requires a Release runner")
                    metadata["product_git_sha"] = product_sha
                    metadata["configuration"] = header["configuration"]
                    metadata["profiles"][scenario] = {
                        "config": row["config"], "background": row["background"],
                        "background_enabled": header["background_enabled"],
                    }
                    events = extract_events(frames)
                    detected_events[scenario] = events
                    for frame in frames:
                        json_line(frames_out, {**context, **frame})
                    result.update({"frames": len(frames), "product_git_sha": product_sha,
                                   "observed_fall": sum(e["type"] == "FALL" for e in events),
                                   "observed_immobile": sum(e["type"] == "IMMOBILE" for e in events)})
                    if args.analysis:
                        result["reason"] = "analysis-only run; no accuracy score"
                    else:
                        observed = {track["id"] for frame in frames for track in frame["c_tracks"]
                                    if not track["lost"]}
                        result.update(score(label, events, row["last_us"], product_sha, observed))
            except (OSError, ValueError, RuntimeError, OverflowError, struct.error,
                    subprocess.SubprocessError, KeyError) as error:
                result.update(status="RUN_ERROR", reason=str(error))
                json_line(frames_out, {**context, "kind": "error", "error": str(error)})
            results.append(result)
            print(f"{scenario}: {result['status']} ({result['frames']} frames)", flush=True)
    write_json(directory / "detected-events.json", detected_events)
    metadata["processed_scenarios"] = sum(bool(row["frames"]) for row in results)
    report(directory, results, metadata)
    print(directory / "evaluation-report.html")
    return 1 if any(row["status"] == "RUN_ERROR" for row in results) else 0


def dispatch(args):
    if args.command == "inventory":
        reader = load_reader(args.reader)
        result = collect(args.data_root, reader, assume_type=args.default_source_type)
        with Path(args.output).open("x", encoding="utf-8") as stream:
            json_line(stream, result)
        print(f"{result['file_count']} PCRs, {len(result['entries'])} sessions, {len(result['errors'])} errors")
        return 1 if result["errors"] else 0
    if args.command == "report":
        source = Path(args.run)
        directory = output_directory(args.output)
        report(directory, read_json(source / "scenario-results.json"), read_json(source / "run-metadata.json"))
        return 0
    if args.command == "run":
        return run(args)

    _, root, entries = dataset(args)
    if args.command == "templates":
        output = output_directory(args.output)
        write_templates(selected(args, entries), output / "annotations.json", output / "annotations.csv")
    elif args.command == "import-csv":
        if Path(args.output).exists():
            raise FileExistsError(args.output)
        import_templates(args.input, args.output, entries)
    else:
        labels = load_annotations(args.annotations, entries)
        rows = [entries[s] for s in labels] if args.annotations else list(entries.values())
        assets = Path(args.asset_root or Path(args.manifest).resolve().parent).resolve(strict=True)
        reader = load_reader(args.reader) if args.reader else None
        for row in rows:
            if not pcr_path(root, row["pcr"]).is_file():
                raise FileNotFoundError(row["pcr"])
            for field in ("config", "background"):
                if row[field] is not None:
                    asset_path(assets, row[field])
            if reader is not None:
                locate_session(reader, root, row)
        print(f"Validated {len(rows)} references and {len(labels)} annotations")
    return 0


def parser():
    cli = argparse.ArgumentParser(description=__doc__)
    sub = cli.add_subparsers(dest="command", required=True)
    reader_default = os.environ.get("ELEVSAFE_PCR_READER")
    inventory = sub.add_parser("inventory", help="scan PCRs without changing input files")
    inventory.add_argument("--data-root", required=True)
    inventory.add_argument("--reader", default=reader_default, required=not reader_default)
    inventory.add_argument("--output", required=True)
    inventory.add_argument("--default-source-type", choices=sorted(SOURCES))
    for name in ("validate", "templates", "import-csv", "run"):
        command = sub.add_parser(name)
        command.add_argument("--manifest", required=True)
        command.add_argument("--data-root")
        if name in {"validate", "run"}:
            command.add_argument("--annotations")
            command.add_argument("--asset-root")
            command.add_argument("--reference-manifest", help="trusted full manifest for cross-manifest lineage checks")
            command.add_argument("--reader", default=reader_default, required=name == "run" and not reader_default,
                                 help="path to Radar Studio pcr_loader.py; enables full PCR/session validation")
        if name in {"run", "templates"}:
            command.add_argument("--scenario", action="append")
            command.add_argument("--date")
        if name != "validate":
            command.add_argument("--output", required=True)
        if name == "import-csv":
            command.add_argument("--input", required=True)
        if name == "run":
            command.add_argument("--runner", required=True)
            command.add_argument("--timeout", type=float, default=180)
            command.add_argument("--cohort", choices=("real", "augmented", "all"), default="all")
            command.add_argument("--pcr")
            command.add_argument("--session", type=int)
            command.add_argument("--analysis", action="store_true")
            command.add_argument("--split", choices=sorted(SPLITS))
            command.add_argument("--purpose", choices=("evaluation", "tuning", "final", "regression"),
                                 default="evaluation")
    regenerate = sub.add_parser("report", help="regenerate aggregate views from an existing run")
    regenerate.add_argument("--run", required=True)
    regenerate.add_argument("--output", required=True)
    return cli


if __name__ == "__main__":
    cli = parser()
    args = cli.parse_args()
    try:
        if getattr(args, "timeout", 1) <= 0:
            raise ValueError("--timeout must be positive")
        sys.exit(dispatch(args))
    except (KeyError, OSError, ValueError, RuntimeError, ValidationError) as error:
        print(f"evaluation: {error}", file=sys.stderr)
        sys.exit(2)
