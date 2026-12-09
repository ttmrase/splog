#!/usr/bin/env python3
"""Tests for stage 1 (format v4, more input types, time axis, decode).
Usage: python3 test_enc.py <splog_enc> <splog-cli> <work dir>
Needs: Python 3.8+, numpy."""
import json, os, random, struct, subprocess, sys
from decimal import Decimal
import numpy as np

os.environ["SPLOG_LANG"] = "en"   # messages are checked in English; section 9 checks Japanese

ENC, CLI, WORK = sys.argv[1:4]
os.makedirs(WORK, exist_ok=True)
fails = 0; checks = 0

def check(c, msg):
    global fails, checks
    checks += 1
    if not c:
        fails += 1
        print("FAIL", msg)   # print every failure

def enc(*args, inp=None, rc=0):
    p = subprocess.run([ENC, *map(str, args)], input=inp, capture_output=True)
    check(p.returncode == rc, f"enc rc {p.returncode} != {rc}: {args} {p.stderr.decode(errors='replace')[:300]}")
    return p

def cli(*args, rc=0):
    p = subprocess.run([CLI, *map(str, args)], capture_output=True)
    check(p.returncode == rc, f"cli rc {p.returncode} != {rc}: {args} {p.stderr.decode(errors='replace')[:300]}")
    return p

def js(*args, rc=0):
    p = cli(*args, rc=rc)
    try: return json.loads(p.stdout)
    except Exception as e:
        check(False, f"json {args}: {e} {p.stdout[:200]}"); return {}

def decode_csv(path, *extra, rc=0):
    p = cli("decode", path, *extra, rc=rc)
    lines = p.stdout.decode().replace("\r\n", "\n").strip().split("\n")
    hdr = lines[0].split(",")
    return hdr, [l.split(",") for l in lines[1:] if l]

def w(name): return os.path.join(WORK, name)

rng = np.random.default_rng(20261203)
random.seed(20261203)

def signal(n, base=1000.0, noise=3.0):
    x = base + np.cumsum(rng.normal(0, noise * 0.1, n)) + rng.normal(0, noise, n)
    sp = rng.random(n) < 0.01
    x[sp] += rng.choice([-1, 1], sp.sum()) * rng.uniform(50, 500, sp.sum()) * noise
    return x

# ---------------------------------------------------------------- 1. raw round trip for each type (byte-identical via decode --format raw-src)
print("[1] raw: i16 / u16 / i32 / f32 / f64 round trip")
for n in (0, 1, 7, 4095, 4096, 4097, 50000):
    x = signal(n)
    for typ, arr in (("i16", np.clip(np.round(x - 1000), -32768, 32767).astype("<i2")),
                     ("u16", np.clip(np.round(x), 0, 65535).astype("<u2")),
                     ("i32", np.round(x * 1000).astype("<i4")),
                     ("f32", x.astype("<f4")),
                     ("f64", x.astype("<f4").astype("<f8"))):          # float64 values representable in float32 are lossless
        if n >= 3 and typ in ("i16", "u16"):
            arr[0] = np.iinfo(arr.dtype).min; arr[1] = np.iinfo(arr.dtype).max   # edge values
        src = w(f"raw_{typ}_{n}.bin"); arr.tofile(src)
        dst = w(f"raw_{typ}_{n}.splg")
        enc(src, dst, "--type", typ, "--quiet")
        back = w(f"raw_{typ}_{n}.back")
        cli("decode", dst, "--format", "raw-src", "--out", back)
        check(open(back, "rb").read() == open(src, "rb").read(), f"raw-src roundtrip {typ} n={n}")
        if n == 50000:
            s = js("summary", dst)
            se = s["series"]
            check(s["format_version"] == 6 and se["known"] and se["source_type"] == typ and se["lossless"] and se["scale_exp"] == 0
                  and se["time_axis"] is None and se["stored_as"] == ("f32" if typ in ("f32", "f64") else "i32"), f"series {typ} {se}")
# stdin -> stdout
x = np.round(signal(9000)).astype("<i2")
p = enc("-", "-", "--type", "i16", "--quiet", inp=x.tobytes())
open(w("stdin.splg"), "wb").write(p.stdout)
p = cli("decode", w("stdin.splg"), "--format", "raw-src")
check(p.stdout == x.tobytes(), "stdin -> stdout roundtrip")
check(js("summary", w("stdin.splg"))["series"]["source_type"] == "i16", "stdin series")
# length not a multiple of the type size
open(w("odd.bin"), "wb").write(b"\x01\x02\x03")
enc(w("odd.bin"), w("odd.splg"), "--type", "i16", rc=2)

