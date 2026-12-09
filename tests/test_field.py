#!/usr/bin/env python3
"""Regression tests for the v0.1.0 field report (problems 1-6), on mock data from make_field_data.py.
Usage: python3 test_field.py <splog> <work dir>   Needs: Python 3.8+ (standard library only)

(日本語) v0.1.0 の実データ報告の 6 項目の回帰テスト。make_field_data.py の模擬データを使う。"""
import json, os, subprocess, sys

os.environ["SPLOG_LANG"] = "en"
SPLOG, WORK = sys.argv[1:3]
HERE = os.path.dirname(os.path.abspath(__file__))
os.makedirs(WORK, exist_ok=True)
fails = 0; checks = 0


def check(c, msg):
    global fails, checks
    checks += 1
    if not c:
        fails += 1
        print("FAIL", msg)


def run(*args, rc=0):
    p = subprocess.run([SPLOG, *map(str, args)], capture_output=True)
    check(p.returncode == rc, f"rc {p.returncode} != {rc}: {args} {p.stderr.decode('utf-8', 'replace')[:300]}")
    return p


def js(*args):
    p = run(*args)
    try:
        return json.loads(p.stdout)
    except ValueError:
        check(False, f"not JSON: {args}")
        return {}


def w(n): return os.path.join(WORK, n)


def enc(csv, splg, *opts):
    run("encode", w(csv), w(splg), "--quiet", *opts)


def flagged(splg):
    z = js("zoom", w(splg), "--start", 0, "--count", 1000000, "--json")
    return {r[0] for r in z["rows"] if r[-1] == 1 and not (isinstance(r[1], str) and r[1] == "NaN")}, z


subprocess.run([sys.executable, os.path.join(HERE, "make_field_data.py"), WORK], check=True, capture_output=True)
T = json.load(open(w("truth.json")))

print("[1] float32 storage gives the same decisions as int32 (values near zero)")
enc("daily.csv", "d_i32.splg")
enc("daily.csv", "d_f32.splg", "--decimal", "float")
enc("daily_1miss.csv", "d_1m.splg", "--allow-missing")
fi, _ = flagged("d_i32.splg"); ff, _ = flagged("d_f32.splg"); fm, _ = flagged("d_1m.splg")
sp = set(T["daily.csv"]["spikes"])
print(f"  int32 {len(fi)} flagged, spikes {sorted(fi & sp)} | float32 {len(ff)}, spikes {sorted(ff & sp)} | one missing {len(fm)}")
check(js("info", w("d_f32.splg"))["dtype"] == "f32" and js("info", w("d_1m.splg"))["dtype"] == "f32", "float32 storage")
check(ff == fi, f"float32 decisions == int32 (only in f32: {sorted(ff - fi)[:8]}, only in i32: {sorted(fi - ff)[:8]})")
check(len(fm ^ fi) <= 6, f"one missing value changes at most a few decisions ({sorted(fm ^ fi)[:8]})")
check(len(fi & sp) >= 5, "int32 catches at least 5 of 6 spikes")
vals_near_zero = [v for v in (r[1] for r in flagged("d_f32.splg")[1]["rows"] if r[-1] == 1) if isinstance(v, (int, float)) and abs(v) < 0.1]
check(len(vals_near_zero) <= 2, f"float32 does not flag night values near zero ({len(vals_near_zero)})")
# the v0.1 rules are still available, and compare reports the rule difference
enc("daily.csv", "d_f32_v1.splg", "--decimal", "float", "--detector", "1")
fo, _ = flagged("d_f32_v1.splg")
check(len(fo) > 3 * len(fi), f"v0.1 rules reproduce the problem ({len(fo)} flagged)")
c = js("compare", w("d_f32_v1.splg"), w("d_f32.splg"))
check(c.get("config_mismatch") is True and c["config_diff"].get("rules") == [1, 2], f"compare reports the rules ({c.get('config_diff')})")
check(js("summary", w("d_f32.splg"))["detector"]["rules"] == 2, "summary shows rules 2")

