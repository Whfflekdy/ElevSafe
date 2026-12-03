"""
door_passage_compare.py
문 상태 (2-1) 사람 통과 바로잡기를 켰을 때와 껐을 때를 장면마다 비교한다 (12/2).

같은 cfg 를 두 번 돌린다: door_state.passage_enable = 0 을 붙인 임시 cfg(끔) / = 1 을 붙인 임시 cfg(켬).
cfg 에 이미 켜져 있어도 마지막 줄이 이기므로 끔/켬이 정확히 나뉜다.
임시 cfg 는 원래 cfg 옆에 만들었다가 끝나면 지운다 (배경 맵 상대 경로가 그대로 맞도록).

출력: 결과가 달라진 장면만 한 줄씩
  전환 수 (끔 → 켬), OPEN 프레임 수 (끔 → 켬), 처음 OPEN 이 된 시각 (끔 → 켬, 초)
  닫힌 문 장면에서 OPEN 이 새로 생기면 오판, 시작 때 열린 문 장면에서 빨리 OPEN 이 되면 개선.

사용 예 (signal_processing 폴더, .venv 켠 상태):
  python3 tools/door_passage_compare.py --cfg config/elevator_6th.cfg --raw ../data/raw/elevator6
"""
import argparse
import csv
import glob
import os
import subprocess
import tempfile


def door_summary(path):
    """문 상태 CSV → (전환 수, OPEN 프레임 수, 처음 OPEN 시각[s] 또는 None)"""
    with open(path, newline="") as f:
        rows = list(csv.DictReader(f))
    if not rows:
        return 0, 0, None
    t0 = int(rows[0]["timestamp_us"])
    trans, opens, first_open, prev = 0, 0, None, "UNKNOWN"
    for r in rows:
        s = r["state"]
        if prev != "UNKNOWN" and s != prev:
            trans += 1
        if s == "OPEN":
            opens += 1
            if first_open is None:
                first_open = (int(r["timestamp_us"]) - t0) / 1e6
        prev = s
    return trans, opens, first_open


def run(binary, cfg, inp, out):
    subprocess.run([binary, cfg, inp, out], check=True, stdout=subprocess.DEVNULL)
    base = out[:-4] if out.endswith(".csv") else out
    return door_summary(base + "_door.csv")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cfg", required=True)
    ap.add_argument("--raw", required=True, help="원시 CSV 폴더 (장면마다 .csv)")
    ap.add_argument("--bin", default="build/radar_pipeline")
    args = ap.parse_args()

    with open(args.cfg) as f:
        text = f.read()
    cfg_dir = os.path.dirname(os.path.abspath(args.cfg))

    def temp_cfg(value):
        # cfg 에 이미 passage_enable 이 있어도 마지막 줄이 이기므로 끔/켬을 명시적으로 붙인다
        fd, path = tempfile.mkstemp(suffix=".cfg", prefix="_passage_tmp_", dir=cfg_dir)
        with os.fdopen(fd, "w") as f:
            f.write(text + f"\n# door_passage_compare.py 임시\ndoor_state.passage_enable = {value}\n")
        return path

    off_cfg, cross_cfg = temp_cfg(0), temp_cfg(1)

    files = sorted(glob.glob(os.path.join(args.raw, "*.csv")))
    changed, total = [], 0
    try:
        with tempfile.TemporaryDirectory() as tmp:
            for i, inp in enumerate(files, 1):
                name = os.path.splitext(os.path.basename(inp))[0]
                print(f"\r{i}/{len(files)} {name:30s}", end="", flush=True)
                off = run(args.bin, off_cfg, inp, os.path.join(tmp, name + "_off.csv"))
                on = run(args.bin, cross_cfg, inp, os.path.join(tmp, name + "_on.csv"))
                total += 1
                if off != on:
                    changed.append((name, off, on))
    finally:
        os.remove(off_cfg)
        os.remove(cross_cfg)

    print(f"\r전체 {total}개 중 달라진 장면 {len(changed)}개" + " " * 30)
    fmt = lambda v: "-" if v is None else f"{v:.1f}"
    for name, off, on in changed:
        print(f"  {name:28s} 전환 {off[0]}→{on[0]}  OPEN프레임 {off[1]}→{on[1]}  "
              f"처음OPEN {fmt(off[2])}→{fmt(on[2])}s")


if __name__ == "__main__":
    main()