# ---------------------------------------------------------------- 2. float64 values that would change
print("[2] float64: refuse if values change, record with --allow-lossy")
x = signal(20000).astype("<f8")
x[100] = 0.5; x[101] = float("nan"); x[102] = float("inf")
x.tofile(w("f64.bin"))
for q in ("f64.splg", "f64.splg.tmp"):
    if os.path.exists(w(q)): os.remove(w(q))
p = enc(w("f64.bin"), w("f64.splg"), "--type", "f64", rc=3)
check(not os.path.exists(w("f64.splg")) and not os.path.exists(w("f64.splg.tmp")), "lossy refused: no output file")
enc(w("f64.bin"), w("f64.splg"), "--type", "f64", "--allow-lossy", "--quiet")
f = x.astype("<f4")
d = f.astype("<f8")
lossy = ~((d == x) | (np.isnan(x) & np.isnan(d)))
with np.errstate(invalid='ignore'): err = np.abs(d - x)[lossy & np.isfinite(x)]
se = js("summary", w("f64.splg"))["series"]
check(se["lossless"] is False and se["lossy_count"] == int(lossy.sum()) and abs(se["max_abs_error"] - float(err.max())) <= 1e-9 * float(err.max()),
      f"f64 lossy meta {se} expect {int(lossy.sum())} {err.max()}")
cli("decode", w("f64.splg"), "--format", "raw-src", "--out", w("f64.back"))
back = np.fromfile(w("f64.back"), dtype="<f8")
check(np.array_equal(back, d, equal_nan=True), "f64 lossy decode = float32 values")

# ---------------------------------------------------------------- 3. CSV: decimals stored losslessly as integer x 10^-d
print("[3] CSV: lossless decimal storage and decode")
def dec_text(v, d):
    return f"{v:.{d}f}"
cases = 0
for trial in range(40):
    n = random.choice([1, 2, 5, 100, 4096, 9000, 30000])
    d = random.randint(0, 6)
    vals = np.round(signal(n, base=random.choice([0, 25, 1000, -40]), noise=random.choice([0.01, 0.3, 5])), d)
    texts = [dec_text(v, d) for v in vals]
    # variations in notation: trailing zeros dropped, exponent form, + sign
    for i in range(0, n, 37):
        t = texts[i]
        if "." in t: t = t.rstrip("0").rstrip(".") or "0"
        texts[i] = t
    if n > 50:
        texts[3] = f"{Decimal(texts[3]):E}" if trial % 3 == 0 else texts[3]
        texts[5] = "+" + texts[5] if not texts[5].startswith("-") else texts[5]
    if trial % 4 == 0 and n > 3:
        texts[1] = "-0" + ("." + "0" * d if d else "")
    fmt = trial % 4
    path = w(f"csv3_{trial}.csv")
    with open(path, "w", newline="") as fo:
        if fmt == 0:
            fo.write("value\n"); fo.writelines(t + "\n" for t in texts)
        elif fmt == 1:
            fo.write("﻿# comment line\nidx\tvalue\r\n"); fo.writelines(f"{i}\t{t}\r\n" for i, t in enumerate(texts))
        elif fmt == 2:
            fo.writelines(t + "\n" for t in texts)                                     # no header
        else:
            fo.write('"id";"reading"\n'); fo.writelines(f'"{i}";"{t.replace(".", ",")}"\n' for i, t in enumerate(texts))   # semicolons + decimal comma
    dst = w(f"csv3_{trial}.splg")
    col = ["--column", "value"] if fmt == 1 else (["--column", "2"] if fmt == 3 else [])
    enc(path, dst, *col, "--quiet")
    exp_d = max([max(0, -Decimal(t.replace(",", ".")).normalize().as_tuple().exponent) for t in texts if Decimal(t) != 0] + [0])
    s = js("summary", dst)
    se = s["series"]
    check(se["source_type"] == "text" and se["stored_as"] == "i32" and se["scale_exp"] == -exp_d and se["lossless"], f"csv3 series {trial} {se} d={exp_d}")
    hdr, rows = decode_csv(dst)
    check(hdr == ["index", "value"] and len(rows) == n, f"csv3 decode shape {trial} {hdr} {len(rows)}")
    ok = all(int(r[0]) == i and Decimal(r[1]) == Decimal(texts[i]) for i, r in enumerate(rows))
    check(ok, f"csv3 decode values {trial}")
    if n >= 4096:
        # zoom values are exact decimals too; summary mainline min/max are values from the data
        z = js("zoom", dst, "--start", "100", "--count", "50")
        check(all(Decimal(str(r[1])) == Decimal(texts[r[0]]) for r in z["rows"]) and z.get("scale_exp", 0) == -exp_d, f"csv3 zoom {trial}")
        allv = {Decimal(t) for t in texts}
        g = s["global"]
        check(Decimal(str(g["mainline_min"])) in allv and Decimal(str(g["mainline_max"])) in allv, f"csv3 min/max exact {trial}")
        check(Decimal(texts[g["mainline_min_index"]]) == Decimal(str(g["mainline_min"])), f"csv3 min index {trial}")
        for e in s["detected_anomalies"]["top_events"][:5]:
            check(Decimal(str(e["peak"])) == Decimal(texts[e["peak_index"]]), f"csv3 peak exact {trial}")
    cases += 1
