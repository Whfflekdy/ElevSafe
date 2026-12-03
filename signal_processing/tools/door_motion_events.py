"""
door_motion_events.py
B 문짝 움직임 방식이 "문 움직임"으로 본 순간(OPENING/CLOSING 구간)마다,
문 위 상자에 들어온 움직이는 점이 어떤 모양인지 숫자로 비교하는 분석 도구 (12/1, 5차 녹화).

목적: 진짜 문 개폐와 오판(여러 명이 걷기, 머리 위 막대·팔)을 가르는 특징 찾기.
  - 진짜 문짝: 문 폭 전체에 넓게 퍼지고, 같은 방향으로 움직이고, 사람 덩어리와 떨어져 있을 것
  - 오판: 사람 머리·팔 위치에 좁게 몰리고, 사람 덩어리 바로 위에 있을 것

입력 (테이크 이름 T마다)
  --wide-dir/T.csv            : *_wide.cfg 로 돌린 점 CSV (좌표 변환만, 구역 제한·배경 제거 없음)
  --out-dir/T_door.csv        : 보통 설정(elevator_5th.cfg)으로 낸 B 문 상태
  --out-dir/T_clusters.csv    : 같은 실행의 덩어리 요약 (사람 위치)

이벤트: _door.csv 에서 OPENING/CLOSING 이 이어진 구간 하나.
        특징은 "구간 시작 9프레임 전 ~ 구간 끝" 의 문 위 상자 움직임 점으로 계산 (판단에 쓰인 window 포함)

출력 칸
  take, truth(real/false), ev, kind(처음 방향), start_s, dur_s
  n        : 움직임 점 수 (|도플러| ≥ 0.05, 문 위 상자)
  x_span   : x 10~90% 폭 [m]   (문 폭 0.88 m. 문짝이면 넓을 것)
  x_mid    : x 중앙값 [m]
  z_mid    : z 중앙값 [m]
  y_mid    : y 중앙값 [m]
  agree    : 도플러 부호가 다수 쪽과 같은 점 비율 (문짝이면 한 방향)
  near_p   : 같은 프레임 사람 덩어리 중심과 xy 거리 0.35 m 안에 있는 점 비율
  peak     : 10프레임 합 최대값 (판단 기준 on = 100)

사용 예 (signal_processing 폴더, .venv)
  python3 tools/door_motion_events.py --wide-dir data/output/probe5 \
      --out-dir data/output/to_C/20261128_recording_4 \
      --real S5-1_t01,S4-1_t03 --false S1-12_t01,EV_S1-12_t02 --save data/output/probe5/events.csv
"""
import argparse
import csv
import os

import numpy as np

BOX = (-0.60, 0.60, -0.18, 0.27, 1.80, 2.40)   # door_state.motion.* 기본값과 같음
MIN_DOP = 0.05
WINDOW = 10
NEAR_M = 0.35


def read_points(path):
    f, x, y, z, d = [], [], [], [], []
    with open(path, newline="") as fp:
        for r in csv.DictReader(fp):
            f.append(int(r["frame"]))
            x.append(float(r["x"])); y.append(float(r["y"])); z.append(float(r["z"]))
            d.append(float(r["doppler"]))
    f, x, y, z, d = map(np.array, (f, x, y, z, d))
    m = ((x >= BOX[0]) & (x <= BOX[1]) & (y >= BOX[2]) & (y <= BOX[3]) &
         (z >= BOX[4]) & (z <= BOX[5]) & (np.abs(d) >= MIN_DOP))
    return f[m], x[m], y[m], z[m], d[m]


def read_door(path):
    frames, times, states = [], [], []
    with open(path, newline="") as fp:
        for r in csv.DictReader(fp):
            frames.append(int(r["frame_id"]))
            times.append(int(r["timestamp_us"]) / 1e6)
            states.append(r["state"])
    t0 = times[0] if times else 0.0
    return frames, [t - t0 for t in times], states


def read_clusters(path):
    """프레임 → [(cx, cy), ...]. 덩어리 없는 프레임 줄은 건너뜀"""
    out = {}
    with open(path, newline="") as fp:
        for r in csv.DictReader(fp):
            if not r.get("cx"):
                continue
            out.setdefault(int(r["frame_id"]), []).append((float(r["cx"]), float(r["cy"])))
    return out


