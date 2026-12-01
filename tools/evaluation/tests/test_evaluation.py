"""Synthetic PCR/test labels only. Run with unittest discovery."""

import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

import zstandard

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from annotations import import_templates, template, validate_annotation, write_templates
from dataset import collect, load_reader, read_json, validate_manifest, write_json, write_session_input
from evaluation import parser, run_selection
from reporting import report
from scoring import extract_events, score, summarize


def frame(time, *items):
    return {"timestamp_us": time,
            "c_tracks": [{"id": i, "safety": value, "lost": lost} for i, value, lost in items]}


def row(**overrides):
    result = {"scenario_id": "synthetic", "pcr": "synthetic.pcr", "session_id": 1, "pcr_sha256": "0" * 64,
              "source_session_id": "origin", "source_type": "real_raw", "split": "regression",
              "source_relation": "original", "last_us": 100, "config": None, "background": None}
    return {**result, **overrides}


def label(level="scenario", **overrides):
    result = template(row())
    result.update(annotation_level=level, evaluable=True, person_scope="single",
                  review_status="reviewed", sources=["synthetic fixture"], reason=None)
    return {**result, **overrides}


def expected(start, max_delay=30):
    return {"type": "FALL", "start_us": start, "end_us": start + 1,
            "delay_max_us": max_delay, "uncertainty_us": 0}


def synthetic_pcr(path):
    # A tiny independent fixture, using the documented PCR 1.0 layout.
    payload = bytearray(struct.pack("<Q", 0x0807060504030201))
    for session in (3, 8):
        payload.extend(struct.pack("<IQQQ", session, 0, 83_000, 0))
        payload.extend(struct.pack("<QQQQ", 0, 0, 0, 2))
        for number, delta, points in ((11, 19, []), (14, 83_000, [(0.3, 0.4, 0.5, 0.0, 20.0, -1)])):
            payload.extend(struct.pack("<IIQQ", 16 + len(points)*24, number, delta, len(points)))
            for point in points:
                payload.extend(struct.pack("<5fi", *point))
            payload.extend(struct.pack("<QQ", 0, 0))
        payload.extend(struct.pack("<Q", 0))
    compressed = zstandard.ZstdCompressor().compress(payload)
    header = struct.pack("<4s4sQ16fQQ32sQQ", b"PCR1", b"1000", 0, *([0.0]*16), 2, 4,
                         b"\0"*32, len(payload), len(compressed))
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(header + compressed)


class HoldoutTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        self.addCleanup(self.root.rmdir)
        self.ev = row(scenario_id="ev", pcr="raw/EV_s4-4_t03.pcr", split="unassigned",
                      source_session_id="ev-source")
        self.derived = row(scenario_id="variant", pcr="augmented/renamed.pcr", pcr_sha256="1"*64,
                           source_session_id="ev-source", source_type="augmented",
                           source_relation="confirmed", split="unassigned", augmentation={
                               "source_session_id": "ev-source", "parent_pcr_sha256": "0"*64,
                               "output_pcr_sha256": "1"*64})
        self.dev = row(scenario_id="dev", pcr_sha256="2"*64, source_session_id="dev", split="development")
        self.val = row(scenario_id="val", pcr_sha256="3"*64, source_session_id="val", split="validation")
        self.reg = row(scenario_id="reg", pcr_sha256="4"*64, source_session_id="reg")
        self.unassigned = row(scenario_id="legacy", pcr_sha256="5"*64, source_session_id="legacy",
                              split="unassigned")
        self.entries = self.manifest(self.ev, self.derived, self.dev, self.val, self.reg, self.unassigned)

    def manifest(self, *rows, references=()):
        return validate_manifest({"schema_version": 1, "entries": list(rows)}, self.root, references)

    def select(self, *options, entries=None):
        args = parser().parse_args(["run", "--manifest", "data.json", "--reader", "reader.py",
                                    "--runner", "runner", "--output", "new", *options])
        selected, _ = run_selection(args, self.entries if entries is None else entries)
        return {item["scenario_id"] for item in selected}

    def test_default_and_purpose_split_selection(self):
        self.assertEqual(self.select(), {"dev", "val", "reg", "legacy"})
        self.assertEqual(self.select("--split", "development"), {"dev"})
        self.assertEqual(self.select("--split", "validation"), {"val"})
        self.assertEqual(self.select("--purpose", "regression"), {"reg"})
        self.assertEqual(self.select("--purpose", "tuning"), {"dev", "val"})
        self.assertEqual(self.select("--purpose", "final", "--split", "test"), {"ev", "variant"})
        self.assertFalse(self.entries["variant"]["lineage_review"])

    def test_tuning_and_analysis_reject_explicit_holdout_or_unassigned(self):
        for options in (("--purpose", "tuning", "--scenario", "ev"),
                        ("--analysis", "--cohort", "all", "--scenario", "variant"),
                        ("--cohort", "augmented", "--analysis"),
                        ("--split", "test")):
            with self.subTest(options=options), self.assertRaisesRegex(ValueError, "EV_/test"):
                self.select(*options)
        with self.assertRaisesRegex(ValueError, "unassigned"):
            self.select("--purpose", "tuning", "--scenario", "legacy")
        with self.assertRaisesRegex(ValueError, "requires"):
            self.select("--purpose", "final")
        with self.assertRaisesRegex(ValueError, "EV_/test"):
            self.select(entries=self.manifest(self.ev))

    def test_holdout_reassignment_and_separate_manifest_copies(self):
        for record in ({**self.ev, "split": "development"},
                       {**self.ev, "pcr": "processed/EV_s4-4_t03.pcr", "source_type": "real_processed",
                        "split": "validation"}):
            with self.assertRaisesRegex(ValueError, "EV_/test lineage crosses"):
                self.manifest(record)
        renamed = {**self.ev, "scenario_id": "copy", "pcr": "moved.pcr", "source_session_id": "other"}
        child = {**self.derived, "scenario_id": "child", "source_session_id": "other",
                 "augmentation": {**self.derived["augmentation"], "source_session_id": "other"}}
        entries = self.manifest(renamed, child, references=[self.ev])
        self.assertEqual({row["split"] for row in entries.values()}, {"test"})
        with self.assertRaisesRegex(ValueError, "EV_/test lineage crosses"):
            self.manifest({**renamed, "split": "development"}, references=[self.ev])
        with self.assertRaisesRegex(ValueError, "crosses dataset splits"):
            self.manifest({**self.dev, "split": "validation"}, references=[self.dev])

    def test_unresolved_derivative_is_marked_and_excluded_from_tuning(self):
        unknown = {**self.derived, "split": "development", "source_session_id": "unknown"}
        orphan = {**unknown, "scenario_id": "orphan", "augmentation": None}
        candidate = row(scenario_id="pending", pcr_sha256="6"*64, source_session_id="pending",
                        split="validation", source_type="real_processed", source_relation="candidate",
                        source_candidate="val")
        entries = self.manifest(self.dev, self.val, unknown, orphan, candidate)
        self.assertTrue(all(entries[name]["lineage_review"] for name in ("variant", "orphan", "pending")))
        self.assertEqual(self.select("--purpose", "tuning", "--cohort", "all", "--analysis", entries=entries),
                         {"dev", "val"})
        self.assertEqual(self.select("--analysis", entries=entries), {"dev", "val"})
        with self.assertRaisesRegex(ValueError, "lineage requires review"):
            self.select("--purpose", "tuning", "--scenario", "orphan", entries=entries)

    def test_report_separates_test_and_counts_shared_source_once(self):
        def result(item):
            return {**item, "annotation_level": None, "product_git_sha": None, "status": "NOT_EVALUABLE",
                    "frames": 0, "observed_fall": None, "observed_immobile": None, "reason": None}

        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            rows = [result(self.entries[name]) for name in ("dev", "ev", "variant")]
            report(path, rows, {})
            summary = read_json(path / "evaluation-summary.json")
            self.assertEqual(summary["scope"], "non_test")
            self.assertEqual(summary["combined"]["scenarios"], 1)
            self.assertEqual(summary["by_split"]["test"]["combined"]["scenarios"], 2)
            self.assertEqual(summary["by_split"]["test"]["combined"]["unique_sources"], 1)
            self.assertEqual(summary["by_split"]["test"]["real_only"]["scenarios"], 1)
            report(path, rows[1:], {"purpose": "final", "selected_splits": ["test"]})
            self.assertEqual(read_json(path / "evaluation-summary.json")["scope"], "test")