print(f"  {cases} cases")

# ---------------------------------------------------------------- 4. CSV: the float path
print("[4] CSV: the float32 path (many digits, uneven digits)")
texts = [f"{v:.10f}" for v in signal(10000, base=70, noise=0.5)]
open(w("f4.csv"), "w").write("t\n" + "\n".join(texts) + "\n")
p = enc(w("f4.csv"), w("f4.splg"), rc=3)
check("--allow-lossy" in p.stderr.decode(), "lossy message mentions --allow-lossy")
enc(w("f4.csv"), w("f4.splg"), "--allow-lossy", "--quiet")
f32 = np.array([float(t) for t in texts], dtype=np.float32)
exp_lossy = sum(Decimal(repr(float(np.float32(float(t))))) != Decimal(t) and Decimal(np.format_float_positional(np.float32(float(t)), unique=True)) != Decimal(t) for t in texts)
se = js("summary", w("f4.splg"))["series"]
check(se["stored_as"] == "f32" and not se["lossless"] and se["lossy_count"] == exp_lossy, f"float path lossy count {se.get('lossy_count')} vs {exp_lossy}")
hdr, rows = decode_csv(w("f4.splg"))
check(all(np.float32(float(r[1])) == f32[i] for i, r in enumerate(rows)), "float path decode = float32")
# lossless if the shortest representation round-trips (1e-12 etc. miss the integer path but come back exactly as float)
texts = ["1e-12", "2.5e-12", "3E-11", "-7.25e-13", "0.5", "1.25e-10"] * 1000
open(w("f4b.csv"), "w").write("\n".join(texts) + "\n")
enc(w("f4b.csv"), w("f4b.splg"), "--quiet")
se = js("summary", w("f4b.splg"))["series"]
check(se["stored_as"] == "f32" and se["lossless"], f"float path lossless {se}")
hdr, rows = decode_csv(w("f4b.splg"))
check(all(Decimal(r[1]) == Decimal(texts[i]) for i, r in enumerate(rows)), "float path shortest = text")
# --decimal float skips the integer path
open(w("f4c.csv"), "w").write("\n".join(["1.5", "2.25", "3"] * 2000) + "\n")
enc(w("f4c.csv"), w("f4c.splg"), "--decimal", "float", "--quiet")
se = js("summary", w("f4c.splg"))["series"]
check(se["stored_as"] == "f32" and se["lossless"] and se["scale_exp"] == 0, f"--decimal float {se}")
# integers that do not fit int32 -> float path
open(w("f4d.csv"), "w").write("\n".join(["3000000000", "1", "16777217"] * 10) + "\n")
p = enc(w("f4d.csv"), w("f4d.splg"), rc=3)

