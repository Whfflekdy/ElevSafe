"""Evaluate existing product output. This module does not classify sensor samples."""

from collections import Counter, defaultdict
from statistics import mean, median

from annotations import EVENTS

STATUSES = ("PASS", "FAIL", "NOT_EVALUABLE", "RUN_ERROR")


def extract_events(frames):
    events, active = [], {}
    previously_observed = {}
    for frame in frames:
        timestamp = frame["timestamp_us"]
        observed = {track["id"]: track["safety"] for track in frame["c_tracks"] if not track["lost"]}
        for track_id, event in list(active.items()):
            if track_id not in observed:
                event["gap"] = True
            elif observed[track_id] != event["type"]:
                if not event["gap"]:
                    event["end_us"] = timestamp
                    if observed[track_id] == "NORMAL":
                        event["recovery_us"] = timestamp
                del active[track_id]
        for track_id, safety in observed.items():
            if safety not in EVENTS:
                continue
            if track_id not in active:
                event = {"event_id": len(events) + 1, "track_id": track_id, "type": safety,
                         "start_us": timestamp, "end_us": None, "recovery_us": None,
                         "observed_segments": [[timestamp, timestamp]], "gap": False}
                events.append(event)
                active[track_id] = event
            else:
                event = active[track_id]
                previous = event["observed_segments"][-1]
                if previously_observed.get(track_id) == safety:
                    previous[1] = timestamp
                else:
                    event["observed_segments"].append([timestamp, timestamp])
        previously_observed = observed
    return events


def reviewed(item):
    return item.get("review_status", "reviewed") == "reviewed"


def covered(event, windows):
    return any(start <= window["end_us"] and window["start_us"] <= end
               for start, end in event["observed_segments"] for window in windows)


def match_events(labels, detections, person_scope, bindings):
    """Maximum-cardinality one-to-one matching, nearest onset used for stable ordering."""
    choices = {}
    for index, item in enumerate(labels):
        start = item["start_us"]
        tolerance = item["uncertainty_us"]
        low = start + item.get("delay_min_us", 0) - tolerance
        high = start + item["delay_max_us"] + tolerance
        track = bindings.get(item.get("person_id"))
        pool = [i for i, event in enumerate(detections)
                if low <= event["start_us"] <= high and
                (person_scope == "single" or event["track_id"] == track)]
        choices[index] = sorted(pool, key=lambda i: (abs(detections[i]["start_us"] - start), i))
    owner = {}

    def assign(index, visited):
        for candidate in choices[index]:
            if candidate in visited:
                continue
            visited.add(candidate)
            if candidate not in owner or assign(owner[candidate], visited):
                owner[candidate] = index
                return True
        return False

    for index in sorted(choices, key=lambda i: (len(choices[i]), i)):
        assign(index, set())
    return {index: candidate for candidate, index in owner.items()}


def metric(tp, fp, fn, unknown, **details):
    return {"tp": tp, "fp": fp, "fn": fn, "unclassified_detections": unknown, **details}


def score(label, events, last_us, product_sha, observed_track_ids=None):
    if not label or not label["evaluable"] or label["review_status"] != "reviewed":
        return {"status": "NOT_EVALUABLE", "reason": (label or {}).get("reason") or "no reviewed annotation",
                "metrics": {}, "matches": [], "false_positives": [], "missed": []}
    scope = label.get("person_scope", "unknown")
    if scope == "single" and len(observed_track_ids or {e["track_id"] for e in events}) > 1:
        scope = "unknown"
    bindings = {item["person_id"]: item["track_id"] for item in label.get("identity_bindings", [])
                if item["product_git_sha"] == product_sha and reviewed(item)}
    details = {"metrics": {}, "matches": [], "false_positives": [], "missed": []}
    missing = []
    if any(not reviewed(e) for e in label["expected"]):
        missing.append("unreviewed expected event")
    for name in EVENTS:
        positives = [e for e in label["expected"] if e["type"] == name and reviewed(e)]
        negatives = [w for w in label["negative_windows"] if w["type"] == name and reviewed(w)]
        detections = [e for e in events if e["type"] == name]
        if name in label["forbidden"] and not negatives:
            missing.append(f"{name} forbidden without reviewed negative coverage")
        fp_indices = set()
        unknown = 0
        if label["annotation_level"] == "scenario":
            if negatives:
                fp_indices = {i for i, event in enumerate(detections) if covered(event, negatives)}
            outside_negatives = len(detections) - len(fp_indices)
            present = bool(positives and outside_negatives)
            if positives and not present:
                details["missed"].append({"type": name, "unit": "scenario"})
            unknown = int(outside_negatives > int(present))
            details["metrics"][name] = metric(int(present) if positives else None,
                                              int(bool(fp_indices)) if negatives else None,
                                              int(bool(positives and not present)) if positives else None, unknown)
        else:
            eligible = [item for item in positives if scope == "single" or item.get("person_id") in bindings]
            ambiguous = len(eligible) != len(positives)
            if ambiguous:
                missing.append(f"{name} person identity not resolved")
            matched = match_events(eligible, detections, scope, bindings)
            unmatched = set(range(len(detections))) - set(matched.values())
            for label_index, event_index in matched.items():
                item, result = eligible[label_index], detections[event_index]
                details["matches"].append({
                    "type": name, "person_id": item.get("person_id"), "event_id": result["event_id"],
                    "track_id": result["track_id"], "expected_start_us": item["start_us"],
                    "latency_us": result["start_us"] - item["start_us"],
                    "observed_duration_us": None if result["end_us"] is None else result["end_us"] - result["start_us"],
                    "recovery_delay_us": (result["recovery_us"] - item["recovery_us"]
                        if result["recovery_us"] is not None and "recovery_us" in item else None),
                })
            misses = 0
            for index, item in enumerate(eligible):
                if index in matched:
                    continue
                if last_us is None or item["start_us"] + item["delay_max_us"] + item["uncertainty_us"] > last_us:
                    missing.append(f"{name} detection window is cut by the end of the recording")
                    continue
                misses += 1
                details["missed"].append(item)
            # Negative coverage is global for the type. Other unmatched outputs
            # have no independent evidence of being false.
            fp_indices = {i for i in unmatched if covered(detections[i], negatives)}
            unknown = len(unmatched - fp_indices)
            known_positives = len(matched) + misses
            details["metrics"][name] = metric(len(matched) if known_positives else None,
                                              len(fp_indices) if negatives else None,
                                              misses if known_positives else None, unknown)
        details["false_positives"].extend(detections[i] for i in sorted(fp_indices))
    evaluated = any(value is not None for counts in details["metrics"].values()
                    for key, value in counts.items() if key != "unclassified_detections")
    if details["missed"] or details["false_positives"]:
        status = "FAIL"
    elif missing or not evaluated:
        status = "NOT_EVALUABLE"
    else:
        status = "PASS"
    return {"status": status, "reason": "; ".join(dict.fromkeys(missing)) or
            (None if evaluated else "no reviewed scoring condition"), **details}


