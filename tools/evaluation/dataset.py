"""Read-only PCR inventory and adapter for the separately maintained Radar Studio reader."""

import hashlib
import importlib.util
import json
import math
import re
import statistics
import struct
import sys
from collections import defaultdict, deque
from pathlib import Path

import zstandard

WIRE_FRAME = struct.Struct("<IQI")
LIMIT_BYTES = 512 * 1024 * 1024
SOURCES = {"real_raw", "real_processed", "augmented"}
SPLITS = {"development", "validation", "test", "regression", "unassigned"}


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def write_json(path, value):
    with Path(path).open("w", encoding="utf-8", newline="\n") as stream:
        json.dump(value, stream, indent=2, ensure_ascii=False, allow_nan=False)
        stream.write("\n")


def read_json(path):
    def reject_constant(value):
        raise ValueError(f"invalid JSON constant: {value}")

    with Path(path).open(encoding="utf-8-sig") as stream:
        return json.load(stream, parse_constant=reject_constant)


def load_reader(path):
    path = Path(path).resolve(strict=True)
    spec = importlib.util.spec_from_file_location("elevsafe_studio_pcr_loader", path)
    if spec is None or spec.loader is None:
        raise ValueError(f"invalid PCR Reader: {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    if (not all(callable(getattr(module, name, None)) for name in ("parse_header", "parse_payload"))
            or not all(hasattr(module, name) for name in ("HEADER_STRUCT", "POINT_STRUCT", "FILE_MAGIC", "FILE_VERSION"))
            or module.HEADER_STRUCT.size != 144 or module.POINT_STRUCT.size != 24):
        raise ValueError("incompatible PCR Reader; supply the PCR 1.0 Radar tools pcr_loader.py")
    return module


def read_recording(reader, path):
    if path.stat().st_size > LIMIT_BYTES:
        raise ValueError("PCR exceeds the compressed file size limit")
    raw = path.read_bytes()
    header = reader.parse_header(raw)
    if (header.magic, header.version) != (reader.FILE_MAGIC, reader.FILE_VERSION):
        raise ValueError("unsupported PCR format")
    if len(raw) != reader.HEADER_STRUCT.size + header.compressed_size:
        raise ValueError("compressed size does not match file")
    if not 8 <= header.uncompressed_size <= LIMIT_BYTES:
        raise ValueError("PCR decompressed size is outside the supported range")
    compressed = raw[reader.HEADER_STRUCT.size:]
    try:
        declared = zstandard.frame_content_size(compressed)
        if declared >= 0 and declared != header.uncompressed_size:
            raise ValueError("zstd frame size does not match PCR header")
        payload = zstandard.ZstdDecompressor().decompress(
            compressed, max_output_size=header.uncompressed_size, allow_extra_data=False)
    except zstandard.ZstdError as error:
        raise ValueError(f"invalid zstd payload: {error}") from error
    if len(payload) != header.uncompressed_size:
        raise ValueError("decompressed size does not match header")
    sessions = reader.parse_payload(payload, header.session_count)
    if sum(len(s.frames) for s in sessions) != header.total_frame_count:
        raise ValueError("PCR frame count does not match header")
    if len({s.id for s in sessions}) != len(sessions):
        raise ValueError("PCR contains duplicate session IDs")
    return header, sessions, hashlib.sha256(raw).hexdigest()


def pcr_path(root, reference):
    if not isinstance(reference, str) or not reference:
        raise ValueError("PCR reference must be a nonempty relative path")
    relative = Path(reference)
    absolute = (root / relative).resolve()
    if relative.is_absolute() or not absolute.is_relative_to(root) or absolute.suffix.lower() != ".pcr":
        raise ValueError(f"invalid PCR path relative to data root: {reference}")
    return absolute


