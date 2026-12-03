"""
door_leaf_compare.py
문짝 규칙(ghost_filter.door_leaf)을 끔(= 0 명시)/켬(= 1 명시)으로 B → C(tracking_offline) 까지 돌려 장면마다 비교한다.
  ID      : 확정된 ID 수
  문짝형  : 확정 ID 중 높이 중앙값 ≥ 1.85 m, 3초 이하 (문짝 유령으로 보이는 것)
  FALL/IMM: FALL·IMMOBILE 이 한 번이라도 난 ID 수
평가용(EV_)은 뺀다. 실행 (signal_processing 폴더): python3 tools/door_leaf_compare.py
"""
import csv
import glob
import os
import statistics
import subprocess
import tempfile

SETS = [("config/elevator_3rd.cfg", "data/raw/elevator3"), ("config/elevator_4th.cfg", "data/raw/elevator4"),
        ("config/elevator_5th.cfg", "data/raw/elevator5"), ("config/elevator_6th.cfg", "data/raw/elevator6")]
TRACK = "../tracking/build/tracking_offline"


def bc(cfg, inp, tmp, tag):
    name = os.path.splitext(os.path.basename(inp))[0]
    b = os.path.join(tmp, f"{name}_{tag}.csv")
    subprocess.run(["./build/radar_pipeline", cfg, inp, b], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    res = b[:-4] + "_c.csv"
    subprocess.run([TRACK, b[:-4] + "_clusters.csv", res, "door_csv=" + b[:-4] + "_door.csv"],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ids = {}
    for r in csv.DictReader(open(res)):
        if r["state"] != "CONFIRMED":
            continue
        d = ids.setdefault(r["id"], {"t": [], "z": [], "s": set()})
        d["t"].append(int(r["timestamp_us"]) / 1e6)
        d["z"].append(float(r["z"]))
        d["s"].add(r["safety"])
    leaf = sum(1 for d in ids.values() if statistics.median(d["z"]) >= 1.85 and d["t"][-1] - d["t"][0] <= 3.0)
    fall = sum(1 for d in ids.values() if any("FALL" in s for s in d["s"]))
    imm = sum(1 for d in ids.values() if any("IMMOBILE" in s for s in d["s"]))
    return len(ids), leaf, fall, imm


tot = {"off": [0, 0, 0, 0], "on": [0, 0, 0, 0]}
changed = []
n = 0
with tempfile.TemporaryDirectory() as tmp:
    for cfg, raw in SETS:
        if not os.path.exists(cfg):
            continue
        text = open(cfg).read()
        tmp_cfgs = {}
        for tag, value in (("off", 0), ("on", 1)):
            # cfg 에 이미 door_leaf 가 있어도 마지막 줄이 이기므로 끔/켬을 명시적으로 붙인다
            fd, path = tempfile.mkstemp(suffix=".cfg", prefix="_leaf_tmp_", dir=os.path.dirname(cfg))
            with os.fdopen(fd, "w") as f:
                f.write(text + f"\n# door_leaf_compare.py 임시\nghost_filter.door_leaf = {value}\n")
            tmp_cfgs[tag] = path
        try:
            files = [p for p in sorted(glob.glob(os.path.join(raw, "*.csv")))
                     if not os.path.basename(p).startswith("EV_")]
            for i, inp in enumerate(files, 1):
                name = os.path.splitext(os.path.basename(inp))[0]
                print(f"\r{os.path.basename(raw)} {i}/{len(files)} {name:24s}", end="", flush=True)
                off = bc(tmp_cfgs["off"], inp, tmp, "off")
                on = bc(tmp_cfgs["on"], inp, tmp, "on")
                n += 1
                for k in range(4):
                    tot["off"][k] += off[k]
                    tot["on"][k] += on[k]
                if off != on:
                    changed.append((os.path.basename(raw), name, off, on))
        finally:
            for path in tmp_cfgs.values():
                os.remove(path)

print(f"\r전체 {n}개 장면 (EV 제외)" + " " * 40)
print(f"  확정 ID   {tot['off'][0]} → {tot['on'][0]}")
print(f"  문짝형 ID {tot['off'][1]} → {tot['on'][1]}")
print(f"  FALL ID   {tot['off'][2]} → {tot['on'][2]}")
print(f"  IMMOBILE  {tot['off'][3]} → {tot['on'][3]}")
print(f"\n달라진 장면 {len(changed)}개  (ID, 문짝형, FALL, IMMOBILE)")
for raw, name, off, on in changed:
    flag = "  ← FALL/IMMOBILE 바뀜" if off[2:] != on[2:] else ""
    print(f"  {raw:10s} {name:16s} {off} → {on}{flag}")