# ---------------------------------------------------------------- 5. missing values
print("[5] missing values")
texts = [f"{v:.2f}" for v in signal(6000, base=20, noise=0.2)]
texts[10] = ""; texts[2000] = "NaN"; texts[3000] = "NA"   # a blank line in a 1-column CSV is missing too (positions must not shift)
open(w("miss.csv"), "w").write("v\n" + "\n".join(texts) + "\n")
p = enc(w("miss.csv"), w("miss.splg"), rc=2)
check("--allow-missing" in p.stderr.decode() and "3 missing" in p.stderr.decode(), f"missing message {p.stderr.decode()[:200]}")
enc(w("miss.csv"), w("miss.splg"), "--allow-missing", "--allow-lossy", "--quiet")
hdr, rows = decode_csv(w("miss.splg"))
check(rows[10][1] == "NaN" and rows[2000][1] == "NaN" and rows[3000][1] == "NaN" and abs(float(rows[11][1]) - float(texts[11])) < 1e-4, "missing -> NaN")
s = js("summary", w("miss.splg"))
check(s["detected_anomalies"]["nonfinite"] >= 0 and s["series"]["stored_as"] == "f32", "missing summary")

# ---------------------------------------------------------------- 6. time axis
print("[6] time axis")
import datetime as dt
def iso(t, tz=None, frac=0):
    s = t.strftime("%Y-%m-%dT%H:%M:%S")
    if frac: s += "." + f"{t.microsecond:06d}"[:frac]
    if tz == "Z": s += "Z"
    elif tz: s += tz
    return s
t0 = dt.datetime(2026, 3, 1, 8, 0, 0)
n = 12000
vals = [f"{v:.1f}" for v in signal(n, base=50, noise=0.5)]
# (a) 5-minute interval, +09:00
rows = [f"{iso(t0 + dt.timedelta(minutes=5 * i), '+09:00')},{vals[i]}" for i in range(n)]
open(w("t_a.csv"), "w").write("timestamp,temp (degC)\n" + "\n".join(rows) + "\n")
enc(w("t_a.csv"), w("t_a.splg"), "--quiet")
s = js("summary", w("t_a.splg"))
ta = s["series"]["time_axis"]
check(ta["start"] == "2026-03-01T08:00:00+09:00" and ta["period_s"] == 300 and ta["irregular_intervals"] == 0 and s["series"]["unit"] == "degC"
      and s["series"]["name"] == "temp", f"time a {s['series']}")
g = s["global"]
check(g["mainline_min_time"] == rows[g["mainline_min_index"]].split(",")[0], f"min time matches csv {g['mainline_min_time']}")
for e in s["detected_anomalies"]["top_events"][:5]:
    check(e["start_time"] == rows[e["start"]].split(",")[0] and e["duration_s"] == 300 * e["duration"], f"event time {e}")
