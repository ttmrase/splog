#!/usr/bin/env python3
"""Tests for summary --plateaus (short level shifts that return).
Usage: python3 test_plateaus.py <splog> <work dir>   Needs: Python 3.8+ (standard library only)

(日本語) summary --plateaus（短く水準がずれて戻る台地）のテスト。"""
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


def make(name, xs, extra=()):
    with open(w(name + ".csv"), "w") as f:
        for x in xs:
            f.write("nan\n" if math.isnan(x) else f"{x:.3f}\n")
    run("encode", w(name + ".csv"), w(name + ".splog"), *extra)
    return w(name + ".splog")


def series(seed, n, adds=(), nan_every=0):
    r = random.Random(seed); out = []
    for i in range(n):
        x = 50 + 10 * math.sin(2 * math.pi * i / 1440) + r.gauss(0, 1)
        for s, e, d in adds:
            if s <= i < e: x += d
        if nan_every and i % nan_every == 7: x = float("nan")
        out.append(x)
    return out


def pl(f):
    return js("summary", f, "--plateaus").get("global", {}).get("plateaus", {})


def near(P, s, e):
    return [x for x in P.get("intervals", []) if x["start"] < e + 32 and x["end"] > s - 32]


# [1] normal data: nothing; without --plateaus nothing else changes
clean = make("clean", series(1, 40000))
P = pl(clean)
check(P.get("intervals_total") == 0, f"[1] clean: {P.get('intervals_total')} {P.get('intervals', [])[:3]}")
check([s["window"] for s in P.get("scales", [])] == [4, 8, 16, 32] and all(s["noise"] > 0 for s in P.get("scales", [])), f"[1] scales: {P.get('scales')}")
plain = js("summary", clean); withp = js("summary", clean, "--plateaus")
check("plateaus" not in plain.get("global", {}), "[1] no plateaus key without --plateaus")
withp.get("global", {}).pop("plateaus", None)
check(plain == withp, "[1] --plateaus changes nothing else in the summary")

# [2] plateaus of 6, 10 and 20 points at 6 sigma, up and down
spots = [(8000, 8006, 6), (16000, 16010, -6), (30000, 30020, 6)]
f = make("plats", series(2, 40000, spots))
P = pl(f)
for s, e, d in spots:
    hit = near(P, s, e)
    check(len(hit) == 1 and hit[0]["direction"] == ("up" if d > 0 else "down"), f"[2] plateau at {s}: {hit}")
    if hit:
        check(abs(hit[0]["level"] - hit[0]["level_around"]) > 3 and hit[0]["score"] > 5, f"[2] level/score at {s}: {hit[0]}")
check(P.get("intervals_total") == 3, f"[2] only the three: {P.get('intervals_total')}")

# [3] a step that stays (one side only) is not a plateau
f = make("step", series(3, 40000, [(20000, 40000, 8)]))
check(not near(pl(f), 20000, 20000), f"[3] step reported as plateau: {near(pl(f), 20000, 20000)}")

# [4] spikes of 2-3 points (the detector's job) are not plateaus
f = make("spk", series(4, 40000, [(10000, 10003, 6), (20000, 20002, -7), (25000, 25003, 30)]))
P = pl(f)
check(not near(P, 10000, 10003) and not near(P, 20000, 20002) and not near(P, 25000, 25003), f"[4] spikes: {P.get('intervals')}")

# [5] short file: only the scales that fit (w + 2K + 1 points) are used
f = make("short", series(5, 50))
P = pl(f)
check(P.get("intervals_total") == 0 and [s["noise"] is None for s in P.get("scales", [])] == [False, True, True, True], f"[5] short: {P}")

# [6] float32 with missing values
f = make("fnan", series(6, 40000, [(12000, 12010, 6)], nan_every=50), extra=("--allow-missing",))
P = pl(f)
check(len(near(P, 12000, 12010)) == 1, f"[6] with NaN: {P.get('intervals')}")

print(f"test_plateaus: {checks - fails}/{checks} ok")
sys.exit(1 if fails else 0)