print("[2] NaN (missing) does not break the summary; missing runs with the levels around them")
enc("daily_gap.csv", "gap.splg", "--allow-missing")
s = js("summary", w("gap.splg"))
g, da, ms = s["global"], s["detected_anomalies"], s["missing"]
check(g["mainline_samples"] > 2000 and isinstance(g["mainline_max"]["value"], (int, float)) and isinstance(g["mainline_mean"], (int, float)),
      f"global stats finite ({g['mainline_samples']}, {g['mainline_max']}, {g.get('mainline_mean')})")
check(g["mainline_max"]["value"] == T["daily_gap.csv"]["max"] or any(e["peak"]["value"] == T["daily_gap.csv"]["max"] for e in da["top_events"]),
      "the largest spike is the mainline max or a top event")
check(ms["count"] == 600 and ms["runs"] == 1 and ms["missing_runs"][0]["start"] == 2200 and ms["missing_runs"][0]["end"] == 2800, f"missing run ({ms})")
check(ms["missing_runs"][0].get("duration_s") == 600 * 900, "missing run duration")
check(da["nonfinite"] == 600, f"nonfinite counts all ({da['nonfinite']})")
check(all(v is not None for v in da["abs_diff_from_block_mean"].values()), "abs_diff quantiles finite")
check(da["amplitude_sigma_hist"]["unknown"] == 0, "sigma hist known")
check(da["count"] < 200 and all(e["peak"]["value"] != "NaN" for e in da["top_events"]), "missing points are not anomalies")
check(all(st["jump"] is not None for st in s["step_candidates"]), "no null jumps")
dec = da["anomaly_rate_by_decile"]
check(dec[7] is not None and dec[8] is None, f"decile entirely missing is null ({dec})")
d = run("decode", w("gap.splg"), "--start", 2199, "--count", 3).stdout.decode().splitlines()
check(d[2].endswith(",") or d[2].lower().endswith("nan"), f"decode keeps the missing value ({d[2]})")
enc("noise_gap.csv", "noise.splg", "--allow-missing")
s = js("summary", w("noise.splg"))
m = s["missing"]["missing_runs"][0]
tn = T["noise_gap.csv"]
check(m["start"] == 2285 and m["end"] == 2894, f"noise gap run ({m['start']}, {m['end']})")
check(abs(m["before"] - tn["level_before"]) < 0.3 and abs(m["after"] - tn["level_after"]) < 0.3 and abs(m["change"] - 6.3) < 0.5,
      f"levels around the gap ({m['before']}, {m['after']}, {m['change']})")
check(s["global"]["mainline_max"]["value"] > -34, f"mainline max after the gap ({s['global']['mainline_max']})")

print("[3] level change of a step inside a single block")
for name in ("step_short.csv", "step_short_gap.csv"):
    splg = name.replace(".csv", ".splg")
    enc(name, splg, "--allow-missing")
    s = js("summary", w(splg))
    t = T[name]
    st = [x for x in s["step_candidates"] if abs(x["index"] - t["step"]) <= 2]
    check(s["global"]["blocks"] == 1 and len(st) == 1, f"{name}: step candidate at {t['step']} ({s['step_candidates']})")
    if st:
        x = st[0]
        check(x["persistent"] is True and abs(x["level_shift"] - (t["level_after"] - t["level_before"])) < 0.1
              and abs(x["level_before"] - t["level_before"]) < 0.1 and abs(x["level_after"] - t["level_after"]) < 0.1,
              f"{name}: level_shift ({x})")

print("[4] value column found when the first rows are missing")
p = run("encode", w("leading_gap.csv"), w("lead.splg"), "--allow-missing", "--quiet")
s = js("summary", w("lead.splg"))
check(s.get("missing", {}).get("missing_runs", [{}])[0].get("end") == 300, "leading missing run")
p = run("encode", w("leading_gap.csv"), w("lead2.splg"), "--quiet", rc=2)
check(b"missing values" in p.stderr and b"--allow-missing" in p.stderr, f"without --allow-missing: the missing-value message ({p.stderr[:120]})")

