#!/usr/bin/env python3
"""Tests for format v5: every point's time (--keep-time), the order witness and the seal (--seal), and splog verify.
Since v0.4 the encoder writes format v6 by default; these tests write v5 with --version 5 (kept for compatibility) and
check that it is still read and verified exactly as before (test_v6.py covers format v6).
Usage: python3 test_seal.py <splog> <work dir>   Needs: Python 3.8+ (standard library only)

(日本語) 形式 v5（全点の時刻 --keep-time、順序の証人と封印 --seal、splog verify）のテスト。標準ライブラリのみ。"""
import bisect, hashlib, json, os, random, struct, subprocess, sys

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

def w(n): return os.path.join(WORK, n)

def verify(path, *extra, rc=5):   # format v5 files verify as "nonconforming" (no chain, no sealer identity) since v0.4
    p = run("verify", path, *extra, rc=rc)
    return json.loads(p.stdout)

# ---- reference: smallest outlier set (longest non-decreasing subsequence), early/late split
def ref_order(t):
    tails, tails_i, pred = [], [], [-1] * len(t)
    for i, x in enumerate(t):
        L = bisect.bisect_right(tails, x)
        if L: pred[i] = tails_i[L - 1]
        if L == len(tails): tails.append(x); tails_i.append(i)
        else: tails[L] = x; tails_i[L] = i
    keep = [False] * len(t)
    j = tails_i[-1]
    while j >= 0: keep[j] = True; j = pred[j]
    M = None; early = 0; late = []
    for i, x in enumerate(t):
        if keep[i]: M = x; continue
        if M is not None and x < M: late.append(M - x)
        else: early += 1
    back = [t[i - 1] - t[i] for i in range(1, len(t)) if t[i] < t[i - 1]]
    return dict(k=len(t) - len(tails), early=early, late=late, back=len(back), maxback=max(back, default=0))

def iso(ns):   # UTC, 9 fraction digits
    s, f = divmod(ns, 10**9)
    import datetime
    d = datetime.datetime(1970, 1, 1) + datetime.timedelta(seconds=s)
    return d.strftime("%Y-%m-%dT%H:%M:%S") + f".{f:09d}Z"

def write_csv(path, t, vals):
    with open(path, "w", newline="") as f:
        f.write("time,value\n")
        for x, v in zip(t, vals): f.write(f"{iso(x)},{v}\n")

def parse_time(s):   # decode output -> ns (UTC, "Z")
    import datetime
    s = s.rstrip("Z")
    frac = 0
    if "." in s:
        s, fr = s.split("."); frac = int((fr + "000000000")[:9])
    d = datetime.datetime.strptime(s, "%Y-%m-%dT%H:%M:%S")
    return int((d - datetime.datetime(1970, 1, 1)).total_seconds()) * 10**9 + frac

def decode_times(path):
    p = run("decode", path)
    lines = p.stdout.decode().splitlines()
    check(lines[0] == "index,time,value", f"decode header {lines[0]}")
    return [parse_time(l.split(",")[1]) for l in lines[1:]]

rng = random.Random(11)
T0 = 1_796_000_000 * 10**9
P = 10**6   # 1 kHz