def events(states):
    """OPENING/CLOSING 이 이어진 구간 (시작 인덱스, 끝 인덱스 포함)"""
    ev, i, n = [], 0, len(states)
    while i < n:
        if states[i] in ("OPENING", "CLOSING"):
            j = i
            while j + 1 < n and states[j + 1] in ("OPENING", "CLOSING"):
                j += 1
            ev.append((i, j))
            i = j + 1
        else:
            i += 1
    return ev


def take_rows(take, truth, wide_dir, out_dir):
    wide = os.path.join(wide_dir, take + ".csv")
    door = os.path.join(out_dir, take + "_door.csv")
    clus = os.path.join(out_dir, take + "_clusters.csv")
    for p in (wide, door, clus):
        if not os.path.exists(p):
            print(f"[없음] {p}")
            return []
    pf, px, py, pz, pd = read_points(wide)
    frames, times, states = read_door(door)
    cl = read_clusters(clus)

    # 프레임별 움직임 점 수 → 10프레임 합 (peak 계산용)
    idx_of = {f: k for k, f in enumerate(frames)}
    per = np.zeros(len(frames))
    for f in pf:
        k = idx_of.get(int(f))
        if k is not None:
            per[k] += 1
    wsum = np.convolve(per, np.ones(WINDOW), mode="full")[:len(per)]

    rows = []
    for e, (a, b) in enumerate(events(states), 1):
        lo = max(0, a - (WINDOW - 1))
        fset = set(frames[lo:b + 1])
        m = np.array([int(f) in fset for f in pf], dtype=bool)
        n = int(m.sum())
        row = {"take": take, "truth": truth, "ev": e, "kind": states[a],
               "start_s": round(times[a], 1), "dur_s": round(times[b] - times[a] + 0.05, 2),
               "n": n, "peak": int(wsum[lo:b + 1].max()) if b >= lo else 0}
        if n:
            x, y, z, d, f = px[m], py[m], pz[m], pd[m], pf[m]
            pos = (d > 0).sum()
            near = 0
            for xi, yi, fi in zip(x, y, f):
                for cx, cy in cl.get(int(fi), []):
                    if (xi - cx) ** 2 + (yi - cy) ** 2 <= NEAR_M ** 2:
                        near += 1
                        break
            row.update({"x_span": round(float(np.percentile(x, 90) - np.percentile(x, 10)), 2),
                        "x_mid": round(float(np.median(x)), 2),
                        "y_mid": round(float(np.median(y)), 2),
                        "z_mid": round(float(np.median(z)), 2),
                        "agree": round(max(pos, n - pos) / n, 2),
                        "near_p": round(near / n, 2)})
        rows.append(row)
    return rows


COLS = ["take", "truth", "ev", "kind", "start_s", "dur_s", "n", "peak",
        "x_span", "x_mid", "y_mid", "z_mid", "agree", "near_p"]
FEATS = ["dur_s", "n", "peak", "x_span", "z_mid", "agree", "near_p"]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wide-dir", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--real", default="", help="진짜 문 개폐 테이크 (쉼표)")
    ap.add_argument("--false", dest="false_", default="", help="닫힌 문 테이크 (모든 이벤트가 오판)")
    ap.add_argument("--save", help="이벤트 표 CSV 저장 경로")
    a = ap.parse_args()

    rows = []
    for truth, names in (("real", a.real), ("false", a.false_)):
        for t in [s.strip() for s in names.split(",") if s.strip()]:
            rows += take_rows(t, truth, a.wide_dir, a.out_dir)

    w = {c: max(len(c), *(len(str(r.get(c, ""))) for r in rows)) if rows else len(c) for c in COLS}
    print("  ".join(c.ljust(w[c]) for c in COLS))
    for r in rows:
        print("  ".join(str(r.get(c, "")).ljust(w[c]) for c in COLS))

    print("\n[요약] 중앙값 (진짜 vs 오판)")
    print("  " + "  ".join(f"{c:>7}" for c in ["group", "events"] + FEATS))
    for g in ("real", "false"):
        gr = [r for r in rows if r["truth"] == g and r.get("n")]
        vals = [f"{np.median([r[c] for r in gr]):7.2f}" if gr else "      -" for c in FEATS]
        print("  " + f"{g:>7}  {len(gr):>7}  " + "  ".join(vals))

    if a.save:
        os.makedirs(os.path.dirname(a.save) or ".", exist_ok=True)
        with open(a.save, "w", newline="") as fp:
            wr = csv.DictWriter(fp, fieldnames=COLS)
            wr.writeheader()
            wr.writerows(rows)
        print(f"\n저장: {a.save}")


if __name__ == "__main__":
    main()