print("[5] float32 values are written in the shortest form (same as decode)")
z = js("zoom", w("gap.splg"), "--start", 0, "--count", 5)
dec_vals = [l.split(",")[-1] for l in run("decode", w("gap.splg"), "--start", 0, "--count", 5).stdout.decode().splitlines()[1:]]
raw_vals = [json.dumps(r[1]) for r in z["rows"]]
check(raw_vals == dec_vals, f"zoom values == decode ({raw_vals} vs {dec_vals})")
zr = subprocess.run([SPLOG, "zoom", w("gap.splg"), "--start", "0", "--count", "3"], capture_output=True).stdout.decode()
check("0.00999999978" not in zr and "0.01" in zr, "no long float expansion")
s = js("summary", w("d_f32.splg"))
check(all(len(json.dumps(e["peak"]["value"])) <= 8 for e in s["detected_anomalies"]["top_events"]), "summary peaks in shortest form")

print("[6] deciles from the real positions (short log)")
enc("late_spikes.csv", "late.splg")
s = js("summary", w("late.splg"))
da = s["detected_anomalies"]
check(s["global"]["blocks"] == 1, "one block")
check(all(r == 0 for r in da["anomaly_rate_by_decile"][:9]) and da["anomaly_rate_by_decile"][9] > 0.003, f"rate by decile ({da['anomaly_rate_by_decile']})")
check(abs(da["anomaly_share_by_decile"][9] - 1.0) < 1e-9, f"share by decile ({da['anomaly_share_by_decile']})")

print("[7] slow fall and recovery: summary points to it (sustained_level), though the detector flags almost none of it")
enc("drift.csv", "drift.splg")
s = js("summary", w("drift.splg"))
lo = s["global"].get("sustained_level", {}).get("lowest") or {}
tw = T["drift.csv"]["window"]
ov = min(lo.get("extent_end", 0), tw[1]) - max(lo.get("extent_start", 0), tw[0])
check(ov > 0.6 * (tw[1] - tw[0]) and lo.get("extent_end", 0) - lo.get("extent_start", 0) < 3 * (tw[1] - tw[0]), f"lowest extent covers the fall ({lo})")
check(tw[0] <= lo.get("start", -1) < tw[1] and abs(lo.get("median", 0) - 30) < 2, f"lowest window inside, median about 30 ({lo})")
hi = s["global"]["sustained_level"].get("highest") or {}
check(not (tw[0] <= hi.get("start", -1) < tw[1]), "highest is not in the fall")
s = js("summary", w("gap.splg"))
check(s["global"].get("sustained_level", {}).get("lowest", {}).get("start", -1) >= 2800, "after a gap with a lower level, lowest is after the gap")

print("[8] trend segments: rises and falls with spikes ignored, a daily cycle as one oscillation")
def trends(splg): return js("summary", w(splg))["global"].get("trends") or {}
tr = trends("drift.splg")
sg = tr.get("segments", [])
check([g["direction"] for g in sg] == ["down", "up"], f"drift: one fall and one recovery ({sg})")
if len(sg) == 2:
    check(abs(sg[0]["start"] - 15000) <= 80 and abs(sg[0]["end"] - 15400) <= 80, f"drift: fall about 15000-15400 ({sg[0]})")
    check(abs(sg[1]["start"] - 15700) <= 30 and sg[1]["end"] - 15710 <= 200, f"drift: recovery from about 15700 ({sg[1]})")
    check(abs(sg[0]["level_before"] - 90) < 4 and abs(sg[0]["level_after"] - 30) < 4, f"drift: levels about 90 -> 30 ({sg[0]})")