def collect(root, reader, *, assume_type=None):
    root = Path(root).resolve(strict=True)
    entries, errors = [], []
    paths = sorted(p for p in root.rglob("*") if p.is_file() and p.suffix.lower() == ".pcr")
    for path in paths:
        relative = path.relative_to(root)
        try:
            _, sessions, digest = read_recording(reader, pcr_path(root, relative.as_posix()))
            if not sessions:
                raise ValueError("PCR contains no sessions")
            group = relative.parts[0] if len(relative.parts) > 1 else None
            date = re.match(r"^\d{8}", group or "")
            source = {"raw": "real_raw", "processed": "real_processed",
                      "augmented": "augmented"}.get(path.parent.name.lower(), assume_type)
            if source is None:
                raise ValueError("source type unknown; organize by raw/processed/augmented or use --default-source-type")
            for index, session in enumerate(sessions):
                path_id = hashlib.sha256(relative.as_posix().encode()).hexdigest()[:12]
                scenario = f"{path.stem}-{path_id}-{session.id}"
                source_id = f"{digest}:{session.id}"
                gaps = [frame.delta_us for frame in session.frames[1:]]
                end = sum(gaps) if session.frames else None
                entries.append({
                    "scenario_id": scenario, "pcr": relative.as_posix(), "pcr_sha256": digest,
                    "session_id": session.id, "session_index": index, "source_session_id": source_id,
                    "capture_date": date.group() if date else None, "capture_group": group,
                    "source_type": source, "split": "unassigned", "frame_count": len(session.frames),
                    "empty_frames": sum(not f.points for f in session.frames),
                    "point_count": sum(len(f.points) for f in session.frames),
                    "first_us": 0 if session.frames else None, "last_us": end, "duration_us": end,
                    "mean_fps": len(gaps) * 1_000_000 / end if end else None,
                    "median_delta_us": statistics.median(gaps) if gaps else None,
                    "min_delta_us": min(gaps, default=None), "max_delta_us": max(gaps, default=None),
                    "config": None, "background": None, "annotation": None,
                    "environment_status": "unreviewed", "metadata_status": "pcr_verified",
                    "evaluable": False, "excluded_reason": "annotation and environment unreviewed",
                    "source_relation": "original" if source == "real_raw" else "unverified",
                    "source_candidate": None, "duplicate_of": None,
                })
        except (OSError, ValueError, RuntimeError, OverflowError, struct.error) as error:
            errors.append({"pcr": relative.as_posix(), "error": str(error)})
    link_sources(entries)
    protected = holdout_scenarios(entries)
    pending = unresolved_lineage(entries)
    for row in entries:
        if row["scenario_id"] in protected:
            row["split"] = "test"
        row["lineage_review"] = row["scenario_id"] in pending
    return {
        "schema_version": 1, "data_root": str(root), "reader_sha256": sha256(reader.__file__),
        "file_count": len(paths), "unique_file_sha256": len({entry["pcr_sha256"] for entry in entries}),
        "entries": entries, "errors": errors,
    }


def link_sources(entries):
    raw_by_key = {}
    canonical = {}
    for row in sorted(entries, key=lambda item: (item["source_type"] != "real_raw", item["pcr"], item["session_id"])):
        key = (row["pcr_sha256"], row["session_id"])
        original = canonical.setdefault(key, row)
        if original is not row:
            row["duplicate_of"] = original["scenario_id"]
            if row["source_type"] == "real_processed" and original["source_type"] == "real_raw":
                row["source_relation"] = "exact_copy"
        if row["source_type"] == "real_raw":
            identity = (row["capture_group"], Path(row["pcr"]).name.casefold(), row["session_index"])
            raw_by_key.setdefault(identity, []).append(row)
    for row in entries:
        if row["source_type"] != "real_processed" or row["source_relation"] == "exact_copy":
            continue
        identity = (row["capture_group"], Path(row["pcr"]).name.casefold(), row["session_index"])
        matches = raw_by_key.get(identity, [])
        if len(matches) == 1:
            row["source_candidate"] = matches[0]["source_session_id"]
            row["source_relation"] = "candidate"


def holdout_scenarios(rows, references=()):
    """Follow known source, exact-copy and parent links, including renamed recordings."""
    primary_count = len(rows)
    rows = [*rows, *references]
    keys_by_row, owners = [], defaultdict(list)
    protected = set()
    for index, row in enumerate(rows):
        identity = f"{row['pcr_sha256']}:{row['session_id']}"
        keys = {row["source_session_id"], identity}
        if candidate := row.get("source_candidate"):
            keys.add(candidate)
        if provenance := row.get("augmentation"):
            if parent := provenance.get("parent_pcr_sha256"):
                keys.add(f"{parent}:{row['session_id']}")
            if source := provenance.get("source_session_id"):
                keys.add(source)
        keys_by_row.append(keys)
        for key in keys:
            owners[key].append(index)
        if row["split"] == "test" or Path(row["pcr"]).stem.casefold().startswith("ev_"):
            protected.add(index)
    queue = deque(protected)
    while queue:
        for key in keys_by_row[queue.popleft()]:
            for index in owners.pop(key, ()):
                if index not in protected:
                    protected.add(index)
                    queue.append(index)
    # Reference manifests may reuse scenario IDs, so use the primary rows only.
    return {rows[i]["scenario_id"] for i in protected if i < primary_count}


