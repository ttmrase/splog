#!/usr/bin/env python3
"""Mock data that reproduces the problems found in the v0.1.0 field report (a receiver log with night-time
values near zero, a long gap, a level change after the gap, a gap at the start). Standard library only, fixed seeds.
Usage: python3 make_field_data.py <out dir>

(日本語) v0.1.0 の実データ報告（夜間に 0 付近の値、長い欠損、欠損明けの水準の変化、先頭の欠損）を再現する模擬データ。
標準ライブラリのみ、乱数の種は固定。

Files (CSV "time,value", 15-minute rows unless noted; truth.json lists what each file contains):
  daily.csv          3,000 rows. Daily cycle (day ~10, night 0.01-0.05) + 6 spikes. No gaps.                [problem 1]
  daily_1miss.csv    daily.csv with one empty value (row 1234), which forces float32 storage.            [problem 1]
  daily_gap.csv      daily.csv with rows 2200-2799 empty and the level x0.01 afterwards.                 [problems 1, 2, 6]
  noise_gap.csv      2,285 rows around -38.8, rows 2285-2893 empty, then around -32.5 (a noise floor in dBFS). [problems 2, 3]
  step_short.csv     3,000 rows (one block), level 10.0 -> 4.0 at row 1500, noise 0.05; 1-minute rows.  [problem 3]
  step_short_gap.csv step_short.csv with one empty value (float32 path).                                  [problem 3]
  leading_gap.csv    daily.csv with the first 300 values empty.                                           [problem 4]
  late_spikes.csv    3,000 rows of a flat noisy level with 12 spikes, all in the last tenth.              [problem 6]
  drift.csv          20,000 rows (5-minute) around 90, a slow fall to 30 over rows 15000-15400, flat to 15700, back
                     within 10 rows (like the NAB machine-temperature failure). The detector flags almost none of it. [v0.2 regression]
"""
import datetime as dt
import json
import math
import os
import random
import sys

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
JST = dt.timezone(dt.timedelta(hours=9))
T0 = dt.datetime(2026, 11, 1, tzinfo=JST)
truth = {}


def write(name, rows, minutes=15):
    with open(os.path.join(out, name), "w", newline="\n") as f:
        f.write("time,value\n")
        for i, v in enumerate(rows):
            t = (T0 + dt.timedelta(minutes=minutes * i)).isoformat()
            f.write(f"{t},{'' if v is None else f'{v:.2f}'}\n")


# ---- daily cycle with near-zero nights
rnd = random.Random(1)
N = 3000
SPIKES = {300: 38.0, 700: 35.5, 1100: 40.2, 1500: 36.8, 1900: 39.1, 2100: 37.4}


def base(i):
    h = (i * 15 / 60) % 24
    day = max(0.0, math.sin((h - 6) / 24 * 2 * math.pi))      # daytime 6:00-18:00
    v = 10 * day + rnd.gauss(0, 1.0) * day
    if v < 0.05:
        v = rnd.choice([0.01, 0.01, 0.02, 0.03, 0.05])        # small values near zero at night
    return v


daily = [SPIKES.get(i, base(i)) for i in range(N)]
write("daily.csv", daily)
truth["daily.csv"] = {"spikes": sorted(SPIKES)}
one = list(daily); one[1234] = None
write("daily_1miss.csv", one)
truth["daily_1miss.csv"] = {"spikes": sorted(SPIKES), "missing": [[1234, 1235]]}
gap = [None if 2200 <= i < 2800 else (v * 0.01 if i >= 2800 else v) for i, v in enumerate(daily)]
write("daily_gap.csv", gap)
truth["daily_gap.csv"] = {"spikes": [s for s in sorted(SPIKES) if s < 2200], "missing": [[2200, 2800]], "max": max(SPIKES.values())}
write("leading_gap.csv", [None if i < 300 else v for i, v in enumerate(daily)])
truth["leading_gap.csv"] = {"missing": [[0, 300]]}

# ---- noise floor with a gap and a level change after it
rnd = random.Random(2)
noise = [rnd.gauss(-38.8, 0.4) for _ in range(2285)] + [None] * 609 + [rnd.gauss(-32.5, 0.4) for _ in range(3073 - 2894)]
write("noise_gap.csv", noise)
truth["noise_gap.csv"] = {"missing": [[2285, 2894]], "level_before": -38.8, "level_after": -32.5}

# ---- one block with a real step
rnd = random.Random(3)
step = [(10.0 if i < 1500 else 4.0) + rnd.gauss(0, 0.05) for i in range(3000)]
write("step_short.csv", step, minutes=1)
truth["step_short.csv"] = {"step": 1500, "level_before": 10.0, "level_after": 4.0}
sg = list(step); sg[500] = None
write("step_short_gap.csv", sg, minutes=1)
truth["step_short_gap.csv"] = {"step": 1500, "level_before": 10.0, "level_after": 4.0, "missing": [[500, 501]]}

# ---- anomalies only in the last tenth
rnd = random.Random(4)
late = [20 + rnd.gauss(0, 0.1) for _ in range(3000)]
LATE = list(range(2710, 2990, 24))
for i in LATE:
    late[i] += 15
write("late_spikes.csv", late)
truth["late_spikes.csv"] = {"spikes": LATE}

# ---- slow fall and recovery (sustained level)
rnd = random.Random(5)
drift = []
for i in range(20000):
    lv = 90.0 + 4.0 * math.sin(2 * math.pi * i / 288)
    if 15000 <= i < 15400: lv = lv + (30.0 - lv) * (i - 15000) / 400
    elif 15400 <= i < 15700: lv = 30.0
    elif 15700 <= i < 15710: lv = 30.0 + (lv - 30.0) * (i - 15700) / 10
    drift.append(lv + rnd.gauss(0, 0.7))
write("drift.csv", drift, minutes=5)
truth["drift.csv"] = {"window": [15000, 15710]}

with open(os.path.join(out, "truth.json"), "w") as f:
    json.dump(truth, f, indent=1)
print("wrote", len(truth), "files to", out)