class ScoringTests(unittest.TestCase):
    def test_continuous_and_repeated_events(self):
        data = [frame(1, (1, "FALL", False)), frame(2, (1, "FALL", False)),
                frame(3, (1, "IMMOBILE", False)), frame(4, (1, "NORMAL", False)),
                frame(5, (1, "FALL", False))]
        events = extract_events(data)
        self.assertEqual([e["type"] for e in events], ["FALL", "IMMOBILE", "FALL"])
        self.assertEqual(events[0]["end_us"], 3)
        self.assertEqual(events[1]["recovery_us"], 4)
        self.assertIsNone(events[2]["end_us"])

    def test_gap_without_observed_recovery(self):
        data = [frame(1, (1, "FALL", False)), frame(2, (1, "FALL", True)),
                frame(3, (1, "FALL", False)), frame(4, (1, "NORMAL", False))]
        event, = extract_events(data)
        self.assertEqual(event["observed_segments"], [[1, 1], [3, 3]])
        self.assertIsNone(event["recovery_us"])

    def test_presence_pass_fail_unreviewed(self):
        result = score(label(expected=[{"type": "FALL"}]), extract_events([frame(1, (1, "FALL", False))]), 100, "")
        self.assertEqual(result["status"], "PASS")
        self.assertIsNone(result["metrics"]["FALL"]["fp"])
        self.assertEqual(score(label(expected=[{"type": "FALL"}]), [], 100, "")["status"], "FAIL")
        self.assertEqual(score(template(row()), [], 100, "")["status"], "NOT_EVALUABLE")

    def test_forbidden_without_negative_and_valid_negative(self):
        data = extract_events([frame(1, (1, "FALL", False))])
        self.assertEqual(score(label(forbidden=["FALL"]), data, 100, "")["status"], "NOT_EVALUABLE")
        result = score(label(forbidden=["FALL"], negative_windows=[
            {"type": "FALL", "start_us": 0, "end_us": 4}]), data, 100, "")
        self.assertEqual(result["status"], "FAIL")
        self.assertEqual(result["metrics"]["FALL"]["fp"], 1)

    def test_scenario_false_alarm_cannot_supply_positive_and_unknown_is_retained(self):
        negatives = [{"type": "FALL", "start_us": 0, "end_us": 4}]
        annotation = label(expected=[{"type": "FALL"}], negative_windows=negatives)
        events = extract_events([frame(1, (1, "FALL", False)), frame(2, (1, "NORMAL", False)),
                                 frame(10, (1, "FALL", False))])
        counts = score(annotation, events[:1], 100, "")["metrics"]["FALL"]
        self.assertEqual((counts["tp"], counts["fp"], counts["fn"]), (0, 1, 1))
        counts = score(label(negative_windows=negatives), events, 100, "")["metrics"]["FALL"]
        self.assertEqual((counts["fp"], counts["unclassified_detections"]), (1, 1))

    def test_same_augmented_pcr_with_different_profiles_is_not_deduplicated(self):
        base = row(source_type="augmented", annotation_level="scenario", status="NOT_EVALUABLE")
        configured = [{**base, "scenario_id": f"case-{index}", "config": {"sha256": letter*64}}
                      for index, letter in enumerate("aab")]
        summary = summarize(configured)["augmented_only"]
        self.assertEqual(summary["scenarios"], 2)
        self.assertEqual(summary["unique_sources"], 1)
        self.assertEqual(summary["unique_files"], 1)

    def test_temporal_one_to_one_and_latency(self):
        events = extract_events([frame(30, (1, "FALL", False)), frame(40, (1, "NORMAL", False))])
        result = score(label("event", expected=[expected(10), expected(22)]), events, 100, "")
        self.assertEqual(result["status"], "FAIL")
        self.assertEqual(result["metrics"]["FALL"]["tp"], 1)
        self.assertEqual(result["metrics"]["FALL"]["fn"], 1)
        self.assertEqual(len(result["matches"]), 1)
        self.assertEqual(result["matches"][0]["observed_duration_us"], 10)
        self.assertIn(result["matches"][0]["latency_us"], (8, 20))

    def test_truncated_timing_and_ambiguous_people(self):
        self.assertEqual(score(label("event", expected=[expected(80)]), [], 100, "")["status"], "NOT_EVALUABLE")
        self.assertEqual(score(label("event", expected=[expected(10)], person_scope="multiple"), [], 100, "")["status"],
                         "NOT_EVALUABLE")
        events = extract_events([frame(25, (1, "FALL", False))])
        self.assertEqual(score(label("event", expected=[expected(10)]), events, 100, "", {1, 2})["status"],
                         "NOT_EVALUABLE")

    def test_aggregation_counts_and_null_denominators(self):
        result = score(label(expected=[{"type": "FALL"}]), [], 100, "")
        raw = {**row(), "annotation_level": "scenario", **result}
        processed = {**raw, "scenario_id": "processed", "source_type": "real_processed", "source_relation": "confirmed"}
        augmented = {**raw, "scenario_id": "augmented", "source_type": "augmented", "status": "NOT_EVALUABLE"}
        result = summarize([raw, processed, augmented])
        self.assertEqual(result["real_only"]["scenarios"], 1)
        self.assertEqual(result["augmented_only"]["scenarios"], 1)
        self.assertEqual(result["combined"]["scenarios"], 2)
        self.assertIsNone(result["real_only"]["events"]["scenario"]["IMMOBILE"]["precision"])
        self.assertIsNone(result["augmented_mean_of_source_pass_rates"])

    def test_schema_time_and_review(self):
        validate_annotation(label("event", expected=[expected(20)]), row())
        with self.assertRaisesRegex(ValueError, "outside"):
            validate_annotation(label("event", expected=[expected(100)]), row())
        with self.assertRaisesRegex(ValueError, "reviewed"):
            validate_annotation(label(review_status="unreviewed"), row())
        with self.assertRaisesRegex(ValueError, "matching, reviewed provenance"):
            validate_annotation(label(source_type="augmented"), row(source_type="augmented"))