def distribution(values):
    if not values:
        return None
    ordered = sorted(values)
    index = (95 * len(ordered) + 99) // 100 - 1
    return {"n": len(values), "mean": mean(values), "median": median(values), "p95": ordered[index],
            "minimum": ordered[0], "maximum": ordered[-1]}


def scores_by_level(rows):
    result = {}
    for level in ("scenario", "event"):
        cohort = [row for row in rows if row["annotation_level"] == level]
        result[level] = {}
        for name in EVENTS:
            measurements = [row["metrics"][name] for row in cohort if name in row.get("metrics", {}) and
                            row["status"] in {"PASS", "FAIL"}]
            stats = {}
            for key in ("tp", "fp", "fn"):
                known = [m[key] for m in measurements if m[key] is not None]
                stats[key] = sum(known) if known else None
            tp, fp, fn = (stats[k] for k in ("tp", "fp", "fn"))
            unknown = sum(m["unclassified_detections"] for m in measurements)
            complete = not unknown and fp is not None
            stats["precision"] = tp / (tp + fp) if complete and tp is not None and tp + fp else None
            stats["recall"] = tp / (tp + fn) if tp is not None and fn is not None and tp + fn else None
            stats["f1"] = (2 * tp / (2 * tp + fp + fn) if complete and tp is not None and fn is not None
                           and 2 * tp + fp + fn else None)
            stats["unclassified_detections"] = unknown
            matched = [match for row in cohort if row["status"] in {"PASS", "FAIL"}
                       for match in row.get("matches", []) if match["type"] == name]
            for key in ("latency_us", "observed_duration_us", "recovery_delay_us"):
                stats[key] = distribution([m[key] for m in matched if m[key] is not None])
            result[level][name] = stats
    return result


def summarize(rows):
    real = {}
    augmented = {}
    raw, processed = [], []
    independent_raw, independent_processed = set(), set()
    for row in sorted(rows, key=lambda r: (r["source_type"] != "real_raw", r["scenario_id"])):
        source = row["source_session_id"]
        kind = row["source_type"]
        if kind == "augmented":
            # Identical PCR inputs can represent different ROI sensitivity cases.
            profile = tuple((row.get(asset) or {}).get("sha256") for asset in ("config", "background"))
            augmented.setdefault((row["pcr_sha256"], row["session_id"], profile), row)
            continue
        if kind == "real_raw" and source not in independent_raw:
            raw.append(row)
            independent_raw.add(source)
        if kind == "real_processed" and source not in independent_processed:
            processed.append(row)
            independent_processed.add(source)
        # Unverified processed ancestry cannot safely increase the real denominator.
        if kind == "real_raw" or row["source_relation"] in {"confirmed", "exact_copy"}:
            real.setdefault(source, row)

    def group(items):
        counts = Counter(row["status"] for row in items)
        status = {key: counts[key] for key in STATUSES}
        evaluated = status["PASS"] + status["FAIL"]
        return {"scenarios": len(items), "unique_sources": len({r["source_session_id"] for r in items}),
                "unique_files": len({r["pcr_sha256"] for r in items}),
                "statuses": status, "evaluated_scenarios": evaluated,
                "pass_rate": status["PASS"] / evaluated if evaluated else None,
                "events": scores_by_level(items)}

    per_source = defaultdict(list)
    by_augmentation = defaultdict(list)
    eligible_augmented = list(augmented.values())
    for row in eligible_augmented:
        per_source[row["source_session_id"]].append(row)
        recipe = row.get("augmentation", {}).get("steps", [])
        for name in {step["type"] for step in recipe} or {"unspecified"}:
            by_augmentation[name].append(row)
    by_source = {key: group(value) for key, value in per_source.items()}
    return {
        "real_only": group(list(real.values())), "augmented_only": group(eligible_augmented),
        "combined": group(list(real.values()) + eligible_augmented),
        "real_raw": group(raw), "real_processed_diagnostic": group(processed),
        "all_input_attempts": group(rows),
        "augmented_by_source": by_source,
        "augmented_by_type": {key: group(value) for key, value in by_augmentation.items()},
        "augmented_mean_of_source_pass_rates": mean(rates) if
            (rates := [value["pass_rate"] for value in by_source.values() if value["pass_rate"] is not None]) else None,
    }