def patterns(n):
    base = [T0 + i * P for i in range(n)]
    out = {}
    t = base[:]
    for i in rng.sample(range(n), n // 100): t[i] -= rng.randint(1, 50) * P
    out["late1pct"] = t
    out["ntp_back"] = [x if i < n // 2 else x - 5 * 10**9 for i, x in enumerate(base)]
    t = base[:]; t[1000] += 365 * 86400 * 10**9
    out["future_glitch"] = t
    t = base[:]
    for i in range(0, n - 8, 8): t[i:i + 8] = sorted(t[i:i + 8], reverse=True)
    out["batch8_rev"] = t
    t = [T0 + i * P + rng.randint(-300, 300) for i in range(n)]   # ns jitter, still in order
    out["jitter_sorted"] = t
    return out

print("[1] time stream round trip and order witness (5 patterns)")
n = 30000
sizes = {}
PATS = patterns(n)
for name, t in PATS.items():
    vals = [f"{20 + (i % 50) / 10:.1f}" for i in range(n)]
    csv = w(f"{name}.csv"); f4 = w(f"{name}_v4.splog"); f5 = w(f"{name}_v5.splog")
    write_csv(csv, t, vals)
    p4 = subprocess.run([SPLOG, "encode", csv, f4, "--quiet", "--version", "4"], capture_output=True)   # v4 refuses times whose median interval is not positive
    run("encode", csv, f5, "--seal", "--quiet", "--version", "5")
    sizes[name] = (os.path.getsize(f4) if p4.returncode == 0 else None, os.path.getsize(f5))
    got = decode_times(f5)
    check(got == t, f"{name}: decoded times differ from the source")
    v = verify(f5, "--tolerance", "8ms", "--list", "100000")
    r = ref_order(t)
    check(v["verdict"] == "nonconforming" and v["status"] == "ok", f"{name}: verdict {v['verdict']} {v['problems']}")
    check(v["seal"]["content_sha256_ok"] and v["seal"]["stats_match"], f"{name}: seal checks")
    o = v["order"]
    check(o["outliers"] == r["k"], f"{name}: outliers {o['outliers']} != minimal {r['k']}")
    # which minimal set is stored may differ from the classic choice (ties prefer points on the regular grid, v0.4):
    # check that the listed set is minimal and valid, and that the split follows from it
    R = {x["index"] for x in o.get("listed", [])}
    M = None; early = 0; late = []; valid = True
    for i, x in enumerate(t):
        if i not in R:
            if M is not None and x < M: valid = False
            M = x; continue
        if M is not None and x < M: late.append(M - x)
        else: early += 1
    check(valid, f"{name}: the times without the listed points never decrease")
    check(o["jumped_ahead"] == early and o["late"] == len(late), f"{name}: early/late split")
    check(abs(o["max_lateness_s"] - max(late, default=0) / 1e9) < 1e-9, f"{name}: max lateness")
    check(o["backward_steps"] == r["back"], f"{name}: backward steps")
    check(o["outliers_beyond_tolerance"] == early + sum(1 for x in late if x > 8 * P), f"{name}: tolerance count")
    if name == "late1pct":   # the points moved earlier are the ones listed, all as late
        check(all(t[i] != T0 + i * P for i in R) and early == 0, f"late1pct: the moved points are listed as late ({early} early)")
    check(o["witness_ok"] and o["listed_all"] and len(o["listed"]) == r["k"], f"{name}: witness / list")
    fsha = hashlib.sha256(open(f5, "rb").read()).hexdigest()
    check(v["file_sha256"] == fsha, f"{name}: file_sha256")
    v = verify(f5, "--expect", fsha.upper())
    check(v["expect"]["match"], f"{name}: --expect")
    print(f"  {name:14s} k={r['k']:6d} v4={str(sizes[name][0]):>7s} B  v5={sizes[name][1]:7d} B")
check(sizes["batch8_rev"][1] > 0, "sizes")

print("[2] --version 4 still writes v4 (the default is v6); --keep-time alone")
t = PATS["late1pct"]
csv = w("late1pct.csv")
p1 = run("encode", csv, w("x4.splog"), "--quiet", "--version", "4")
check(open(w("x4.splog"), "rb").read()[4] == 4, "--version 4 writes format v4")
run("encode", csv, w("x6.splog"), "--quiet")
check(open(w("x6.splog"), "rb").read()[4] == 6, "default is format v6")
run("encode", csv, w("k5.splog"), "--keep-time", "--quiet", "--version", "5")
b = open(w("k5.splog"), "rb").read()
check(b[4] == 5 and b[41] == 1, "keep-time: v5, time flag only")
v = verify(w("k5.splog"))
check(v["verdict"] == "nonconforming" and not v["sealed"] and v["time_stream"]["complete"] and "note" in v, "keep-time verify")
check(decode_times(w("k5.splog")) == t, "keep-time times")
# zoom has exact row times
z = json.loads(run("zoom", w("k5.splog"), "--start", 4095, "--count", 3).stdout)
check(z["time_rule"].startswith("exact") and [parse_time(x) for x in z["row_times"]] == t[4095:4098], "zoom row_times across a block boundary")
run("encode", csv, w("bad.splog"), "--keep-time", "--version", "3", rc=2)
with open(w("raw.bin"), "wb") as f: f.write(struct.pack("<1000i", *range(1000)))
run("encode", w("raw.bin"), w("raw5.splog"), "--keep-time", "--version", "5", rc=2)   # no time column
run("encode", w("raw.bin"), w("raw5.splog"), "--seal", "--quiet", "--version", "5")    # seal only
v = verify(w("raw5.splog"))
check(v["verdict"] == "nonconforming" and v["sealed"] and not v["time_stream"]["present"] and "order" not in v, "raw input: seal without time")
check(v["seal"]["stats_match"], "raw seal stats")

# ---- tampering
def crc32c(data, crc=0):
    crc ^= 0xFFFFFFFF
    for b in data:
        crc ^= b
        for _ in range(8): crc = (crc >> 1) ^ (0x82F63B78 & -(crc & 1))
    return crc ^ 0xFFFFFFFF

def walk(b):
    """file v5 -> list of (kind, offset, length)"""
    off = 256; out = []
    while off < len(b):
        m = b[off:off + 4]
        if m == b"SPLX":
            L = struct.unpack_from("<I", b, off + 20)[0]; out.append(("X" + str(b[off + 4]), off, 32 + L)); off += 32 + L
        elif m == b"SPLE":
            out.append(("E", off, 24)); off += 24
        else:
            la, lb = struct.unpack_from("<II", b, off + 8); out.append(("B", off, 64 + la + lb)); off += 64 + la + lb
    return out

print("[3] tampering is detected")
good = open(w("late1pct_v5.splog"), "rb").read()
fsha = hashlib.sha256(good).hexdigest()
parts = walk(good)
check([k for k, _, _ in parts][:3] == ["X1", "B", "X1"] and parts[-2][0] == "X2" and parts[-1][0] == "E", f"layout {[k for k, _, _ in parts][:4]}")
# (a) a flipped payload bit: CRC catches it
bad = bytearray(good); bo = parts[1][1]; bad[bo + 64 + 5] ^= 1
open(w("t_a.splog"), "wb").write(bad)
v = verify(w("t_a.splog"), rc=1)
check(v["verdict"] == "failed" and v["status"] == "corrupt", "flipped bit -> corrupt")
# (b) a deliberate edit with every CRC fixed (block mean changed): only the seal's SHA-256 catches it
bad = bytearray(good)
struct.pack_into("<d", bad, bo + 40, 123.0)
struct.pack_into("<I", bad, bo + 60, crc32c(bytes(bad[bo:bo + 60])))
chain = 0
for k, o, L in parts:
    if k == "B": chain = crc32c(bytes(bad[o + 60:o + 64]), chain)
eo = parts[-1][1]
struct.pack_into("<I", bad, eo + 16, chain); struct.pack_into("<I", bad, eo + 20, crc32c(bytes(bad[eo:eo + 20])))
open(w("t_b.splog"), "wb").write(bad)
v = verify(w("t_b.splog"), rc=1)
check(v["status"] == "ok" and not v["seal"]["content_sha256_ok"] and v["verdict"] == "failed", f"CRC-fixed edit -> seal mismatch {v.get('problems')}")
# (c) a time record removed: the time stream is incomplete
k, o, L = parts[2]
bad = good[:o] + good[o + L:]
open(w("t_c.splog"), "wb").write(bad)
v = verify(w("t_c.splog"), rc=1)
check(not v["time_stream"]["complete"] and v["verdict"] == "failed", "removed time record")
# (d) seal stripped and the header flag cleared: self-consistent, but --expect against the kept value fails
k, o, L = parts[-2]
bad = bytearray(good[:o] + good[o + L:])
bad[41] = 1; struct.pack_into("<I", bad, 252, crc32c(bytes(bad[:252])))
open(w("t_d.splog"), "wb").write(bad)
v = verify(w("t_d.splog"))
check(v["verdict"] == "nonconforming" and not v["sealed"], "stripped seal alone looks like an unsealed file")
v = verify(w("t_d.splog"), "--expect", fsha, rc=1)
check(not v["expect"]["match"] and v["verdict"] == "failed", "stripped seal caught by --expect")
# (e) re-encoded from an edited source: a new self-consistent seal, caught only by --expect
t2 = list(t); t2[100] -= 7 * P
write_csv(w("edited.csv"), t2, [f"{20 + (i % 50) / 10:.1f}" for i in range(n)])
run("encode", w("edited.csv"), w("t_e.splog"), "--seal", "--quiet", "--version", "5")
v = verify(w("t_e.splog"))
check(v["verdict"] == "nonconforming", "re-encoded file is self-consistent")
v = verify(w("t_e.splog"), "--expect", fsha, rc=1)
check(not v["expect"]["match"], "re-encoded file caught by --expect")
# (f) truncated: complete blocks still decode with exact times; verify fails
cut = parts[5][1] + 10
open(w("t_f.splog"), "wb").write(good[:cut])
v = verify(w("t_f.splog"), rc=1)
check(v["status"] == "truncated" and v["verdict"] == "failed", "truncated")
p = subprocess.run([SPLOG, "decode", w("t_f.splog")], capture_output=True)
lines = p.stdout.decode().splitlines()[1:]
check(len(lines) > 0 and all(parse_time(l.split(",")[1]) == t[i] for i, l in enumerate(lines)), "truncated: exact times of the complete blocks")

print("[4] summary / info read v5")
s = json.loads(run("summary", w("late1pct_v5.splog")).stdout)
check(s["status"] == "ok" and s["format_version"] == 5 and s["valid_samples"] == n, "summary v5")
check(s["series"]["time_axis"].get("exact_times") is True, "summary: exact times")
check(s["order"]["outliers"] == ref_order(t)["k"] and s["order"]["sealed"] and s["order"]["witness_ok"], "summary: order section")
g = s["global"]
check(parse_time(g["mainline_min_time"]) == t[g["mainline_min_index"]] and parse_time(g["mainline_max_time"]) == t[g["mainline_max_index"]], "summary: *_time are the stored times")
fo = s["order"]["first_outliers"][0]
check(parse_time(fo["time"]) == t[fo["index"]], "summary: outlier time")
s4 = json.loads(run("summary", w("x4.splog")).stdout)
check("order" not in s4 and s4["format_version"] == 4, "summary v4 has no order section")
i = json.loads(run("info", w("late1pct_v5.splog")).stdout)
check(i["format_version"] == 5 and i.get("sealed") is True and i.get("time_stream") is True, f"info v5 {i}")

print("[5] random damage never crashes (verify / decode / summary / zoom exit 0, 1 or 5)")
frng = random.Random(5)
bad_rc = 0
for it in range(150):
    b = bytearray(good)
    mode = it % 3
    if mode == 0:
        for _ in range(frng.randint(1, 4)): b[frng.randrange(len(b))] ^= 1 << frng.randrange(8)
    elif mode == 1:
        b = b[:frng.randrange(256, len(b))]
    else:   # damage inside an extension record header or payload
        k, o, L = frng.choice([x for x in parts if x[0].startswith("X")])
        b[o + frng.randrange(L)] ^= 1 << frng.randrange(8)
    fn = w("fuzz.splog"); open(fn, "wb").write(b)
    for args in (["verify", fn], ["decode", fn], ["summary", fn], ["zoom", fn, "--start", "4000", "--count", "200"]):
        p = subprocess.run([SPLOG, *args], capture_output=True)
        if p.returncode not in (0, 1, 5): bad_rc += 1; print("  rc", p.returncode, args[0], mode, p.stderr.decode("utf-8", "replace")[:200])
check(bad_rc == 0, f"fuzz: {bad_rc} runs exited with something other than 0/1/5")

print(f"{checks} checks, {fails} failed")
sys.exit(1 if fails else 0)
