"""
split_eval.py
봉우리 분할(peak_split.*) 값을 바꿔 가며 "프레임마다 잡힌 사람 덩어리 수"가 실제 인원과 맞는지 비교한다 (12/1, 5차).

- 여러 명 장면(--multi): 덩어리 수가 실제 인원과 같은 프레임 비율(맞음)이 올라가야 함
- 1명 장면(--single): 덩어리가 2개 이상인 프레임 비율(쪼개짐)이 늘면 안 됨

덩어리 수는 _clusters.csv 에서 zone 이 CABIN·DOOR 인 덩어리만 센다 (HALL 제외).
테이크 앞 --skip 초는 자리 잡는 시간이라 뺀다.

설정 조합마다 --base-cfg 를 복사하고 맨 뒤에 peak_split 줄을 붙인 임시 cfg 를 config/ 에 만들어 쓴 뒤 지운다
(같은 키가 두 번 있으면 뒤의 값이 쓰임. 배경 맵 상대 경로 때문에 config/ 안에 둠).

사용 예 (signal_processing 폴더, .venv)
  python3 tools/split_eval.py --base-cfg config/elevator_5th.cfg --raw-dir data/raw/elevator5 \
      --work-dir data/output/split5 \
      --multi S1-9_t01:3,S1-9_t02:4 --single S1-10_t01,S1-6_t02 \
      --combos "off;0.15,0.30;0.10,0.30;0.10,0.25"
  조합 형식: "off" 또는 "min_valley,min_distance[,min_height]"
  --detail 을 붙이면 테이크별 값도 출력
"""
import argparse
import csv
import os
import subprocess
from collections import defaultdict


def count_per_frame(clusters_csv, skip_s):
    """프레임별 CABIN·DOOR 덩어리 수와 나뉜 덩어리(maybe_merged) 수"""
    n = defaultdict(int)
    merged = 0
    t0 = None
    order = []
    with open(clusters_csv, newline="") as fp:
        for r in csv.DictReader(fp):
            f = int(r["frame_id"])
            t = int(r["timestamp_us"]) / 1e6
            if t0 is None:
                t0 = t
            if t - t0 < skip_s:
                continue
            if f not in n:
                n[f] = 0
                order.append(f)
            if r.get("cx") and r.get("zone") in ("CABIN", "DOOR"):
                n[f] += 1
                if r.get("maybe_merged") == "1":
                    merged += 1
    return [n[f] for f in order], merged


def run(pipeline, cfg, raw, out):
    r = subprocess.run([pipeline, cfg, raw, out], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    if r.returncode != 0:
        print(f"[실패] {raw}: {r.stderr.strip()[:200]}")
        return False
    return True


def parse_combo(s):
    s = s.strip()
    if s == "off":
        return "off", None
    parts = [p.strip() for p in s.split(",")]
    lines = ["peak_split.enabled = 1",
             f"peak_split.min_valley = {parts[0]}",
             f"peak_split.min_distance = {parts[1]}"]
    if len(parts) > 2:
        lines.append(f"peak_split.min_height = {parts[2]}")
    return "v" + "_".join(parts), lines


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base-cfg", required=True)
    ap.add_argument("--raw-dir", required=True)
    ap.add_argument("--work-dir", required=True)
    ap.add_argument("--multi", default="", help="테이크:인원 (쉼표)")
    ap.add_argument("--single", default="", help="1명 테이크 (쉼표)")
    ap.add_argument("--combos", default="off;0.15,0.30;0.10,0.30;0.10,0.25;0.05,0.25")
    ap.add_argument("--skip", type=float, default=2.0)
    ap.add_argument("--pipeline", default="./build/radar_pipeline")
    ap.add_argument("--detail", action="store_true")
    a = ap.parse_args()

    multi = [(t.split(":")[0].strip(), int(t.split(":")[1])) for t in a.multi.split(",") if t.strip()]
    single = [t.strip() for t in a.single.split(",") if t.strip()]
    base_text = open(a.base_cfg).read()
    cfg_dir = os.path.dirname(a.base_cfg) or "."

    summary = []
    for combo in a.combos.split(";"):
        name, lines = parse_combo(combo)
        tmp_cfg = os.path.join(cfg_dir, f"_split_tmp_{name}.cfg")
        with open(tmp_cfg, "w") as fp:
            fp.write(base_text + "\n\n" + ("\n".join(lines) if lines else "peak_split.enabled = 0") + "\n")
        out_dir = os.path.join(a.work_dir, name)
        os.makedirs(out_dir, exist_ok=True)
        detail = []
        m_exact, m_err, s_over, merged_all = [], [], [], 0
        try:
            for take, people in multi + [(t, 1) for t in single]:
                raw = os.path.join(a.raw_dir, take + ".csv")
                out = os.path.join(out_dir, take + ".csv")
                if not os.path.exists(raw):
                    print(f"[없음] {raw}")
                    continue
                if not run(a.pipeline, tmp_cfg, raw, out):
                    continue
                counts, merged = count_per_frame(out[:-4] + "_clusters.csv", a.skip)
                merged_all += merged
                nf = len(counts) or 1
                exact = sum(c == people for c in counts) / nf
                over = sum(c > people for c in counts) / nf
                under = sum(c < people for c in counts) / nf
                mean = sum(counts) / nf
                detail.append((take, people, exact, over, under, mean))
                if people > 1:
                    m_exact.append(exact)
                    m_err.append(abs(mean - people))
                else:
                    s_over.append(over)
        finally:
            os.remove(tmp_cfg)
        avg = lambda v: sum(v) / len(v) if v else float("nan")
        summary.append((combo, avg(m_exact), avg(m_err), avg(s_over), max(s_over) if s_over else float("nan"), merged_all))
        if a.detail:
            print(f"\n== {combo}")
            print(f"  {'take':12s} 인원   맞음   많음   적음   평균")
            for take, p, e, o, u, m in detail:
                print(f"  {take:12s} {p:3d}  {e*100:5.1f}% {o*100:5.1f}% {u*100:5.1f}%  {m:4.2f}")

    print("\n[요약] 여러 명: 맞음 평균↑, |평균 덩어리 − 인원|↓ / 1명: 쪼개짐(2개 이상) 평균·최대↓")
    print(f"  {'조합':18s} 여러명맞음  인원오차  1명쪼개짐평균  1명쪼개짐최대  나눈덩어리")
    for combo, me, err, so, smax, mg in summary:
        print(f"  {combo:18s} {me*100:8.1f}%  {err:7.2f}  {so*100:11.1f}%  {smax*100:11.1f}%  {mg:9d}")


if __name__ == "__main__":
    main()
