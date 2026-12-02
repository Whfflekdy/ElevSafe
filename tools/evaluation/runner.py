"""Run the product frame evaluator on a single source session and verify its output."""

import json
import subprocess
import tempfile
from pathlib import Path

from dataset import pcr_path, read_recording, sha256, write_session_input


def asset_path(root, asset):
    path = (root / asset["path"]).resolve(strict=True)
    if not path.is_file() or sha256(path) != asset["sha256"]:
        raise ValueError(f"asset does not match recorded SHA256: {path}")
    return path


def locate_session(reader, root, row):
    path = pcr_path(root, row["pcr"])
    _, sessions, digest = read_recording(reader, path)
    if digest != row["pcr_sha256"]:
        raise ValueError("PCR file does not match manifest SHA256")
    session = next((s for s in sessions if s.id == row["session_id"]), None)
    if session is None:
        raise ValueError("PCR session ID does not exist")
    if len(session.frames) != row["frame_count"]:
        raise ValueError("manifest frame count differs from PCR session")
    return session


def run_session(reader, root, assets, row, executable, timeout):
    session = locate_session(reader, root, row)
    config = asset_path(assets, row["config"])
    background = asset_path(assets, row["background"]) if row["background"] else None
    with tempfile.TemporaryFile() as source, tempfile.TemporaryFile() as output:
        write_session_input(reader, session, source)
        process = subprocess.run([str(executable), str(config)], stdin=source, stdout=output,
                                 stderr=subprocess.PIPE, timeout=timeout)
        diagnostic = process.stderr.decode("utf-8", errors="replace").strip()
        if process.returncode:
            raise RuntimeError(f"runner exit {process.returncode}: {diagnostic}")
        output.seek(0)
        line = output.readline()
        if not line:
            raise ValueError("runner returned no metadata")
        header = json.loads(line)
        if header.get("kind") != "run" or header.get("wire_version") != 1:
            raise ValueError("wrong runner protocol")
        effective = Path(header["background_path"]).resolve() if header["background_path"] else None
        if effective != background or bool(background) != header["background_enabled"]:
            raise ValueError("effective runner background does not match manifest")
        frames = [json.loads(line) for line in output]

    if len(frames) != len(session.frames):
        raise ValueError("runner returned an unexpected frame count")
    elapsed = 0
    for index, (expected, frame) in enumerate(zip(session.frames, frames, strict=True)):
        if index:
            elapsed += expected.delta_us
        if (frame["kind"], frame["frame_index"], frame["frame_count"], frame["timestamp_us"],
            frame["delta_us"], frame["point_count"], frame["c_processed_frames"], frame["error"]) != (
                "frame", index, expected.frame_count, elapsed, expected.delta_us,
                len(expected.points), index + 1, None):
            raise ValueError(f"frame {index} differs from PCR input or C call count")
    if frames and elapsed != row["last_us"]:
        raise ValueError("manifest end time differs from PCR session")
    return header, frames