@unittest.skipUnless(os.getenv("ELEVSAFE_PCR_READER"), "set ELEVSAFE_PCR_READER for PCR integration")
class DatasetTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.reader = load_reader(os.environ["ELEVSAFE_PCR_READER"])
        self.pcr = self.root / "20261001/raw/synthetic.pcr"
        synthetic_pcr(self.pcr)
        self.manifest = collect(self.root, self.reader)
        self.entries = validate_manifest(self.manifest, self.root)

    def test_exact_copy_and_unconfirmed_processed(self):
        copy = self.root / "20261001/processed/synthetic.pcr"
        copy.parent.mkdir()
        copy.write_bytes(self.pcr.read_bytes())
        result = collect(self.root, self.reader)
        self.assertEqual(len(result["entries"]), 4)
        self.assertEqual(result["unique_file_sha256"], 1)
        aliases = [r for r in result["entries"] if r["source_type"] == "real_processed"]
        self.assertTrue(all(r["source_relation"] == "exact_copy" and r["duplicate_of"] for r in aliases))
        # File timestamp changes the file identity without proving lineage.
        copy.write_bytes(copy.read_bytes()[:8] + struct.pack("<Q", 1) + copy.read_bytes()[16:])
        result = collect(self.root, self.reader)
        self.assertTrue(all(r["source_relation"] == "candidate" for r in result["entries"]
                            if r["source_type"] == "real_processed"))

    def test_ev_inventory_classifies_processed_candidates_and_renamed_copies(self):
        raw = self.root / "20261128/raw/EV_s4-4_t03.pcr"
        synthetic_pcr(raw)
        raw.write_bytes(raw.read_bytes()[:8] + struct.pack("<Q", 1) + raw.read_bytes()[16:])
        processed = raw.parent.parent / "processed" / raw.name
        processed.parent.mkdir()
        renamed = processed.with_name("renamed.pcr")
        renamed.write_bytes(raw.read_bytes())
        processed.write_bytes(raw.read_bytes()[:8] + struct.pack("<Q", 2) + raw.read_bytes()[16:])
        records = collect(self.root, self.reader)["entries"]
        self.assertEqual(len(records), 8)
        for item in records:
            name = Path(item["pcr"]).name
            self.assertEqual(item["split"], "unassigned" if name == "synthetic.pcr" else "test")
            if item["pcr"] == processed.relative_to(self.root).as_posix():
                self.assertTrue(item["lineage_review"])

    def test_artifacts_csv_roundtrip_duplicate_id_and_split(self):
        self.assertEqual({r["session_id"] for r in self.entries.values()}, {3, 8})
        self.assertTrue(all(r["empty_frames"] == 1 and r["last_us"] == 83_000 for r in self.entries.values()))
        write_templates(self.entries.values(), self.root / "blank.json", self.root / "blank.csv")
        import_templates(self.root / "blank.csv", self.root / "converted.json", self.entries)
        self.assertEqual(read_json(self.root / "blank.json"), read_json(self.root / "converted.json"))
        copied = dict(self.manifest["entries"][0])
        self.manifest["entries"].append(copied)
        with self.assertRaisesRegex(ValueError, "duplicate"):
            validate_manifest(self.manifest, self.root)
        copied["scenario_id"] = "another"
        self.manifest["entries"][0]["split"], copied["split"] = "development", "test"
        with self.assertRaisesRegex(ValueError, "crosses"):
            validate_manifest(self.manifest, self.root)

    def test_bad_compressed_file_is_reported(self):
        self.pcr.write_bytes(self.pcr.read_bytes()[:-1] + b"")
        bad = collect(self.root, self.reader)
        self.assertEqual(len(bad["errors"]), 1)
        self.assertFalse(bad["entries"])

    def test_nonfinite_input_point_is_rejected_before_runner(self):
        session = self.reader.load(self.pcr).sessions[0]
        session.frames[1].points[0].x = float("nan")
        with tempfile.TemporaryFile() as stream, self.assertRaisesRegex(ValueError, "non-finite.*14"):
            write_session_input(self.reader, session, stream)

    @unittest.skipUnless(os.getenv("ELEVSAFE_EVALUATION_RUNNER"), "set ELEVSAFE_EVALUATION_RUNNER")
    def test_cli_final_runs_only_after_explicit_holdout_request(self):
        self.pcr.rename(self.pcr.with_name("EV_fixture.pcr"))
        manifest = collect(self.root, self.reader)
        cfg = Path(__file__).resolve().parents[3] / "backend/tests/data/signal_integration.cfg"
        for entry in manifest["entries"]:
            entry.update(config={"path": str(cfg), "sha256": hashlib.sha256(cfg.read_bytes()).hexdigest()})
        path = self.root / "manifest.json"
        write_json(path, manifest)
        command = [sys.executable, "-B", str(Path(__file__).resolve().parents[1] / "evaluation.py"),
                   "run", "--manifest", str(path), "--runner", os.environ["ELEVSAFE_EVALUATION_RUNNER"],
                   "--analysis", "--cohort", "all"]
        blocked = self.root / "blocked"
        denied = subprocess.run([*command, "--output", str(blocked)], capture_output=True, text=True)
        self.assertEqual(denied.returncode, 2, denied.stderr)
        self.assertIn("EV_/test", denied.stderr)
        self.assertFalse(blocked.exists())
        output = self.root / "final"
        final = subprocess.run([*command, "--purpose", "final", "--split", "test", "--output", str(output)],
                               capture_output=True, text=True)
        self.assertEqual(final.returncode, 0, final.stderr)
        metadata = read_json(output / "run-metadata.json")
        self.assertEqual(metadata["selected_splits"], ["test"])
        self.assertEqual(metadata["processed_scenarios"], 2)
        self.assertEqual(read_json(output / "evaluation-summary.json")["scope"], "test")

    @unittest.skipUnless(os.getenv("ELEVSAFE_EVALUATION_RUNNER"), "set ELEVSAFE_EVALUATION_RUNNER")
    def test_runner_timing_repeatability_and_cli_errors(self):
        cfg = Path(__file__).resolve().parents[3] / "backend/tests/data/signal_integration.cfg"
        asset = {"path": str(cfg), "sha256": hashlib.sha256(cfg.read_bytes()).hexdigest()}
        for item in self.manifest["entries"]:
            item.update(config=asset, environment_status="verified")
        manifest_path = self.root / "manifest.json"
        self.manifest["data_root"] = "."
        write_json(manifest_path, self.manifest)
        command = [sys.executable, "-B", str(Path(__file__).resolve().parents[1] / "evaluation.py"),
                   "run", "--manifest", str(manifest_path),
                   "--runner", os.environ["ELEVSAFE_EVALUATION_RUNNER"]]
        runs = []
        for name in ("first", "second"):
            process = subprocess.run([*command, "--output", str(self.root/name)], capture_output=True, text=True)
            self.assertEqual(process.returncode, 0, process.stderr)
            frames = [json.loads(line) for line in (self.root/name/"frame-results.jsonl").read_text().splitlines()]
            self.assertEqual([f["timestamp_us"] for f in frames], [0, 83_000, 0, 83_000])
            self.assertEqual([f["delta_us"] for f in frames], [19, 83_000, 19, 83_000])
            self.assertEqual([f["point_count"] for f in frames], [0, 1, 0, 1])
            self.assertEqual([f["c_processed_frames"] for f in frames], [1, 2, 1, 2])
            self.assertTrue(all(f["c_tracks"] == [] and f["c_door_request"] is None for f in frames))
            for item in frames:
                del item["processing_us"], item["run_id"]
            runs.append(frames)
        self.assertEqual(*runs)

        # Each failure is RUN_ERROR, with no guessed product output.
        for name, kwargs in [
            ("missing-cfg", {"config": {**asset, "path": str(self.root/"missing.cfg")}}),
            ("missing-map", {"background": {**asset, "path": str(self.root/"missing.csv")}}),
            ("bad-session", {"session_id": 12}),
            ("bad-pcr", {"pcr": "missing.pcr"}),
        ]:
            current = {**self.manifest, "entries": [{**self.manifest["entries"][0], **kwargs}]}
            write_json(manifest_path, current)
            process = subprocess.run([*command, "--output", str(self.root/name)], capture_output=True, text=True)
            self.assertEqual(process.returncode, 1, process.stderr)
            result, = read_json(self.root/name/"scenario-results.json")
            self.assertEqual(result["status"], "RUN_ERROR")
            self.assertEqual(result["frames"], 0)
