#!/usr/bin/env python3
"""Tests for splog-cli (the JSON schema v1 contract, and correct values, anomaly flags and status).
Usage: python3 test_cli.py <splog-cli> <splog_enc> <data dir> <work dir>
Ground truth: data/*.{i32,f32} (raw values) and data/*.isb_fixed8 / isb_adapt6 (decisions of the Python detector, identical to the C++ one)."""
import json, os, random, struct, subprocess, sys
import numpy as np

os.environ["SPLOG_LANG"] = "en"   # deterministic message language

CLI, ENC, DATA, WORK = sys.argv[1:5]
os.makedirs(WORK, exist_ok=True)
rng = random.Random(1201)
fails = 0
checks = 0

def check(cond, msg):
    global fails, checks
    checks += 1
    if not cond:
        fails += 1
        print("FAIL", msg)   # print every failure

def reject_const(x):   # no bare NaN / Infinity in the JSON
    raise ValueError("bare constant " + x)

def run(*args, rc_ok=(0, 1)):
    p = subprocess.run([CLI, *args], capture_output=True, text=True)
    check(p.returncode in rc_ok, f"rc {p.returncode} for {args}: {p.stderr[:200]}")
    return p

def js(*args, rc_ok=(0, 1)):
    p = run(*args, rc_ok=rc_ok)
    try:
        d = json.loads(p.stdout, parse_constant=reject_const)
    except Exception as e:
        check(False, f"json {args}: {e} {p.stdout[:200]}"); return {}, p.returncode
    check(d.get("schema_version") == 1, f"schema_version {args}")
    return d, p.returncode

def enc(src, dst, *opts):
    subprocess.run([ENC, src, dst, *opts], check=True, capture_output=True)

def blocks_of(path):   # version 3 block boundaries (offset, n, nb, la, lb)
    b = open(path, "rb").read()
    off, out = {1: 16, 2: 16, 3: 48}.get(b[4], 256), []   # file header length (256 B for version 4)
    while struct.unpack_from("<I", b, off)[0] != 0x454C5053:
        n, nb, la, lb = struct.unpack_from("<4I", b, off)
        out.append((off, n, nb, la, lb)); off += 64 + la + lb
    return b, out, off

def val_of(raw_u32, f32):
    if f32: return struct.unpack("<f", struct.pack("<I", raw_u32))[0]
    return struct.unpack("<i", struct.pack("<I", raw_u32))[0]

def row_ok(row, i, raw, isb, f32):
    if row[0] != i: return False
    if f32:
        if row[2] != "0x%08x" % raw[i]: return False
        v = val_of(int(raw[i]), True)
        if v != v: ok = row[1] == "NaN"
        elif v in (float("inf"), float("-inf")): ok = row[1] == ("Inf" if v > 0 else "-Inf")
        else: ok = struct.unpack("<f", struct.pack("<f", row[1]))[0] == v
        return ok and row[3] == isb[i]
    return row[1] == val_of(int(raw[i]), False) and row[2] == isb[i]

def runs(mask, gap=0):
    idx = np.flatnonzero(mask)
    if len(idx) == 0: return 0, 0
    d = np.diff(idx)
    ev = 1 + int(np.sum(d > gap + 1))
    mr, cur = 1, 1
    for x in d:
        cur = cur + 1 if x == 1 else 1; mr = max(mr, cur)
    return ev, mr

