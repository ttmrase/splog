#!/usr/bin/env python3
"""Tests for summary --baseline (window medians compared with the range of a normal-operation file).
Usage: python3 test_baseline.py <splog> <work dir>   Needs: Python 3.8+ (standard library only)

(日本語) summary --baseline（正常時のファイルの窓中央値の範囲と比べる）のテスト。"""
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


def series(seed, n, shift=None, nan_every=0):
    r = random.Random(seed); out = []
    for i in range(n):
        x = 50 + 10 * math.sin(2 * math.pi * i / 1440) + r.gauss(0, 1)
        if r.random() < 1 / 2000: x += r.choice((-1, 1)) * 15   # spikes: must not count
        if shift and shift[0] <= i < shift[1]: x += shift[2]
        if nan_every and i % nan_every == 7: x = float("nan")
        out.append(x)
    return out


def bl(target, base, *more):
    return js("summary", target, "--baseline", base, *more).get("global", {}).get("baseline", {})


base = make("base", series(1, 40000))
same = make("same", series(2, 40000))
up = make("up", series(3, 40000, (20000, 24000, 25)))
down = make("down", series(4, 40000, (8000, 12000, -25)))

# [1] same process: compared, nothing outside; the rest of the summary is unchanged
B = bl(same, base)
check(B.get("state") == "ok" and B.get("intervals_total") == 0, f"[1] same process: {B}")
check(B.get("window") == 156 and B.get("baseline_windows") == 256, f"[1] window: {B.get('window')} {B.get('baseline_windows')}")
check(B.get("low") < B.get("high") and B.get("margin") > 0, f"[1] range: {B}")
plain = js("summary", same)
withb = js("summary", same, "--baseline", base)
check("baseline" not in plain.get("global", {}), "[1] no baseline key without --baseline")
withb.get("global", {}).pop("baseline", None)
check(plain == withb, "[1] --baseline changes nothing else in the summary")

# [2] [3] a sustained shift above / below the normal range
for tag, f, side, s, e in (("[2]", up, "above", 20000, 24000), ("[3]", down, "below", 8000, 12000)):
    B = bl(f, base)
    iv = B.get("intervals", [])
    check(B.get("intervals_total") == 1 and len(iv) == 1, f"{tag} one interval: {B}")
    if iv:
        x = iv[0]
        check(x["side"] == side and x["start"] < e and x["end"] > s, f"{tag} where: {x}")
        check(x["length"] == x["end"] - x["start"] and x["beyond_range"] > 10, f"{tag} size: {x}")

# [4] baseline that cannot be opened / is too short; target too short
B = bl(same, w("nope.splog"))
check(B.get("state") == "cannot_open" and "intervals" not in B, f"[4] cannot open: {B}")
short = make("short", series(5, 100))
B = bl(same, short)
check(B.get("state") == "baseline_too_short", f"[4] short baseline: {B}")
B = bl(short, base)
check(B.get("state") == "target_too_short", f"[4] short target: {B}")
with open(w("junk.splog"), "wb") as f: f.write(b"not a splog file at all" * 10)
B = bl(same, w("junk.splog"))
check(B.get("state") == "unreadable", f"[4] unreadable: {B}")

# [5] float32 baseline with missing values against a scaled int32 target: compared in real units
fb = make("fbase", series(6, 40000, nan_every=50), extra=("--allow-missing",))
B = bl(same, fb)
check(B.get("state") == "ok" and B.get("intervals_total") == 0, f"[5] f32 baseline, same: {B}")
B = bl(up, fb)
check(B.get("intervals_total") == 1 and B["intervals"][0]["side"] == "above", f"[5] f32 baseline, up: {B}")
B = bl(fb, base)
check(B.get("state") == "ok" and B.get("intervals_total") == 0, f"[5] f32 target with NaN: {B}")

# [6] integer counts: window medians move in whole steps, so one step is the least margin
r = random.Random(7)
def pois(lam):
    L, k, p = math.exp(-lam), 0, 1.0
    while True:
        p *= r.random()
        if p <= L: return k
        k += 1
cb = make("cbase", [pois(5) for _ in range(40000)], fmt="{:d}")
ct = make("ctarget", [pois(5) for _ in range(40000)], fmt="{:d}")
B = bl(ct, cb)
check(B.get("state") == "ok" and B.get("intervals_total") == 0 and B.get("margin") >= 1, f"[6] counts: {B}")

print(f"test_baseline: {checks - fails}/{checks} ok")
sys.exit(1 if fails else 0)