check(ta["end"] == iso(t0 + dt.timedelta(minutes=5 * n), "+09:00") and ta["total_duration_s"] == 300 * n, f"end {ta}")
hdr, drows = decode_csv(w("t_a.splg"))
check(hdr == ["index", "time", "value"] and all(drows[i][1] == rows[i].split(",")[0] and drows[i][2] == vals[i] for i in range(n)), "decode with time")
z = js("zoom", w("t_a.splg"), "--center", "5000", "--window", "3")
check(z["start_time"] == rows[4997].split(",")[0] and z["period_s"] == 300, f"zoom time {z.get('start_time')}")
zc = cli("zoom", w("t_a.splg"), "--start", "10", "--count", "2", "--csv").stdout.decode().replace("\r\n", "\n")
check(f"# time start={rows[10].split(',')[0]} period_s=300" in zc, "zoom csv time line")
# (b) 360 Hz, Z, fractional seconds (period estimated from times rounded to ns)
rows = []
for i in range(n):
    ns = 1_700_000_000_000_000_000 + round(i * 1e9 / 360)
    sec, rem = divmod(ns, 10**9)
    rows.append(dt.datetime.fromtimestamp(sec, dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S") + f".{rem:09d}Z,{vals[i]}")
open(w("t_b.csv"), "w").write("time,ecg\n" + "\n".join(rows) + "\n")
enc(w("t_b.csv"), w("t_b.splg"), "--quiet")
ta = js("summary", w("t_b.splg"))["series"]["time_axis"]
check(abs(ta["period_s"] - 1 / 360) < 1e-9 and ta["irregular_intervals"] == 0 and ta["start"].startswith("2023-11-14T22:13:20.000000000Z"), f"time b {ta}")
# overriding with --period gives exactly 1/360 s
enc(w("t_b.csv"), w("t_b2.splg"), "--period", "360Hz", "--quiet")
ta = js("summary", w("t_b2.splg"))["series"]["time_axis"]
check(abs(ta["period_s"] - 1 / 360) < 1e-17 and ta["period"] == "2.77778 ms (360 Hz)", f"period 360Hz {ta}")
# (c) Unix time (milliseconds) and irregular intervals
ms = [1_600_000_000_000 + 1000 * i for i in range(n)]
for i in range(7000, n): ms[i] += 60_000                       # jumps 1 minute just before 7000
rows = [f"{ms[i]},{vals[i]}" for i in range(n)]
open(w("t_c.csv"), "w").write("epoch_ms,v\n" + "\n".join(rows) + "\n")
enc(w("t_c.csv"), w("t_c.splg"), "--time-column", "epoch_ms", "--time-unit", "ms", "--quiet")
s = js("summary", w("t_c.splg"))
ta = s["series"]["time_axis"]
check(ta["start"] == "2020-09-13T12:26:40Z" and ta["period_s"] == 1 and ta["irregular_intervals"] == 1 and "times_approximate_from_index" not in ta
      and ta["time_jumps"] == [{"index": 7000, "time": "2020-09-13T14:24:20Z", "jump_s": 60}], f"time c {ta}")
def utc_ms(m): return dt.datetime.fromtimestamp(m / 1000, dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
hdr, drows = decode_csv(w("t_c.splg"))
check(all(drows[i][1] == utc_ms(ms[i]) for i in range(n)), "time jump: decoded times exact")
z = js("zoom", w("t_c.splg"), "--start", "6990", "--count", "20")
check(z.get("time_jump_in_range", {}).get("index") == 7000 and "times_approximate_from_index" not in z, f"zoom jump note {z.get('time_jump_in_range')}")
z = js("zoom", w("t_c.splg"), "--start", "7000", "--count", "20")
check("time_jump_in_range" not in z and z["start_time"] == utc_ms(ms[7000]), "zoom starting at jump")
# 5 or more jumps: exact up to 4, approximate from the 5th on, and says so
ms2 = [1_600_000_000_000 + 1000 * i for i in range(n)]
for g in (1000, 2000, 3000, 4000, 5000, 6000):
    for i in range(g, n): ms2[i] += 5000
open(w("t_c2.csv"), "w").write("epoch_ms,v\n" + "\n".join(f"{ms2[i]},{vals[i]}" for i in range(n)) + "\n")
enc(w("t_c2.csv"), w("t_c2.splg"), "--time-column", "1", "--time-unit", "ms", "--quiet")
ta = js("summary", w("t_c2.splg"))["series"]["time_axis"]
check(ta["irregular_intervals"] == 6 and len(ta["time_jumps"]) == 4 and ta["times_approximate_from_index"] == 5000, f"many jumps {ta}")
hdr, drows = decode_csv(w("t_c2.splg"))
check(all(drows[i][1] == utc_ms(ms2[i]) for i in range(5000)) and drows[5000][1] != utc_ms(ms2[5000]), "many jumps: exact before 5th")
# (d) no time column, only --start and --period
x = np.round(signal(9000)).astype("<i4"); x.tofile(w("t_d.i32"))
enc(w("t_d.i32"), w("t_d.splg"), "--start", "2026-12-03 09:00", "--period", "2.5ms", "--unit", "mV", "--name", "ch1", "--quiet")
se = js("summary", w("t_d.splg"))["series"]
check(se["time_axis"]["start"] == "2026-12-03T09:00:00.000000" and se["time_axis"]["period_s"] == 0.0025 and se["unit"] == "mV" and se["name"] == "ch1", f"time d {se}")
enc(w("t_d.i32"), w("t_d2.splg"), "--period", "5min", "--quiet")
se = js("summary", w("t_d2.splg"))["series"]
check(se["time_axis"]["start"] is None and se["time_axis"]["period_s"] == 300 and se["time_axis"]["total_duration_s"] == 300 * 9000, f"period only {se}")
s = js("summary", w("t_d2.splg"))
check(all("start_time" not in e and e["duration_s"] == 300 * e["duration"] for e in s["detected_anomalies"]["top_events"]), "period only: duration but no time")
# (e) time goes backwards
rows = [f"{iso(t0 + dt.timedelta(seconds=i if i < 50 else i - 30))},{vals[i]}" for i in range(100)]
open(w("t_e.csv"), "w").write("\n".join(rows) + "\n")
p = enc(w("t_e.csv"), w("t_e.splg"))
check("time goes backwards" in p.stdout.decode().replace("\r\n", "\n"), "non-monotonic warning")
ta = js("summary", w("t_e.splg"))["series"]["time_axis"]
check(ta["time_jumps"] == [{"index": 50, "time": iso(t0 + dt.timedelta(seconds=20)), "jump_s": -30}], f"non-monotonic jump {ta}")

# ---------------------------------------------------------------- 7. CSV errors
print("[7] CSV errors")
open(w("e1.csv"), "w").write("v\n1\n2\nabc\n4\n")
p = enc(w("e1.csv"), w("e1.splg"), rc=2); check("line 4" in p.stderr.decode(), f"bad number line {p.stderr.decode()}")
open(w("e2.csv"), "w").write("a,b\n1,2\n3\n")
p = enc(w("e2.csv"), w("e2.splg"), "--column", "b", rc=2); check("too few columns" in p.stderr.decode(), "short row")
p = enc(w("e2.csv"), w("e2.splg"), "--column", "zzz", rc=2); check("not found" in p.stderr.decode(), "missing column")
open(w("e3.csv"), "w").write("time,v\n2026-01-01T00:00:00,1\nbad,2\n")
p = enc(w("e3.csv"), w("e3.splg"), rc=2); check("not a time" in p.stderr.decode(), "bad time")
open(w("e4.csv"), "w").write('v\n"1\n')
p = enc(w("e4.csv"), w("e4.splg"), rc=2)
open(w("e6.csv"), "w").write("# note\nv\n\n\n1.5\n2.5\n\n\n")      # blank lines after the header and at the end do not count
enc(w("e6.csv"), w("e6.splg"), "--quiet")
hdr, rows = decode_csv(w("e6.splg")); check([r[1] for r in rows] == ["1.5", "2.5"], f"blank lines outside data {rows}")
open(w("e7.csv"), "w").write("v\n1.5\n\n2.5\n")                     # a blank line inside the data is missing
p = enc(w("e7.csv"), w("e7.splg"), rc=2); check("1 missing" in p.stderr.decode(), "blank line inside data = missing")
open(w("e5.csv"), "w").write("a,b,c\n1,2,3\n4,5,6\n")
p = enc(w("e5.csv"), w("e5.splg"))
check("other numeric columns: b, c" in p.stderr.decode(), "multi-column note")

# ---------------------------------------------------------------- 8. old formats, compare, corrupt decode
print("[8] old formats, compare, corrupt decode")
for v in (1, 2, 3):
    enc(w("t_d.i32"), w(f"old{v}.splg"), "--version", v, "--quiet")
    s = js("summary", w(f"old{v}.splg"))
    check(s["format_version"] == v and s["series"]["known"] is False, f"old v{v} series")
    hdr, rows = decode_csv(w(f"old{v}.splg"))
    check(hdr == ["index", "value"] and [int(r[1]) for r in rows] == x.tolist(), f"old v{v} decode")
    cli("decode", w(f"old{v}.splg"), "--format", "raw-src", rc=2)
    cli("decode", w(f"old{v}.splg"), "--format", "raw", "--out", w(f"old{v}.raw"))
    check(open(w(f"old{v}.raw"), "rb").read() == x.tobytes(), f"old v{v} raw")
c = js("compare", w("csv3_0.splg"), w("csv3_0.splg"))
check(c["series"][0]["known"] and c["detected_anomalies"]["delta"] == 0, "compare v4")
c = js("compare", w("t_a.splg"), w("t_d.splg"))
check("scale_exp" in c["config_diff"], f"compare scale diff {c.get('config_diff')}")
# corruption: flip 1 bit in A of block 1 -> csv skips and continues, raw stops
b = bytearray(open(w("t_a.splg"), "rb").read())
off = 512 if b[4] == 6 else 256; bh = 72 if b[4] == 6 else 64   # format v6 (default): 512 B file header, 72 B block headers
n0, nb0, la0, lb0 = struct.unpack_from("<4I", b, off); off += bh + la0 + lb0
n1, nb1, la1, lb1 = struct.unpack_from("<4I", b, off); b[off + bh + la1 // 2] ^= 0x10
open(w("t_bad.splg"), "wb").write(bytes(b))
p = cli("decode", w("t_bad.splg"), rc=1)
lines = p.stdout.decode().replace("\r\n", "\n").strip().split("\n")[1:]
idxs = [int(l.split(",")[0]) for l in lines]
check(len(lines) == 12000 - 4096 and 4096 not in idxs and 8191 not in idxs and 8192 in idxs and "skipped" in p.stderr.decode(), f"decode corrupt csv {len(lines)}")
p = cli("decode", w("t_bad.splg"), "--format", "raw", rc=1)
check(len(p.stdout) == 4096 * 4, "decode corrupt raw stops")
p = cli("decode", w("t_a.splg"), "--start", "100", "--count", "5")
check([l.split(",")[0] for l in p.stdout.decode().replace("\r\n", "\n").strip().split("\n")[1:]] == ["100", "101", "102", "103", "104"], "decode range")
# overwrite even if the output exists (temporary file -> rename)
enc(w("t_d.i32"), w("t_d.splg"), "--quiet")
check(not os.path.exists(w("t_d.splg.tmp")), "no tmp left")
if os.name != "nt" and os.path.exists("/dev/null"):     # write special files directly (do not replace them)
    import stat as st_
    enc(w("t_d.i32"), "/dev/null", "--quiet")
    check(st_.S_ISCHR(os.stat("/dev/null").st_mode) and not os.path.exists("/dev/null.tmp"), "special file output is written directly")

# ---------------------------------------------------------------- 9. Japanese messages (SPLOG_LANG / locale)
print("[9] Japanese messages")
def enc_env(env, *args, rc=0):
    e = dict(os.environ); e.pop("SPLOG_LANG", None); e.pop("LC_ALL", None); e.pop("LC_MESSAGES", None); e.update(env)
    p = subprocess.run([ENC, *map(str, args)], capture_output=True, env=e)
    check(p.returncode == rc, f"enc rc {p.returncode} != {rc}: {args} {env}")
    return p.stdout.decode("utf-8", "replace").replace("\r\n", "\n"), p.stderr.decode("utf-8", "replace")
ja = {"SPLOG_LANG": "ja"}
_, err = enc_env(ja, w("e1.csv"), w("e1.splg"), rc=2); check("行 4" in err and "数値として読めません" in err, f"ja bad number {err}")
_, err = enc_env(ja, w("e2.csv"), w("e2.splg"), "--column", "zzz", rc=2); check("値の列「zzz」が見つかりません" in err, f"ja missing column {err}")
_, err = enc_env(ja, w("e7.csv"), w("e7.splg"), rc=2); check("欠損値" in err and "1 点" in err, f"ja missing {err}")
_, err = enc_env(ja, w("e5.csv"), w("e5.splg")); check("他の数値の列: b, c" in err, f"ja multi-column {err}")
out, _ = enc_env(ja, w("t_e.csv"), w("t_e.splg")); check("格納:" in out and "時刻が戻る" in out, f"ja report {out}")
_, err = enc_env(ja, w("f4.csv"), w("f4.splg"), rc=3); check("値が変わります" in err and "--allow-lossy" in err, f"ja lossy {err[:200]}")
out, _ = enc_env({"SPLOG_LANG": "en"}, w("t_e.csv"), w("t_e.splg")); check("stored:" in out and "格納" not in out, f"en report {out}")
if os.name != "nt":   # from the locale when SPLOG_LANG is unset; SPLOG_LANG wins
    out, _ = enc_env({"LANG": "ja_JP.UTF-8"}, w("t_e.csv"), w("t_e.splg")); check("格納:" in out, "LANG=ja -> Japanese")
    out, _ = enc_env({"LANG": "C.UTF-8"}, w("t_e.csv"), w("t_e.splg")); check("stored:" in out, "LANG=C -> English")
    out, _ = enc_env({"LANG": "ja_JP.UTF-8", "SPLOG_LANG": "en"}, w("t_e.csv"), w("t_e.splg")); check("stored:" in out, "SPLOG_LANG=en wins")
    out, _ = enc_env({"LANG": "C", "LC_ALL": "ja_JP.UTF-8"}, w("t_e.csv"), w("t_e.splg")); check("格納:" in out, "LC_ALL=ja wins over LANG")

print(f"result: {checks - fails} of {checks} passed" + (", all passed" if not fails else f", {fails} FAILED"))
sys.exit(1 if fails else 0)