names = ["sensor_i32_1pct", "sensor_i32_5pct", "sensor_f32_1pct", "sensor_f32_5pct", "xrd_i32", "ftir_f32", "rail_i32_1pct", "rail_i32_5pct"]
for nm in names:
    f32 = "f32" in nm
    src = f"{DATA}/{nm}.{'f32' if f32 else 'i32'}"
    raw = np.fromfile(src, dtype=np.uint32)
    N = len(raw)
    for mode, k, isbname in (("fixed", "8", "isb_fixed8"), ("adapt", "6", "isb_adapt6")):
        isb = np.fromfile(f"{DATA}/{nm}.{isbname}", dtype=np.uint8)
        path = f"{WORK}/{nm}_{mode}.splg"
        enc(src, path, *(["--f32"] if f32 else []), "--k", k, *(["--adaptive"] if mode == "adapt" else []))
        # ---- summary
        s, rc = js("summary", path, "--max-steps", "1000")
        da = s["detected_anomalies"]
        check(rc == 0 and s["status"] == "ok" and s["valid_samples"] == N and s["expected_samples"] == N and s["corrupt_blocks"] == [], f"{nm} {mode} health")
        check(s["detector"]["known"] and s["detector"]["k"] == float(k) and s["detector"]["adaptive"] == (mode == "adapt") and s["detector"]["M"] == 3
              and s["detector"]["L"] == 3 and s["detector"]["step_rule"] == 2.0 and s["detector"]["sigma0_raw"] > 0, f"{nm} detector")
        ev, mr = runs(isb)
        check(da["count"] == int(isb.sum()) and da["max_run"] == mr and da["events"] == ev, f"{nm} {mode} count {da['count']}/{isb.sum()} run {da['max_run']}/{mr} ev {da['events']}/{ev}")
        check(abs(da["rate"] - isb.sum() / N) < 1e-12, f"{nm} rate")
        check(sum(da["amplitude_sigma_hist"].values()) == da["count"], f"{nm} hist sum")
        check(abs(sum(da["anomaly_share_by_decile"]) - 1) < 0.01 or da["count"] == 0, f"{nm} deciles share")
        check("by_position_deciles" not in da, f"{nm} old deciles name removed")
        # stuck-value candidates: check count, first and last position and per-decile counts against the raw data
        for cand in da["stuck_value_candidates"]:
            vr = (int(cand["value"]["bits"], 16) if f32 else cand["value"] & 0xFFFFFFFF)
            pos = np.flatnonzero((raw == vr) & (isb == 1))
            dec = np.bincount(np.minimum(9, pos * 10 // N), minlength=10).tolist()
            check(cand["count"] == len(pos) and cand["first_index"] == int(pos[0]) and cand["last_index"] == int(pos[-1]) and cand["count_by_decile"] == dec,
                  f"{nm} {mode} stuck position {cand['count']} {len(pos)}")
        s2, _ = js("summary", path, "--merge-gap", "5")
        check(s2["detected_anomalies"]["events"] == runs(isb, 5)[0] and s2["detected_anomalies"]["merge_gap"] == 5, f"{nm} merge-gap")
        # mainline min / max / mean (points not in B)
        main = raw[isb == 0]
        dom = (np.where(main & 0x80000000, ~main, main | 0x80000000) if f32 else (main ^ 0x80000000)).astype(np.uint32)
        g = s["global"]
        mn, mx = int(main[np.argmin(dom)]), int(main[np.argmax(dom)])
        def raw_of(v): return int(v["bits"], 16) if f32 else (v & 0xFFFFFFFF)
        vals = main.view(np.float32).astype(np.float64) if f32 else main.view(np.int32).astype(np.float64)
        check(g["mainline_samples"] == len(main) and raw_of(g["mainline_min"]) == mn and raw_of(g["mainline_max"]) == mx, f"{nm} global min/max")
        midx = np.flatnonzero(isb == 0)
        check(g["mainline_min_block"] == int(midx[np.flatnonzero(dom == dom.min())[0]]) // 4096 and
              g["mainline_max_block"] == int(midx[np.flatnonzero(dom == dom.max())[0]]) // 4096, f"{nm} global min/max block")
        check(g["mainline_min_index"] == int(midx[np.flatnonzero(dom == dom.min())[0]]) and
              g["mainline_max_index"] == int(midx[np.flatnonzero(dom == dom.max())[0]]), f"{nm} global min/max index")
        def run_of(i0):   # run containing i0 where the same raw value continues
            lo_, hi_ = i0, i0 + 1
            while lo_ > 0 and raw[lo_ - 1] == raw[i0]: lo_ -= 1
            while hi_ < N and raw[hi_] == raw[i0]: hi_ += 1
            return {"start": lo_, "end": hi_, "length": hi_ - lo_}
        check(g["mainline_min_run"] == run_of(g["mainline_min_index"]) and g["mainline_max_run"] == run_of(g["mainline_max_index"]), f"{nm} min/max run")
        stuck_raw = {(int(c["value"]["bits"], 16) if f32 else c["value"] & 0xFFFFFFFF) for c in da["stuck_value_candidates"]}
        check(abs(g["mainline_mean"] - vals.mean()) <= 1e-8 * max(1, abs(vals.mean())), f"{nm} global mean {g['mainline_mean']} {vals.mean()}")
        # top_events: each is an anomaly, sorted by |diff| descending
        te = da["top_events"]
        check(all(isb[e["peak_index"]] == 1 and e["start"] <= e["peak_index"] < e["start"] + e["duration"] for e in te), f"{nm} events in B")
        check(all(abs(te[i]["diff_from_block_mean"]) >= abs(te[i + 1]["diff_from_block_mean"]) for i in range(len(te) - 1)), f"{nm} events order")
        check(all(raw_of(e["peak"]) == int(raw[e["peak_index"]]) for e in te), f"{nm} event peak value")
        check(all(int(raw[e["peak_index"]]) not in stuck_raw for e in te), f"{nm} top_events exclude stuck values")
        se, _ = js("summary", path, "--all-events")
        check(len(se["detected_anomalies"]["top_events"]) + se["detected_anomalies"]["top_events_excluded_stuck_events"] == ev, f"{nm} all-events + excluded = events")
        # notable_blocks: step-only blocks are not listed. min_index / max_index are the first mainline points in the block with the min / max value
        for b in s["notable_blocks"]:
            check(b["reasons"] != ["step"] and len(b["reasons"]) > 0, f"{nm} notable not step-only {b['reasons']}")
            if "min_index" in b:
                lo_, hi_ = b["start"], b["end"]
                mi, ma = b["min_index"], b["max_index"]
                seg = np.arange(lo_, hi_)
                segm = seg[isb[lo_:hi_] == 0]
                check(mi is not None and lo_ <= mi < hi_ and isb[mi] == 0 and int(raw[mi]) == raw_of(b["min"]) and
                      int(segm[np.flatnonzero(raw[segm] == raw[mi])[0]]) == mi, f"{nm} notable min_index")
                check(ma is not None and lo_ <= ma < hi_ and isb[ma] == 0 and int(raw[ma]) == raw_of(b["max"]) and
                      int(segm[np.flatnonzero(raw[segm] == raw[ma])[0]]) == ma, f"{nm} notable max_index")
            else:
                check(not any(r.startswith(("range_", "mean_")) for r in b["reasons"]), f"{nm} outlier block has index")
        # all-blocks totals
        sa, _ = js("summary", path, "--all-blocks")
        check(sum(b["anomalies"] for b in sa["blocks"]) == isb.sum() and sa["blocks"][-1]["end"] == N, f"{nm} all-blocks")
        check(all(b["start"] == i * 4096 for i, b in enumerate(sa["blocks"])), f"{nm} all-blocks starts")
        # decile anomaly rates: recompute per the block-apportioning definition, and close to the raw-data rate
        cnt = [0.0] * 10; pts = [0.0] * 10
        for b in sa["blocks"]:
            for k in range(10):
                s0, e0 = N * k // 10, N * (k + 1) // 10
                ov = max(0, min(b["end"], e0) - max(b["start"], s0))
                cnt[k] += b["anomalies"] * ov / (b["end"] - b["start"]); pts[k] += ov
        exact = [isb[N * k // 10: N * (k + 1) // 10].mean() for k in range(10)]
        check(all(abs(da["anomaly_rate_by_decile"][k] - cnt[k] / pts[k]) < 6e-6 for k in range(10)), f"{nm} rate by decile")
        check(all(abs(da["anomaly_rate_by_decile"][k] - exact[k]) < 0.1 * exact[k] + 0.002 for k in range(10)), f"{nm} rate by decile ~ exact")
        sdec = [sum(c_["count_by_decile"][k] for c_ in da["stuck_value_candidates"]) for k in range(10)]
        check(all(abs(da["anomaly_rate_by_decile_excluding_stuck"][k] - max(0.0, cnt[k] - sdec[k]) / pts[k]) < 6e-6 for k in range(10)), f"{nm} rate excl stuck")
        stuck_mask = np.isin(raw, [int(c_["value"]["bits"], 16) if f32 else c_["value"] & 0xFFFFFFFF for c_ in da["stuck_value_candidates"]]) & (isb == 1)
        exact_x = [(isb[N * k // 10: N * (k + 1) // 10].astype(int) - stuck_mask[N * k // 10: N * (k + 1) // 10]).mean() for k in range(10)]
        check(all(abs(da["anomaly_rate_by_decile_excluding_stuck"][k] - exact_x[k]) < 0.1 * exact_x[k] + 0.002 for k in range(10)), f"{nm} rate excl stuck ~ exact")
        # ---- zoom (JSON and CSV)
        for q in range(25):
            st = rng.randrange(N + 50); cnt = rng.choice([1, 2, 7, 100, 4096, 5000, 9000])
            z, rc = js("zoom", path, "--start", str(st), "--count", str(cnt))
            want = max(0, min(N, st + cnt) - st)
            rows = z["rows"]
            ok = z["status"] == "ok" and z["start"] == st and z["end"] == st + cnt and z["returned"] == want and len(rows) == want
            ok = ok and all(row_ok(r, st + j, raw, isb, f32) for j, r in enumerate(rows))
            check(ok, f"{nm} zoom st={st} cnt={cnt} got {len(rows)} want {want} {z.get('status')}")
            if st + cnt > N: check(z.get("data_end") == N, f"{nm} zoom data_end")
        c = rng.randrange(N); w = rng.randrange(1, 40)
        z, _ = js("zoom", path, "--center", str(c), "--window", str(w))
        lo = max(0, c - w)
        check(z["start"] == lo and z["end"] == c + w + 1 and all(row_ok(r, lo + j, raw, isb, f32) for j, r in enumerate(z["rows"])), f"{nm} zoom center")
        st = rng.randrange(N - 600)
        p = run("zoom", path, "--start", str(st), "--count", "600", "--csv")
        lines = [l for l in p.stdout.splitlines() if not l.startswith("#")]
        check(lines[0] == ("index,value,bits,is_anomaly" if f32 else "index,value,is_anomaly") and len(lines) == 601, f"{nm} csv header")
        okc = True
        for j, l in enumerate(lines[1:]):
            parts = l.split(",")
            i = st + j
            if int(parts[0]) != i or int(parts[-1]) != isb[i]: okc = False
            if f32 and parts[2] != "0x%08x" % raw[i]: okc = False
            if not f32 and int(parts[1]) != val_of(int(raw[i]), False): okc = False
        check(okc, f"{nm} csv rows")

# ---- truncated files
print("[truncated]")
nm = "sensor_i32_5pct"; src = f"{DATA}/{nm}.i32"; raw = np.fromfile(src, dtype=np.uint32); isb = np.fromfile(f"{DATA}/{nm}.isb_fixed8", dtype=np.uint8)
full = f"{WORK}/{nm}_fixed.splg"
b, blks, toff = blocks_of(full)
ncut = 0
for q in range(40):
    cp = rng.randrange(blks[0][0], len(b))   # cut after the file header
    if q == 0: cp = toff        # only the trailer is missing
    if q == 1: cp = blks[10][0]  # block boundary
    t = f"{WORK}/cut.splg"; open(t, "wb").write(b[:cp])
    nfull = sum(1 for (off, n, nb, la, lb) in blks if off + 64 + la + lb <= cp)
    valid = min(len(raw), nfull * 4096)
    s, rc = js("summary", t)
    check(rc == 1 and s["status"] == "truncated" and s["valid_samples"] == valid and s["expected_samples"] is None, f"cut {cp}: {s.get('status')} {s.get('valid_samples')} want {valid}")
    check(s["detected_anomalies"]["count"] == int(isb[:valid].sum()), f"cut {cp} count")
    st = max(0, valid - 100)
    z, rc = js("zoom", t, "--start", str(st), "--count", "300")
    check(rc == 1 and z["status"] == "truncated" and z["returned"] == valid - st and all(row_ok(r, st + j, raw, isb, False) for j, r in enumerate(z["rows"])),
          f"cut zoom {cp}: {z.get('status')} {z.get('returned')}")
    ncut += 1

# ---- corruption
print("[corrupt]")
ncor = 0
for q in range(60):
    kind = q % 4
    k = rng.randrange(len(blks) - 1)
    off, n, nb, la, lb = blks[k]
    t = bytearray(b)
    if kind == 0: t[off + 64 + rng.randrange(la)] ^= 1; reason = "crcA_mismatch"
    elif kind == 1:
        if lb == 0: continue
        t[off + 64 + la + rng.randrange(lb)] ^= 1; reason = "crcB_mismatch"
    elif kind == 2: t[off + rng.randrange(60)] ^= 1 << rng.randrange(8); reason = "crcH_mismatch"
    else:   # damage A in 2 blocks
        k2 = (k + 1 + rng.randrange(len(blks) - 2)) % (len(blks) - 1)
        if k2 == k: continue
        t[off + 64 + rng.randrange(la)] ^= 1
        o2, _, _, la2, _ = blks[k2]; t[o2 + 64 + rng.randrange(la2)] ^= 1
        reason = "crcA_mismatch"
    p = f"{WORK}/cor.splg"; open(p, "wb").write(bytes(t))
    s, rc = js("summary", p)
    cb = s.get("corrupt_blocks", [])
    if kind in (0, 1):
        exp_valid = len(raw) - n
        exp_cnt = int(isb.sum() - isb[k * 4096:(k + 1) * 4096].sum())
        check(rc == 1 and s["status"] == "corrupt" and s["valid_samples"] == exp_valid and s["expected_samples"] == len(raw) and
              cb == [{"block": k, "start": k * 4096, "end": k * 4096 + n, "reason": reason}] and s["detected_anomalies"]["count"] == exp_cnt,
              f"corrupt kind={kind} blk={k}: {s.get('status')} {cb} valid {s.get('valid_samples')}")
        if kind == 0:   # with the A CRC check off, it goes unnoticed (checked explicitly)
            s2, rc2 = js("summary", p, "--no-verify-a")
            check(rc2 == 0 and s2["status"] == "ok", "no-verify-a misses A corruption (by design)")
        # zoom: range across the corrupt block
        st = max(0, k * 4096 - 50); cnt = n + 100
        z, rc = js("zoom", p, "--start", str(st), "--count", str(cnt))
        rows = z["rows"]
        exp_idx = [i for i in range(st, min(len(raw), st + cnt)) if not (k * 4096 <= i < k * 4096 + n)]
        check(rc == 1 and z["status"] == "corrupt" and z["corrupt_blocks"] == [{"block": k, "start": k * 4096, "end": k * 4096 + n, "reason": reason}] and
              [r[0] for r in rows] == exp_idx and all(row_ok(r, r[0], raw, isb, False) for r in rows), f"corrupt zoom kind={kind} blk={k} {z.get('corrupt_blocks')}")
        # ranges that do not touch the corruption are ok
        far = (k + 3) % (len(blks) - 1)
        z, rc = js("zoom", p, "--start", str(far * 4096 + 10), "--count", "50")
        check(rc == 0 and z["status"] == "ok" and len(z["rows"]) == 50, f"corrupt far zoom blk={k} far={far}")
    elif kind == 2:
        check(rc == 1 and s["status"] == "corrupt" and s["valid_samples"] == k * 4096 and len(cb) == 1 and cb[0]["block"] == k and
              cb[0]["start"] == k * 4096 and cb[0]["end"] is None and cb[0]["reason"] == reason and cb[0].get("rest_unreadable") is True,
              f"corrupt header blk={k}: {cb} valid {s.get('valid_samples')}")
        z, rc = js("zoom", p, "--start", str(k * 4096 - 10), "--count", "30")
        check(rc == 1 and z["status"] == "corrupt" and len(z["rows"]) == 10 and z["corrupt_blocks"] and z["corrupt_blocks"][0]["reason"] == reason,
              f"corrupt header zoom blk={k} {z.get('corrupt_blocks')}")
    else:
        check(rc == 1 and s["status"] == "corrupt" and len(cb) == 2 and s["valid_samples"] == len(raw) - blks[k][1] - blks[k2][1], f"corrupt 2 blocks {cb}")
    ncor += 1
# file header corruption
t = bytearray(b); t[20] ^= 1; open(f"{WORK}/cor.splg", "wb").write(bytes(t))
s, rc = js("summary", f"{WORK}/cor.splg")
check(rc == 1 and s["status"] == "corrupt" and s["valid_samples"] == 0 and s["corrupt_blocks"][0]["reason"] == "file_header_invalid", "file header corrupt")
# trailer corruption (other than the magic)
t = bytearray(b); t[toff + 8] ^= 1; open(f"{WORK}/cor.splg", "wb").write(bytes(t))
s, rc = js("summary", f"{WORK}/cor.splg")
check(rc == 1 and s["status"] == "corrupt" and s["valid_samples"] == len(raw) and s["corrupt_blocks"][0]["block"] is None and
      s["corrupt_blocks"][0]["reason"] == "trailer_crc_mismatch", f"trailer corrupt {s.get('corrupt_blocks')}")

# ---- compare
print("[compare]")
a = f"{WORK}/sensor_i32_5pct_fixed.splg"; a6 = f"{WORK}/sensor_i32_5pct_adapt.splg"; r1 = f"{WORK}/rail_i32_1pct_fixed.splg"
c, rc = js("compare", a, a)
da = c["detected_anomalies"]
check(rc == 0 and not c["config_mismatch"] and c["config_diff"] == {} and da["delta"] == 0 and da["rate_ratio"] == 1 and c["position_bias"]["max_rate_shift"] == 0
      and c["changed_ranges"] == [] and c["delta_breakdown"] == {**c["delta_breakdown"], "total": 0, "stuck_values": 0, "other": 0}, "compare same")
c, rc = js("compare", a, a6)
check(rc == 0 and c["config_mismatch"] and c["config_diff"] == {"k": [8, 6], "adaptive": [False, True]} and "warning" in c and "detected_anomalies" in c, f"compare mismatch {c.get('config_diff')}")
c, rc = js("compare", a, a6, "--strict", rc_ok=(3,))
check(rc == 3 and c.get("error") == "config_mismatch" and "detected_anomalies" not in c, "compare strict")
c, rc = js("compare", f"{WORK}/sensor_i32_1pct_fixed.splg", r1)
sv = {x["value"]: x["count"] for x in c["stuck_values"]["candidates"]}
isb_r = np.fromfile(f"{DATA}/rail_i32_1pct.isb_fixed8", dtype=np.uint8); raw_r = np.fromfile(f"{DATA}/rail_i32_1pct.i32", dtype=np.int32)
check(sv.get(0, [None, None])[1] == int(((raw_r == 0) & (isb_r == 1)).sum()) and sv.get(99999, [None, None])[1] == int(((raw_r == 99999) & (isb_r == 1)).sum()),
      f"compare stuck {sv}")
check(c["stuck_values"]["zero_valued"][1] == int(((raw_r == 0) & (isb_r == 1)).sum()), "compare zero")
db_ = c["delta_breakdown"]
check(db_["total"] == c["detected_anomalies"]["delta"] and db_["stuck_values"] == sum(x["delta"] for x in c["stuck_values"]["candidates"])
      and db_["stuck_values"] + db_["other"] == db_["total"], f"compare breakdown {db_}")
isb_s = np.fromfile(f"{DATA}/sensor_i32_1pct.isb_fixed8", dtype=np.uint8)
check(len(c["changed_ranges"]) <= 5 and c["changed_ranges_total"] >= len(c["changed_ranges"]), "compare changed_ranges count")
for r_ in c["changed_ranges"]:
    st_, en_ = r_["start"], r_["end"]
    na_, nb_ = int(isb_s[st_:en_].sum()), int(isb_r[st_:en_].sum())
    check(st_ % (8 * 4096) == 0 and r_["anomalies"] == [na_, nb_] and r_["delta"] == nb_ - na_ and abs(r_["rate"][1] - nb_ / (en_ - st_)) < 1e-6,
          f"compare changed range {r_}")
check(c["changed_ranges"] == sorted(c["changed_ranges"], key=lambda r_: r_["start"]), "compare changed ranges sorted")
s1_, _ = js("summary", f"{WORK}/sensor_i32_1pct_fixed.splg"); s2_, _ = js("summary", r1)
check(c["mainline"]["min_index"] == [s1_["global"]["mainline_min_index"], s2_["global"]["mainline_min_index"]] and
      c["mainline"]["max_index"] == [s1_["global"]["mainline_max_index"], s2_["global"]["mainline_max_index"]], "compare mainline index")
c, rc = js("compare", a, f"{WORK}/cor.splg")
check(rc == 1 and c["health"][1]["status"] == "corrupt", "compare with corrupt")
# run of the mainline min: a dropout across a block boundary (is the whole run reported even if a few leading points went to B?)
for lo_d, hi_d in ((4000, 4500), (8190, 8192 + 4096 * 2 + 7), (0, 300)):
    xd = np.fromfile(f"{DATA}/sensor_i32_1pct.i32", dtype=np.int32).copy()
    xd[lo_d:hi_d] = -5
    xd.tofile(f"{WORK}/drop.i32"); enc(f"{WORK}/drop.i32", f"{WORK}/drop.splg", "--k", "8")
    s_, rc = js("summary", f"{WORK}/drop.splg")
    g_ = s_["global"]
    z_, _ = js("zoom", f"{WORK}/drop.splg", "--start", str(lo_d), "--count", str(hi_d - lo_d))
    first_main = next((r[0] for r in z_["rows"] if r[2] == 0), None)
    print(f"  dropout {lo_d}-{hi_d}: first mainline point {first_main}")
    check(rc == 0 and g_["mainline_min"] == -5 and g_["mainline_min_index"] == first_main and
          g_["mainline_min_run"] == {"start": lo_d, "end": hi_d, "length": hi_d - lo_d}, f"dropout run {lo_d}-{hi_d}: {g_.get('mainline_min_run')} idx {g_.get('mainline_min_index')} first_main {first_main}")
# stuck-value candidates: in a quantized signal, common values (neighbours equally common) are not candidates. A real stuck value (0) remains
rq = np.random.default_rng(5)
nq = 300_000
xq = (1000 + np.round(30 * np.sin(2 * np.pi * np.arange(nq) / 300) + rq.normal(0, 1, nq))).astype(np.int64)
spk = rq.choice(nq, nq // 100, replace=False)
xq[spk] += rq.choice([-1, 1], len(spk)) * rq.integers(15, 40, len(spk))
for with_zero in (False, True):
    xz = xq.copy()
    if with_zero: xz[rq.choice(nq, nq // 300, replace=False)] = 0
    xz.astype(np.int32).tofile(f"{WORK}/quant.i32"); enc(f"{WORK}/quant.i32", f"{WORK}/quant.splg")
    s_, rc = js("summary", f"{WORK}/quant.splg")
    sv_ = [c_["value"] for c_ in s_["detected_anomalies"]["stuck_value_candidates"]]
    check(rc == 0 and sv_ == ([0] if with_zero else []), f"quantized stuck candidates (zero={with_zero}): {sv_}")
# changed ranges: add spikes to only part of the same raw data; changed_ranges must point at that part
xs = np.fromfile(f"{DATA}/sensor_i32_1pct.i32", dtype=np.int32).copy()
rg_ = np.random.default_rng(11)
lo_b, hi_b = 32768, 2 * 32768
pos_b = rg_.choice(np.arange(lo_b, hi_b), size=(hi_b - lo_b) // 20, replace=False)
xs[pos_b] += np.where(rg_.random(len(pos_b)) < 0.5, -1, 1) * 300000
xs.tofile(f"{WORK}/burst.i32"); enc(f"{WORK}/burst.i32", f"{WORK}/burst.splg", "--k", "8")
c, rc = js("compare", f"{WORK}/sensor_i32_1pct_fixed.splg", f"{WORK}/burst.splg")
cr = c["changed_ranges"]
check(rc == 0 and len(cr) == 1 and cr[0]["start"] == lo_b and cr[0]["end"] == hi_b
      and cr[0]["delta"] > 0 and c["delta_breakdown"]["other"] == c["detected_anomalies"]["delta"], f"compare burst range {cr}")
z, _ = js("zoom", f"{WORK}/burst.splg", "--start", str(cr[0]["start"]), "--count", str(cr[0]["end"] - cr[0]["start"]))
check(sum(r[2] for r in z["rows"]) == cr[0]["anomalies"][1] and int(isb_s[cr[0]["start"]:cr[0]["end"]].sum()) == cr[0]["anomalies"][0], "compare burst counts")

# ---- versions 1 / 2
print("[v1/2]")
for v in ("1", "2"):
    p = f"{WORK}/v{v}.splg"; enc(f"{DATA}/sensor_f32_1pct.f32", p, "--f32", "--version", v)
    raw = np.fromfile(f"{DATA}/sensor_f32_1pct.f32", dtype=np.uint32); isb = np.fromfile(f"{DATA}/sensor_f32_1pct.isb_fixed8", dtype=np.uint8)
    s, rc = js("summary", p)
    check(rc == 0 and s["format_version"] == int(v) and s["detector"]["known"] is False and s["global"]["stats_available"] is False and
          s["detected_anomalies"]["count"] == int(isb.sum()) and s["a_crc_verified"] == (v == "2") and s["expected_samples"] == (len(raw) if v == "2" else None),
          f"v{v} summary")
    z, _ = js("zoom", p, "--start", "777", "--count", "333")
    check(z["status"] == "ok" and all(row_ok(r, 777 + j, raw, isb, True) for j, r in enumerate(z["rows"])), f"v{v} zoom")

# ---- float special values (NaN / +-Inf / -0.0)
print("[special values]")
x = (np.sin(np.arange(20000) / 50) + np.random.default_rng(3).normal(0, 0.01, 20000)).astype(np.float32)
sp = {1000: np.nan, 2000: np.inf, 3000: -np.inf, 4000: 1e30}
for i, v in sp.items(): x[i] = v
xb = x.view(np.uint32).copy()
xb[5000] = 0x80000000; xb[5001] = 0x7FC00001; xb[6000] = 0x80000000  # -0.0 and a different NaN
xb.tofile(f"{WORK}/spec.f32")
enc(f"{WORK}/spec.f32", f"{WORK}/spec.splg", "--f32")
s, rc = js("summary", f"{WORK}/spec.splg")
check(rc == 0 and s["status"] == "ok" and s["detected_anomalies"]["nonfinite"] >= 3, f"special summary nonfinite {s['detected_anomalies'].get('nonfinite')}")
for st in (995, 1995, 2995, 3995, 4995, 5995):
    z, _ = js("zoom", f"{WORK}/spec.splg", "--start", str(st), "--count", "12")
    check(all(r[2] == "0x%08x" % xb[r[0]] for r in z["rows"]) and len(z["rows"]) == 12, f"special zoom bits {st}")
z, _ = js("zoom", f"{WORK}/spec.splg", "--start", "1000", "--count", "4")
check(z["rows"][0][1] == "NaN", "NaN string")
z, _ = js("zoom", f"{WORK}/spec.splg", "--start", "2000", "--count", "1"); check(z["rows"][0][1] == "Inf", "Inf string")
z, _ = js("zoom", f"{WORK}/spec.splg", "--start", "3000", "--count", "1"); check(z["rows"][0][1] == "-Inf", "-Inf string")
z, _ = js("zoom", f"{WORK}/spec.splg", "--start", "5000", "--count", "2"); check(z["rows"][0][2] == "0x80000000" and z["rows"][1][2] == "0x7fc00001", "-0.0 / NaN payload bits")

# ---- usage errors
p = subprocess.run([CLI, "zoom", f"{WORK}/spec.splg"], capture_output=True); check(p.returncode == 2, "usage rc")
p = subprocess.run([CLI, "summary", "/nonexistent"], capture_output=True); check(p.returncode == 2, "missing file rc")

print(f"{ncut} truncations, {ncor} corruptions, {checks} checks")
print("result: all passed" if not fails else f"result: {fails} FAILED")
sys.exit(1 if fails else 0)
