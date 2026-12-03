"""Versioned labels, review checks and editable CSV interchange."""

import csv
import json
from pathlib import Path

from jsonschema import Draft202012Validator

from dataset import read_json, write_json

EVENTS = ("FALL", "IMMOBILE")
SCHEMA = Draft202012Validator(read_json(Path(__file__).with_name("annotation.schema.json")))
CSV_FIELDS = ("scenario_id", "annotation_level", "review_status", "evaluable",
              "sources", "expected_types", "expected_json", "forbidden_types", "negative_windows_json",
              "person_scope", "reason")


def template(row):
    return {
        "schema_version": 1, "scenario_id": row["scenario_id"], "source_session_id": row["source_session_id"],
        "source_type": row["source_type"],
        "pcr": {"path": row["pcr"], "sha256": row["pcr_sha256"], "session_id": row["session_id"]},
        "config": row["config"], "background": row["background"],
        "annotation_level": "scenario", "review_status": "unreviewed", "sources": [],
        "expected": [], "forbidden": [], "negative_windows": [], "person_scope": "unknown",
        "evaluable": False, "reason": "manual review required",
        **({"augmentation": row["augmentation"]} if "augmentation" in row else {}),
    }


def validate_annotation(label, row):
    SCHEMA.validate(label)
    reference = template(row)
    for key in ("scenario_id", "source_session_id", "source_type", "pcr", "config", "background"):
        if label[key] != reference[key]:
            raise ValueError(f"annotation {key} differs from manifest: {row['scenario_id']}")
    if label["evaluable"] and (label["review_status"] != "reviewed" or not label["sources"]):
        raise ValueError("evaluable label requires a reviewed status and at least one independent source")
    if not label["evaluable"] and not label["reason"]:
        raise ValueError("unevaluable label requires a reason")
    if label["evaluable"] and label["source_type"] == "augmented":
        provenance = label.get("augmentation")
        if (not provenance or provenance["needs_review"] or provenance["labels_preserved"] is not True
                or provenance["source_session_id"] != row["source_session_id"]
                or provenance["output_pcr_sha256"] != row["pcr_sha256"]
                or not provenance["steps"] or provenance != row.get("augmentation")):
            raise ValueError("evaluable augmented labels require matching, reviewed provenance")
    bindings = label.get("identity_bindings", [])
    for version in {b["product_git_sha"] for b in bindings}:
        current = [b for b in bindings if b["product_git_sha"] == version and b["review_status"] == "reviewed"]
        if len({b["person_id"] for b in current}) != len(current) or len({b["track_id"] for b in current}) != len(current):
            raise ValueError("reviewed person-to-track mappings must be one-to-one per product version")
    for event in label["expected"]:
        if ("start_us" in event) != ("end_us" in event):
            raise ValueError("annotated event bounds require both start and end")
        if label["annotation_level"] == "event" and not {
            "start_us", "end_us", "delay_max_us", "uncertainty_us"
        } <= event.keys():
            raise ValueError("event-level annotations require start, end, maximum delay and uncertainty")
        if event.get("delay_min_us", 0) > event.get("delay_max_us", 0):
            raise ValueError("detection window is reversed")
        if "recovery_us" in event and event["recovery_us"] < event.get("end_us", 0):
            raise ValueError("recovery precedes event end")
    for interval in label["expected"] + label["negative_windows"] + label.get("control_expectations", []):
        points = [interval[k] for k in ("start_us", "end_us", "recovery_us") if k in interval]
        if points != sorted(points) or (points and (row["last_us"] is None or max(points) > row["last_us"])):
            raise ValueError("annotation timestamps fall outside the recorded frame interval")
    for event in label["expected"]:
        for negative in label["negative_windows"]:
            if (event["type"] != negative["type"] or "start_us" not in event or
                    event.get("review_status", "reviewed") != "reviewed" or
                    negative.get("review_status", "reviewed") != "reviewed"):
                continue
            if event["start_us"] <= negative["end_us"] and negative["start_us"] <= event["end_us"]:
                raise ValueError("positive event overlaps reviewed negative coverage for its type")


def load_annotations(path, entries):
    if path is None:
        return {}
    document = read_json(path)
    if not isinstance(document, dict) or document.get("schema_version") != 1 or not isinstance(document.get("annotations"), list):
        raise ValueError("unsupported annotation collection")
    result = {}
    for label in document["annotations"]:
        SCHEMA.validate(label)
        scenario = label["scenario_id"]
        if scenario not in entries or scenario in result:
            raise ValueError(f"unknown or duplicate annotated scenario: {scenario}")
        validate_annotation(label, entries[scenario])
        result[scenario] = label
    return result


def write_templates(rows, output_json, output_csv):
    labels = [template(row) for row in rows]
    write_json(output_json, {"schema_version": 1, "annotations": labels})
    with Path(output_csv).open("w", encoding="utf-8-sig", newline="") as stream:
        writer = csv.DictWriter(stream, CSV_FIELDS)
        writer.writeheader()
        for label in labels:
            writer.writerow({"scenario_id": label["scenario_id"], "annotation_level": "scenario",
                             "review_status": "unreviewed", "evaluable": "false",
                             "person_scope": "unknown", "reason": label["reason"]})


def import_templates(input_csv, output, entries):
    labels, seen = [], set()
    with Path(input_csv).open(encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream)
        if tuple(reader.fieldnames or ()) != CSV_FIELDS:
            raise ValueError("CSV header differs from the provided template")
        for row in reader:
            scenario = row["scenario_id"]
            if scenario not in entries or scenario in seen:
                raise ValueError(f"unknown or duplicate CSV scenario: {scenario}")
            seen.add(scenario)
            label = template(entries[scenario])
            if row["evaluable"].lower() not in {"true", "false"}:
                raise ValueError(f"evaluable must be true or false: {scenario}")
            if row["expected_json"] and row["expected_types"]:
                raise ValueError(f"use only one of expected_json and expected_types: {scenario}")
            label.update({
                "annotation_level": row["annotation_level"], "review_status": row["review_status"],
                "person_scope": row["person_scope"], "evaluable": row["evaluable"].lower() == "true",
                "reason": row["reason"] or None,
                "sources": split_values(row["sources"]),
                "expected": json.loads(row["expected_json"]) if row["expected_json"] else
                    [{"type": name} for name in split_values(row["expected_types"])],
                "forbidden": split_values(row["forbidden_types"]),
                "negative_windows": json.loads(row["negative_windows_json"]) if row["negative_windows_json"] else [],
            })
            validate_annotation(label, entries[scenario])
            labels.append(label)
    write_json(output, {"schema_version": 1, "annotations": labels})


def split_values(value):
    return [item.strip() for item in value.split("|") if item.strip()]
