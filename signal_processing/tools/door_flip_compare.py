"""
flip_compare.py  (확인용)
막대·팔 거르기(door_state.motion.max_flip)를 끔(0)/켬(0.3)으로 3·4·5·6차 조정용 장면을 돌려 문 상태를 비교한다.
끔/켬 모두 cfg 뒤에 값을 명시해서 덧붙인다 (cfg 에 이미 값이 있어도 마지막 줄이 이김).
출력: 결과가 달라진 장면만. 전환 수, OPEN 프레임 수 (끔 → 켬)
  - 막대·팔 장면(5차 S5-3·S5-4)에서 전환이 줄면 개선
  - 그 밖의 장면이 바뀌면 진짜 문을 건드린 것일 수 있으니 확인
실행 (signal_processing 폴더): python3 ~/Downloads/flip_compare.py
"""
import csv
import glob
import os
import subprocess
import tempfile

SETS = [("3차", "config/elevator_3rd.cfg", "data/raw/elevator3"),
        ("4차", "config/elevator_4th.cfg", "data/raw/elevator4"),
        ("5차", "config/elevator_5th.cfg", "data/raw/elevator5"),
        ("6차", "config/elevator_6th.cfg", "data/raw/elevator6")]
KEY, OFF, ON = "door_state.motion.max_flip", "0", "0.3"


def summary(door_csv):
    rows = list(csv.DictReader(open(door_csv)))
    trans, opens, prev = 0, 0, None
    for r in rows:
        if prev is not None and r["state"] != prev:
            trans += 1
        opens += r["state"] == "OPEN"
        prev = r["state"]
    return trans, opens


changed, total = [], 0
with tempfile.TemporaryDirectory() as tmp:
    for tag, cfg, raw in SETS:
        if not os.path.exists(cfg):
            continue
        text = open(cfg).read()
        paths = {}
        for name, val in (("off", OFF), ("on", ON)):
            fd, p = tempfile.mkstemp(suffix=".cfg", prefix="_flip_tmp_", dir=os.path.dirname(cfg))
            with os.fdopen(fd, "w") as f:
                f.write(text + f"\n# flip_compare.py 임시\n{KEY} = {val}\n")
            paths[name] = p
        try:
            files = [q for q in sorted(glob.glob(os.path.join(raw, "*.csv")))
                     if not os.path.basename(q).startswith("EV_")]
            for i, inp in enumerate(files, 1):
                take = os.path.splitext(os.path.basename(inp))[0]
                print(f"\r{tag} {i}/{len(files)} {take:20s}", end="", flush=True)
                res = {}
                for name in ("off", "on"):
                    out = os.path.join(tmp, f"{tag}_{take}_{name}.csv")
                    subprocess.run(["./build/radar_pipeline", paths[name], inp, out], check=True,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    res[name] = summary(out[:-4] + "_door.csv")
                total += 1
                if res["off"] != res["on"]:
                    changed.append((tag, take, res["off"], res["on"]))
        finally:
            for p in paths.values():
                os.remove(p)

print(f"\r전체 {total}개 (EV 제외) 중 달라진 장면 {len(changed)}개" + " " * 30)
for tag, take, off, on in changed:
    print(f"  {tag} {take:14s} 전환 {off[0]}→{on[0]}  OPEN프레임 {off[1]}→{on[1]}")