def unresolved_lineage(rows, references=()):
    """A tuning derivative needs a traceable original in the manifest or its reference."""
    originals = set()
    verified = set()
    pending = []
    for index, row in enumerate([*rows, *references]):
        identity = (row["pcr_sha256"], row["session_id"], row["source_session_id"])
        if row["source_type"] == "real_raw" and row["source_relation"] == "original":
            originals.add(row["source_session_id"])
            verified.add(identity)
        else:
            pending.append((index, row, identity))
    # Each successful pass establishes at least one new link. Chains can traverse processed
    # recordings or earlier augmentations in any manifest order.
    while pending:
        remaining = []
        for index, row, identity in pending:
            relation = row["source_relation"]
            source = row["source_session_id"]
            provenance = row.get("augmentation") or {}
            parent = (provenance.get("parent_pcr_sha256"), row["session_id"], source)
            if row["source_type"] == "real_processed":
                linked = ((relation == "confirmed" and source in originals)
                          or (relation == "exact_copy" and identity in verified))
            else:
                linked = (row["source_type"] == "augmented" and relation == "confirmed"
                          and provenance.get("source_session_id") == source
                          and provenance.get("output_pcr_sha256") == row["pcr_sha256"]
                          and parent in verified)
            if linked:
                verified.add(identity)
            else:
                remaining.append((index, row, identity))
        if len(remaining) == len(pending):
            return {row["scenario_id"] for index, row, _ in remaining if index < len(rows)}
        pending = remaining
    return set()


def validate_manifest(manifest, root, references=()):
    if manifest.get("schema_version") != 1 or not isinstance(manifest.get("entries"), list):
        raise ValueError("unsupported manifest schema")
    entries, groups = {}, {}
    identities = {}
    for row in manifest["entries"]:
        scenario = row["scenario_id"]
        if not isinstance(scenario, str) or not scenario or scenario in entries:
            raise ValueError(f"duplicate or empty scenario_id: {scenario}")
        if row["split"] not in SPLITS or row["source_type"] not in SOURCES:
            raise ValueError(f"invalid split or source type: {scenario}")
        if not isinstance(row["source_session_id"], str) or not row["source_session_id"]:
            raise ValueError(f"missing source_session_id: {scenario}")
        if not re.fullmatch(r"[0-9a-f]{64}", row["pcr_sha256"]):
            raise ValueError(f"invalid PCR SHA256: {scenario}")
        if type(row["session_id"]) is not int or row["session_id"] < 0:
            raise ValueError(f"invalid PCR session: {scenario}")
        if row.get("source_candidate") is not None and not isinstance(row["source_candidate"], str):
            raise ValueError(f"invalid source candidate: {scenario}")
        if (provenance := row.get("augmentation")) is not None and (
                not isinstance(provenance, dict) or any(not isinstance(provenance.get(key), str)
                for key in ("parent_pcr_sha256", "source_session_id", "output_pcr_sha256"))):
            raise ValueError(f"invalid augmentation lineage: {scenario}")
        pcr_path(root, row["pcr"])
        entries[scenario] = row.copy()
    rows = list(entries.values())
    protected = holdout_scenarios(rows, references)
    pending = unresolved_lineage(rows, references)
    for scenario, row in entries.items():
        if scenario in protected:
            if row["split"] not in {"test", "unassigned"}:
                raise ValueError(f"protected EV_/test lineage crosses dataset splits: {scenario} ({row['split']})")
            row["split"] = "test"
        row["lineage_review"] = scenario in pending
    for row in [*references, *entries.values()]:
        if row["split"] != "unassigned":
            groups.setdefault(row["source_session_id"], set()).add(row["split"])
            identities.setdefault((row["pcr_sha256"], row["session_id"]), set()).add(row["split"])
    if any(len(splits) > 1 for splits in [*groups.values(), *identities.values()]):
        raise ValueError("the same source or identical PCR session crosses dataset splits")
    for row in entries.values():
        candidate = row.get("source_candidate")
        if candidate and row["source_relation"] == "candidate" and row["split"] != "unassigned":
            if groups.get(candidate, set()) - {row["split"]}:
                raise ValueError("unresolved raw/processed relationship crosses dataset splits")
    return entries


def write_session_input(reader, session, stream):
    for frame in session.frames:
        stream.write(WIRE_FRAME.pack(frame.frame_count, frame.delta_us, len(frame.points)))
        for point in frame.points:
            if not all(math.isfinite(value) for value in (point.x, point.y, point.z, point.doppler, point.power)):
                raise ValueError(f"non-finite input point in PCR frame {frame.frame_count}")
            stream.write(reader.POINT_STRUCT.pack(point.x, point.y, point.z, point.doppler,
                                                  point.power, point.target_id))
    stream.seek(0)