check(tr.get("oscillation") is None, "drift: the 4-point daily wobble is not an oscillation worth reporting (amplitude below the threshold)")
tr = trends("d_i32.splg")
o = tr.get("oscillation") or {}
check(tr.get("segments") == [] and o.get("cycles") == 31 and abs(o.get("period_points", 0) - 96) <= 2, f"daily: no segments, 31 cycles of about 96 points ({o})")
check(abs(o.get("period_s", 0) - 86400) <= 1800, f"daily: period about one day in seconds ({o})")
tr = trends("d_f32.splg")
check(tr.get("segments") == [] and (tr.get("oscillation") or {}).get("cycles") == 31, "daily as float32: the same")
enc("step_short.csv", "step8.splg")
sg = trends("step8.splg").get("segments", [])
check(len(sg) == 1 and sg[0]["direction"] == "down" and sg[0]["abrupt"] and abs(sg[0]["start"] - 1500) <= 2, f"step: one abrupt fall at 1500 ({sg})")
for f in ("late_spikes", "noise_gap"):
    enc(f + ".csv", f + "8.splg", *(["--allow-missing"] if f == "noise_gap" else []))
    tr = trends(f + "8.splg")
    check(tr.get("segments") == [] and tr.get("oscillation") is None, f"{f}: no trend ({tr.get('segments')})")

print("[9] a log that starts with missing values: sigma0 from the first 64 finite points (same decisions as without the gap)")
import random
rnd = random.Random(11)
base = [round(20 + rnd.gauss(0, 0.5), 2) for _ in range(6000)]
for i in (800, 1700, 2900, 4100, 5300):
    base[i] = round(base[i] + 12, 2)


def write_vals(name, vals):
    with open(w(name), "w", newline="\n") as f:
        f.write("t,value\n")
        for i, v in enumerate(vals):
            f.write(f"{i},{'' if v is None else f'{v:.2f}'}\n")


write_vals("lead_ref.csv", base)
enc("lead_ref.csv", "lead_ref.splg", "--column", "value", "--decimal", "float")
ref, _ = flagged("lead_ref.splg")
ref_s0 = js("summary", w("lead_ref.splg"))["detector"]["sigma0_raw"]
for lead in (64, 300, 5000):
    write_vals(f"lead{lead}.csv", [None] * lead + base)
    enc(f"lead{lead}.csv", f"lead{lead}.splg", "--column", "value", "--allow-missing")
    got, _ = flagged(f"lead{lead}.splg")
    s = js("summary", w(f"lead{lead}.splg"))
    shifted = {i - lead for i in got}
    print(f"  {lead} leading missing: {len(got)} flagged (no gap: {len(ref)}), sigma0 {s['detector']['sigma0_raw']} (no gap: {ref_s0})")
    check(shifted == ref, f"lead {lead}: same decisions as without the gap (extra {sorted(shifted - ref)[:8]}, lost {sorted(ref - shifted)[:8]})")
    check(abs(s["detector"]["sigma0_raw"] - ref_s0) < 1e-6 * max(1.0, ref_s0), f"lead {lead}: header sigma0 from the finite points ({s['detector']['sigma0_raw']} vs {ref_s0})")
    check(s["detected_anomalies"]["nonfinite"] == lead, f"lead {lead}: nonfinite count")
# missing values scattered through the first points: the estimate waits for 64 finite points
sc = list(base)
for i in range(0, 120, 3):
    sc[i] = None
write_vals("lead_scatter.csv", sc)
enc("lead_scatter.csv", "lead_scatter.splg", "--column", "value", "--allow-missing")
got, _ = flagged("lead_scatter.splg")
s0 = js("summary", w("lead_scatter.splg"))["detector"]["sigma0_raw"]
print(f"  every third of the first 120 missing: {len(got)} flagged, sigma0 {s0}")
check(got == ref and 0.7 * ref_s0 < s0 < 1.4 * ref_s0, f"scattered: about the same decisions ({sorted(got ^ ref)[:8]}, sigma0 {s0})")
# more separate gaps than the warm-up holds (16): still lossless and sane
mg = list(base)
for i in range(0, 200, 2):
    mg[i] = None
write_vals("lead_many.csv", mg)
enc("lead_many.csv", "lead_many.splg", "--column", "value", "--allow-missing")
got, _ = flagged("lead_many.splg")
dv = run("decode", w("lead_many.splg")).stdout.decode().splitlines()
src = open(w("lead_many.csv")).read().splitlines()
check(len(dv) == len(src) and all(x.split(",")[-1] == "NaN" if not y.split(",")[-1] else float(x.split(",")[-1]) == float(y.split(",")[-1]) for x, y in zip(dv[1:], src[1:])), f"many gaps: decode returns every value ({len(dv)} lines)")
check(len(got) < 3 * len(ref) + 5, f"many gaps: no flood of anomalies ({len(got)})")

