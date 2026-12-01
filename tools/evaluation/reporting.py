"""Offline CSV, JSON and HTML views over the same evaluation results."""

import csv
import html
from pathlib import Path

from dataset import SPLITS, write_json
from scoring import STATUSES, summarize

FIELDS = ("scenario_id", "source_session_id", "pcr", "pcr_sha256", "session_id", "source_type",
          "split", "lineage_review", "annotation_level", "status", "reason", "frames", "observed_fall",
          "observed_immobile")


def report(directory, rows, metadata):
    directory = Path(directory)
    by_split = {split: [row for row in rows if row.get("split", "unassigned") == split] for split in sorted(SPLITS)}
    non_test = [row for row in rows if row.get("split") != "test"]
    mixed = bool(non_test and by_split["test"])
    summary = summarize(non_test if mixed else rows)
    summary["scope"] = "test" if by_split["test"] and not mixed else "non_test"
    summary["by_split"] = {split: summarize(group) for split, group in by_split.items()}
    write_json(directory / "scenario-results.json", rows)
    write_json(directory / "evaluation-summary.json", summary)
    write_json(directory / "run-metadata.json", metadata)
    with (directory / "scenario-results.csv").open("w", encoding="utf-8-sig", newline="") as stream:
        writer = csv.DictWriter(stream, FIELDS, extrasaction="ignore")
        writer.writeheader()
        writer.writerows(rows)
    emit_html(directory / "evaluation-report.html", rows, summary, metadata)


def table(headers, rows):
    headings = "".join(f"<th>{html.escape(str(value))}</th>" for value in headers)
    rendered = ["<tr>" + "".join(f"<td>{html.escape(str(value)) if value is not None else '—'}</td>"
                                for value in row) + "</tr>" for row in rows]
    return f"<table><thead><tr>{headings}</tr></thead><tbody>{''.join(rendered)}</tbody></table>"


def rate(value):
    return f"{value:.1%}" if value is not None else None


def emit_html(path, rows, summary, metadata):
    groups = ("real_only", "augmented_only", "combined", "real_raw",
              "real_processed_diagnostic", "all_input_attempts")
    versions = sorted({row["product_git_sha"] for row in rows if row["product_git_sha"]})
    environment = sorted({(row["config"]["path"] if row["config"] else None,
                           row["background"]["path"] if row["background"] else None)
                          for row in rows}, key=str)
    sections = [
        "<h1>ElevSafe 오프라인 평가</h1>",
        "<p>실제 PCR의 프레임별 A/B/C 결과를 채점합니다. 검토하지 않은 정답은 평가에서 제외합니다. "
        "Combined는 실제와 합성의 혼합 시험입니다. ‘—’는 미산출입니다.</p>",
        "<h2>실행 기준</h2>",
        table(("항목", "값"), [
            ("실행 목적", metadata.get("purpose")),
            ("선택 분할", ", ".join(metadata.get("selected_splits", [])) or None),
            ("선택 / 처리 시나리오", f"{metadata.get('selected_scenarios', len(rows))} / "
                                 f"{metadata.get('processed_scenarios', sum(bool(row['frames']) for row in rows))}"),
            ("제품 Git SHA", ", ".join(versions) or None),
            ("실행 파일 SHA256", metadata.get("runner_sha256")),
            ("Dataset SHA256", metadata.get("manifest_sha256")),
            ("정답 SHA256", metadata.get("annotations_sha256")),
            ("시도한 파일 / 세션 레코드", f"{len({row['pcr_sha256'] for row in rows})} / {len(rows)}"),
            ("실제로 처리한 파일 / 세션 레코드",
             f"{len({row['pcr_sha256'] for row in rows if row['frames']})} / {sum(bool(row['frames']) for row in rows)}"),
        ]),
        table(("Config", "Background Map"), environment),
        "<h2>데이터 구분별 결과</h2>",
        f"<p>요약 범위: {summary['scope']}. 분할별 결과는 아래 표에서 확인할 수 있습니다.</p>",
        table(("그룹", "세션", "원본 그룹", *STATUSES, "성공률"),
              ((name, summary[name]["scenarios"], summary[name]["unique_sources"],
                *(summary[name]["statuses"][key] for key in STATUSES), rate(summary[name]["pass_rate"]))
               for name in groups)),
        "<h2>분할별 결과</h2>",
        table(("분할", "그룹", "세션", "원본 그룹", *STATUSES),
              ((split, group, counts["scenarios"], counts["unique_sources"],
                *(counts["statuses"][status] for status in STATUSES))
               for split, cohorts in summary["by_split"].items()
               for group in ("real_only", "augmented_only", "combined")
               for counts in (cohorts[group],))),
        "<h2>사건별 지표</h2>",
        table(("그룹", "정답 단위", "사건", "TP", "FP", "FN", "Precision", "Recall", "F1", "지연 중앙값 (µs)"),
              ((name, level, event, value["tp"], value["fp"], value["fn"], rate(value["precision"]),
                rate(value["recall"]), rate(value["f1"]), (value["latency_us"] or {}).get("median"))
               for name in groups[:3] for level, data in summary[name]["events"].items()
               for event, value in data.items())),
        "<h2>세션별 결과</h2>",
        table(("시나리오", "분할", "계보", "PCR", "세션", "프레임", "관측 FALL", "관측 IMMOBILE", "결과", "사유"),
              ((row["scenario_id"], row.get("split"), "검토 필요" if row.get("lineage_review") else None,
                row["pcr"], row["session_id"], row["frames"], row["observed_fall"],
                row["observed_immobile"], row["status"], row["reason"]) for row in rows)),
        "<h2>확인된 불일치</h2>",
        table(("시나리오", "FP / FN", "사건", "관측·정답 시각 (µs)"),
              ((row["scenario_id"], kind, event["type"], event.get("start_us"))
               for row in rows for kind, key in (("FP", "false_positives"), ("FN", "missed"))
               for event in row.get(key, []))),
        "<h2>범위</h2><p>오프라인 C 문 요청은 A의 적용 결과가 아닙니다. "
        "TCP 수신 시각, Dashboard 표시 및 실제 문 동작은 이 표에서 평가하지 않습니다.</p>",
    ]
    page = """<!doctype html><html lang="ko"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ElevSafe 오프라인 평가</title><style>
body{font:16px system-ui,sans-serif;margin:2rem;color:#182434}table{border-collapse:collapse;margin-block:1rem 2rem}
th,td{padding:.45rem .65rem;border:1px solid #ccd6df;text-align:left;overflow-wrap:anywhere}
th{background:#e6eef5}h2{margin-top:2.5rem}tr:nth-child(even){background:#f6f8fb}
</style><main>""" + "\n".join(sections) + "</main></html>\n"
    Path(path).write_text(page, encoding="utf-8")
