#!/usr/bin/env python3
"""Tests for summary --drift (slow drifts out of the range of the start of the file).
Usage: python3 test_drift.py <splog> <work dir>   Needs: Python 3.8+ (standard library only)

(日本語) summary --drift（ファイルの最初の範囲から外れていくゆっくりした漂移）のテスト。"""
import json, math, os, random, subprocess, sys

os.environ["SPLOG_LANG"] = "en"
SPLOG, WORK = sys.argv[1:3]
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
    try:
        return json.loads(run(*args).stdout)
    except ValueError:
        check(False, f"not JSON: {args}")
        return {}


def w(n): return os.path.join(WORK, n)


def make(name, xs, fmt="{:.3f}", extra=()):
    with open(w(name + ".csv"), "w") as f:
        for x in xs:
            f.write("nan\n" if isinstance(x, float) and math.isnan(x) else fmt.format(x) + "\n")
    run("encode", w(name + ".csv"), w(name + ".splog"), *extra)
    return w(name + ".splog")


def series(seed, n, drift=None, nan_every=0):
    r = random.Random(seed); out = []
    for i in range(n):
        x = 50 + 10 * math.sin(2 * math.pi * i / 1440) + r.gauss(0, 1)
        if r.random() < 1 / 2000: x += r.choice((-1, 1)) * 15
        if drift and i >= drift[0]: x += drift[2] * min(1.0, (i - drift[0]) / drift[1])
        if nan_every and i % nan_every == 7: x = float("nan")
        out.append(x)
    return out


def dr(f):
    return js("summary", f, "--drift").get("global", {}).get("drift", {})


# [1] normal data: nothing; without --drift nothing else changes
clean = make("clean", series(1, 40000))
D = dr(clean)
check(D.get("state") == "ok" and D.get("intervals_total") == 0, f"[1] clean: {D}")
check(D.get("window") == 39 and D.get("low") < D.get("high"), f"[1] window/range: {D.get('window')} {D.get('low')} {D.get('high')}")
plain = js("summary", clean); withd = js("summary", clean, "--drift")
check("drift" not in plain.get("global", {}), "[1] no drift key without --drift")
withd.get("global", {}).pop("drift", None)
check(plain == withd, "[1] --drift changes nothing else in the summary")

# [2] [3] a slow leak up / down from point 24000 over 8000 points, by 8 (40% of the daily swing)
for tag, sign, d in (("[2]", 1, "up"), ("[3]", -1, "down")):
    f = make(f"leak{d}", series(2 + sign, 40000, (24000, 8000, sign * 8)))
    D = dr(f)
    iv = [x for x in D.get("intervals", []) if x["direction"] == d and x["alarm"] >= 24000]
    check(D.get("intervals_total", 0) >= 1 and iv, f"{tag} leak: {D}")
    if iv:
        # on a daily cycle the level leaves the range near each peak (or trough), so one interval per day
        check(all(x["start"] <= x["alarm"] < x["end"] for x in iv) and len(iv) >= 4, f"{tag} span: {iv}")
        check((iv[0]["level_change"] > 0) == (sign > 0) and iv[0]["peak"] > 5, f"{tag} change: {iv[0]}")
    check(all(x["alarm"] >= 24000 for x in D.get("intervals", [])), f"{tag} nothing before the leak: {D.get('intervals')}")

# [4] a drift that stays inside the range of the reference (+ margin) is not reported
f = make("inside", series(4, 40000, (24000, 8000, 1)))
check(dr(f).get("intervals_total") == 0, f"[4] inside: {dr(f)}")

# [5] too short for a reference of 16 windows
f = make("short", series(5, 200))
check(dr(f).get("state") == "too_short" and "intervals" not in dr(f), f"[5] short: {dr(f)}")

# [6] counts stored with decimals do not fire (medians move in whole steps)
r = random.Random(6)
def pois(lam):
    L, k, p = math.exp(-lam), 0, 1.0
    while True:
        p *= r.random()
        if p <= L: return k
        k += 1
f = make("counts", [pois(5) for _ in range(100000)], fmt="{:.2f}")
D = dr(f)
check(D.get("state") == "ok" and D.get("intervals_total") == 0 and D.get("noise") >= 1, f"[6] counts: {D}")

# [7] float32 with missing values
f = make("fnan", series(7, 40000, (24000, 8000, 8), nan_every=50), extra=("--allow-missing",))
D = dr(f)
check(any(x["direction"] == "up" and x["alarm"] >= 24000 for x in D.get("intervals", [])), f"[7] with NaN: {D}")

print(f"test_drift: {checks - fails}/{checks} ok")
sys.exit(1 if fails else 0)