print("[10] second field report: missing points are not anomalies in zoom, trend pinning, order witness, adaptive note")
# C: zoom shows missing points with is_anomaly 0 (summary does not count them either)
z = js("zoom", w("gap.splg"), "--start", 0, "--count", 100000, "--json")
nan_rows = [r for r in z["rows"] if r[1] == "NaN"]
check(len(nan_rows) > 0 and all(r[-1] == 0 for r in nan_rows), f"missing points: is_anomaly 0 ({len(nan_rows)} rows)")
zc = run("zoom", w("gap.splg"), "--start", 0, "--count", 100000, "--csv").stdout.decode().splitlines()
check(all(l.endswith(",0") for l in zc if ",NaN," in l), "missing points: is_anomaly 0 in CSV too")
# B: a short dip before the real step must not capture the segment
rnd = random.Random(5)
st = [48.2 + rnd.gauss(0, 0.15) if i < 1000 else 47.6 + rnd.gauss(0, 0.15) for i in range(3000)]
for j in (976, 977, 978):
    st[j] = 47.45
write_vals("step_dip.csv", st)
enc("step_dip.csv", "step_dip.splg", "--column", "value")
sg = trends("step_dip.splg").get("segments") or []
print(f"  step with an earlier dip: {[(g['start'], g['end']) for g in sg]}")
check(len(sg) == 1 and 990 <= sg[0]["start"] <= 1000 and sg[0]["end"] <= 1010, f"step_dip: the segment is at the step ({sg})")
check(all((g["level_after"] - g["level_before"]) * (1 if g["direction"] == "up" else -1) > 0 for g in sg), "levels agree with the direction")
# D: three points an hour late in a regular 15-minute log are the late ones, not the correct points before them
import datetime as dt
t0 = dt.datetime(2026, 11, 5, 17, 30, tzinfo=dt.timezone(dt.timedelta(hours=9)))
def write_times(name, times):
    with open(w(name), "w", newline="\n") as f:
        f.write("time,value\n")
        for i, t in enumerate(times):
            f.write(f"{t.isoformat()},{10 + (i % 7) * 0.1:.2f}\n")
tl = [t0 + dt.timedelta(minutes=15 * i) for i in range(200)]
for i in (100, 101, 102):
    tl[i] -= dt.timedelta(hours=1)
write_times("late3.csv", tl)
run("encode", w("late3.csv"), w("late3.splg"), "--keep-time", "--quiet")
v = js("verify", w("late3.splg"))["order"]
check(v["outliers"] == 3 and v["late"] == 3 and [x["index"] for x in v["listed"]] == [100, 101, 102], f"late points listed ({v.get('listed')})")
tj = [t0 + dt.timedelta(minutes=15 * i) for i in range(200)]
tj[50] += dt.timedelta(hours=3)
write_times("ahead1.csv", tj)
run("encode", w("ahead1.csv"), w("ahead1.splg"), "--keep-time", "--quiet")
v = js("verify", w("ahead1.splg"))["order"]
check(v["outliers"] == 1 and v["jumped_ahead"] == 1 and v["listed"][0]["index"] == 50, f"jump ahead still found ({v.get('listed')})")
# A: adaptive files carry a note on their sensitivity
flat = [round(-38.8 + rnd.gauss(0, 0.25), 2) for _ in range(3000)]
write_vals("flat.csv", flat)
enc("flat.csv", "flat_ad.splg", "--column", "value", "--adaptive")
d = js("summary", w("flat_ad.splg"))["detector"]
check("1.7x" in d.get("adaptive_note", "") and "without --adaptive" in d["adaptive_note"], f"adaptive note on a flat series ({d.get('adaptive_note')})")
check("adaptive_note" not in js("summary", w("lead_ref.splg"))["detector"], "no note for the fixed threshold")

print(f"{checks} checks")
print("result: all passed" if not fails else f"result: {fails} FAILED")
sys.exit(1 if fails else 0)
