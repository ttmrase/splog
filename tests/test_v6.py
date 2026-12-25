#!/usr/bin/env python3
"""Tests for format v6 (acquisition-side sealing): hash chain, seal version 2, sealer identity, Ed25519 signature,
series numbers (verify --dir), anchor records, keygen and the default sealer key. Covers acceptance tests 1-9 of the
v6 specification (proof-strengthening-spec.md section 6 and addendum 1 section 3.7).
Usage: python3 test_v6.py <splog> <work dir> <tests/data>   Needs: Python 3.8+ (standard library only)

(日本語) 形式 v6（取得側シーラー）のテスト。連鎖・封印 v2・シーラー識別子・Ed25519 署名・連番（verify --dir）・
固定用レコード・keygen・既定鍵。仕様の受入テスト 1〜9 を含む。標準ライブラリのみ。"""
import datetime, hashlib, json, os, random, shutil, struct, subprocess, sys

os.environ["SPLOG_LANG"] = "en"
SPLOG, WORK, DATA = sys.argv[1:4]
shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK, exist_ok=True)
os.environ["SPLOG_KEY"] = os.path.join(WORK, "defaultkey", "sealer.key")   # never touch the user's own default key
fails = 0; checks = 0

def check(c, msg):
    global fails, checks
    checks += 1
    if not c:
        fails += 1
        print("FAIL", msg)

def run(*args, rc=0, env=None):
    p = subprocess.run([SPLOG, *map(str, args)], capture_output=True, env=env)
    check(p.returncode == rc, f"rc {p.returncode} != {rc}: {args} {p.stderr.decode('utf-8', 'replace')[:300]}")
    return p

def w(n): return os.path.join(WORK, n)

def verify(path, *extra, rc=0):
    p = run("verify", path, *extra, rc=rc)
    return json.loads(p.stdout)

def crc32c(data, crc=0):
    crc ^= 0xFFFFFFFF
    for b in data:
        crc ^= b
        for _ in range(8): crc = (crc >> 1) ^ (0x82F63B78 & -(crc & 1))
    return crc ^ 0xFFFFFFFF

def walk(b):
    """v6 file -> dict(blocks=[(time record offset or None, block offset, block length)], seal=offset, trailer=offset)"""
    off = 512; blocks = []; tr = None; seal = None; trailer = None
    while off < len(b):
        m = b[off:off + 4]
        if m == b"SPLX":
            L = struct.unpack_from("<I", b, off + 20)[0]
            if b[off + 4] == 2: seal = off
            else: tr = off
            off += 32 + L
        elif m == b"SPLE":
            trailer = off; break
        else:
            la, lb = struct.unpack_from("<II", b, off + 8)
            blocks.append((tr, off, 72 + la + lb)); tr = None; off += 72 + la + lb
    return dict(blocks=blocks, seal=seal, trailer=trailer)

def fix_block_crcs(b, off):
    la, lb = struct.unpack_from("<II", b, off + 8)
    struct.pack_into("<I", b, off + 20, crc32c(bytes(b[off + 72:off + 72 + la])))
    struct.pack_into("<I", b, off + 24, crc32c(bytes(b[off + 72 + la:off + 72 + la + lb])))
    struct.pack_into("<I", b, off + 68, crc32c(bytes(b[off:off + 68])))

def fix_trailer(b, lay, rechain):
    """chained CRC (always) and, with rechain, every link and the chain head: what a careful forger would do"""
    H = hashlib.sha256(bytes(b[:512])).digest()
    chain = 0
    for tr, off, L in lay["blocks"]:
        if rechain:
            b[off + 60:off + 68] = H[:8]
            struct.pack_into("<I", b, off + 68, crc32c(bytes(b[off:off + 68])))
        chain = crc32c(bytes(b[off + 68:off + 72]), chain)
        h = hashlib.sha256(H)
        if tr is not None:
            L2 = struct.unpack_from("<I", b, tr + 20)[0]; h.update(bytes(b[tr:tr + 32 + L2]))
        h.update(bytes(b[off:off + L])); h.update(bytes(b[off + 68:off + 72]))
        H = h.digest()
    t = lay["trailer"]
    struct.pack_into("<I", b, t + 16, chain)
    if rechain: b[t + 20:t + 52] = H
    struct.pack_into("<I", b, t + 52, crc32c(bytes(b[t:t + 52])))

T0 = 1_796_000_000 * 10**9
def iso(ns):
    s, f = divmod(ns, 10**9)
    d = datetime.datetime(1970, 1, 1) + datetime.timedelta(seconds=s)
    return d.strftime("%Y-%m-%dT%H:%M:%S") + f".{f:09d}Z"

def write_csv(path, n, seed, period=10**6, spike_at=None):
    rng = random.Random(seed)
    with open(path, "w", newline="") as f:
        f.write("time,value\n")
        for i in range(n):
            t = T0 + i * period - (3 * period if i % 997 == 5 else 0)
            v = 20 + (i % 40) / 10 + (rng.random() < 0.002) * 30 + (50 if i == spike_at else 0)
            f.write(f"{iso(t)},{v:.1f}\n")

print("[0] keygen, default sealer key, --key / --sign")
run("keygen", w("lab"))
check(os.path.exists(w("lab.key")) and os.path.exists(w("lab.pub")), "keygen files")
if os.name == "posix": check((os.stat(w("lab.key")).st_mode & 0o777) == 0o600, "secret key is 0600")
p = run("keygen", w("lab"), rc=2)   # never overwrites
sec = open(w("lab.key")).read().split("\n")[1]
check(sec not in p.stdout.decode() + p.stderr.decode(), "keygen does not print the secret")
pub = open(w("lab.pub")).read().split("\n")[1]
fp = hashlib.sha256(bytes.fromhex(pub)).hexdigest()
run("keygen", w("other"))
write_csv(w("a.csv"), 30000, 1)
p = run("encode", w("a.csv"), w("d1.splog"))
check("created the default sealer key" in p.stderr.decode() and os.path.exists(os.environ["SPLOG_KEY"]), "default key made on first use")
dfp = hashlib.sha256(bytes.fromhex(open(os.environ["SPLOG_KEY"][:-4] + ".pub").read().split("\n")[1])).hexdigest()
check(p.stderr.decode().count(dfp) == 1, "the fingerprint is shown once when the default key is made")
p = run("encode", w("a.csv"), w("d2.splog"))
check("created the default sealer key" not in p.stderr.decode(), "default key reused, no note the second time")
v = verify(w("d1.splog"))
check(v["format_version"] == 6 and v["chain"]["status"] == "ok" and v["sealer"]["identity"] == "present", "default encode: v6, chain, identity")
check(v["sealer"]["public_key_fingerprint"] == dfp and v["signature"]["status"] == "unsigned" and v["verdict"] == "ok", f"default verify {v['verdict']} {v['problems']}")
check(v["conformance"]["conforming"] and "note" in v, "default file conforms (not sealed: note)")
run("encode", w("a.csv"), w("s.splog"), "--keep-time", "--key", w("lab.key"), "--sign", "--series", "LAB-A", "--state", w("st_x"))
v = verify(w("s.splog"), rc=4)   # signed, no --verify-key: partial
check(v["verdict"] == "partial" and v["signature"]["status"] == "not_checked" and v["signature"]["valid_for_embedded_key"], f"signed without key {v['verdict']}")
check(v["sealer"]["public_key_fingerprint"] == fp and v["sealer"]["public_key"] == pub and v["sealed"], "sealer = --key")
check(v["unverified"] and "partial_note" in v, "partial lists what was not checked")
v = verify(w("s.splog"), "--verify-key", w("lab.pub"))
check(v["verdict"] == "ok" and v["signature"]["status"] == "ok" and v["sealer"]["signature"]["status"] == "ok", f"--verify-key ok {v['problems']}")
check(v["seal"]["seal_sha256_ok"] and v["seal"]["chain_head_ok"] and v["seal"]["file_length_ok"] and v["seal"]["block_count_ok"] and v["seal"]["stats_match"], "seal v2 checks")
check(v["series_id"] == "LAB-A" and v["series_number"] == 1, "series number in the header")
v = verify(w("s.splog"), "--verify-key", w("other.pub"), rc=1)
check(v["signature"]["status"] == "mismatch" and v["verdict"] == "failed", "wrong key -> mismatch")
v = verify(w("d1.splog"), "--verify-key", w("lab.pub"), rc=1)
check(v["signature"]["status"] == "unsigned" and v["verdict"] == "failed", "--verify-key on an unsigned file fails")
run("verify", w("s.splog"), "--verify-key", w("lab.key"), rc=2)          # a secret key is not a public key
run("encode", w("a.csv"), w("x.splog"), "--sign", "--version", "4", rc=2)   # v6 options with an old format
run("encode", w("a.csv"), w("x.splog"), "--series", "A", rc=2)            # --series needs --state
i = json.loads(run("info", w("s.splog")).stdout)
check(i["sealer"]["identity"] == "present" and i["sealer"]["public_key_fingerprint"] == fp and i["signed"] and i["series_number"] == 1, f"info {i.get('sealer')}")
s = json.loads(run("summary", w("s.splog")).stdout)
check(s["sealer"] == {"identity": "present", "public_key_fingerprint": fp, "signature": "not_checked"}, f"summary sealer {s.get('sealer')}")
# a forged signature is caught even without --verify-key (checked against the key in the file)
b = bytearray(open(w("s.splog"), "rb").read()); lay = walk(b)
so = lay["seal"]; b[so + 32 + 152 + 7] ^= 1; struct.pack_into("<I", b, so + 24, crc32c(bytes(b[so + 32:so + 32 + 216]))); struct.pack_into("<I", b, so + 28, crc32c(bytes(b[so:so + 28])))
open(w("forged.splog"), "wb").write(b)
v = verify(w("forged.splog"), rc=1)
check(v["signature"]["status"] == "mismatch" and not v["signature"]["valid_for_embedded_key"], "forged signature")

print("[1] acceptance 1: one flipped bit in the data -> chain broken at that block")
run("encode", w("a.csv"), w("g.splog"), "--keep-time", "--seal", "--key", w("lab.key"))
good = open(w("g.splog"), "rb").read(); gsha = hashlib.sha256(good).hexdigest()
lay = walk(good)
check(len(lay["blocks"]) == 8 and lay["seal"] and lay["trailer"], f"layout {len(lay['blocks'])}")
for bi in (0, 3, 7):
    b = bytearray(good); tr, off, L = lay["blocks"][bi]
    b[off + 72 + 5] ^= 1   # CRCs not fixed
    open(w("t1.splog"), "wb").write(b)
    v = verify(w("t1.splog"), rc=1)
    check(v["chain"]["status"] == "broken" and v["chain"]["first_bad_block"] == bi and v["verdict"] == "failed", f"bit flip block {bi}: {v['chain']}")
    b = bytearray(good); b[off + 72 + 5] ^= 1; fix_block_crcs(b, off); fix_trailer(b, lay, False)   # every CRC fixed
    open(w("t1b.splog"), "wb").write(b)
    v = verify(w("t1b.splog"), rc=1)
    check(v["chain"]["status"] == "broken" and v["chain"]["first_bad_block"] == bi, f"bit flip, CRCs fixed, block {bi}: {v['chain']}")

print("[2] acceptance 2: blocks reordered -> chain broken")
b = bytearray(good[:512])
pieces = []
for tr, off, L in lay["blocks"]:
    s0 = tr if tr is not None else off
    pieces.append(bytearray(good[s0:off + L]))
order = [0, 1, 3, 2, 4, 5, 6, 7]
for k in order: b += pieces[k]
b += good[lay["seal"]:]
open(w("t2a.splog"), "wb").write(b)
v = verify(w("t2a.splog"), rc=1)
check(v["verdict"] == "failed", "swapped blocks (block numbers left) -> failed")
lay2 = walk(b)
for i, (tr, off, L) in enumerate(lay2["blocks"]):   # a forger renumbers the blocks and their time records and fixes the CRCs
    struct.pack_into("<I", b, off + 28, i); fix_block_crcs(b, off)
    struct.pack_into("<I", b, tr + 8, i); struct.pack_into("<I", b, tr + 28, crc32c(bytes(b[tr:tr + 28])))
fix_trailer(b, lay2, False)
open(w("t2b.splog"), "wb").write(b)
v = verify(w("t2b.splog"), rc=1)
check(v["status"] == "ok" and v["chain"]["status"] == "broken" and v["chain"]["first_bad_block"] == 1, f"swapped and renumbered: {v['status']} {v['chain']}")

print("[3] acceptance 3: cut off at the end -> trailer and chain")
for cut in (len(good) - 10, lay["seal"], lay["blocks"][5][1] + 40):
    open(w("t3.splog"), "wb").write(good[:cut])
    v = verify(w("t3.splog"), rc=1)
    check(v["status"] == "truncated" and v["chain"]["status"] == "incomplete" and v["verdict"] == "failed", f"cut {cut}: {v['status']} {v['chain']}")

print("[4] acceptance 4: only the anomaly index (stream B) changed -> seal mismatch")
bi = next(i for i, (tr, off, L) in enumerate(lay["blocks"]) if struct.unpack_from("<I", good, off + 4)[0] > 0)
tr, off, L = lay["blocks"][bi]
la, lb = struct.unpack_from("<II", good, off + 8)
b = bytearray(good)
b[off + 72 + la + lb - 1] ^= 0x01   # last byte of B (zstd frame or raw values)
fix_block_crcs(b, off); fix_trailer(b, lay, True)   # every CRC, every link and the chain head rebuilt
open(w("t4.splog"), "wb").write(b)
v = verify(w("t4.splog"), rc=1)
check(v["chain"]["status"] == "ok" and not v["seal"]["chain_head_ok"] and v["verdict"] == "failed", f"B edited and re-chained: chain {v['chain']['status']} seal {v.get('seal')}")
b = bytearray(good); b[off + 72 + la + lb - 1] ^= 0x01; fix_block_crcs(b, off); fix_trailer(b, lay, False)
open(w("t4b.splog"), "wb").write(b)
v = verify(w("t4b.splog"), rc=1)
check(v["chain"]["status"] == "broken" and v["chain"]["first_bad_block"] == bi, "B edited, not re-chained: chain broken there")

print("[5] acceptance 5: rebuilt and sealed again -> self-consistent, caught by --expect / anchor")
p = run("anchor", w("g.splog"))
rec = json.loads(p.stdout)
check(rec["file_sha256"] == gsha and rec["seal_sha256"] and rec["sealer_fingerprint"] == fp and rec["conforming"] and "\n" not in p.stdout.decode().strip(), f"anchor record {rec}")
open(w("g.anchor"), "w").write(p.stdout.decode())
v = verify(w("g.splog"), "--anchor", w("g.anchor"))
check(v["anchor"]["file_sha256_match"] and v["anchor"]["seal_sha256_match"] and v["verdict"] == "ok", "anchor matches the original")
write_csv(w("edited.csv"), 30000, 1, spike_at=1234)
run("encode", w("edited.csv"), w("g.splog.new"), "--keep-time", "--seal", "--key", w("lab.key"))
shutil.move(w("g.splog.new"), w("g2.splog"))
v = verify(w("g2.splog"))
check(v["verdict"] == "ok" and v["chain"]["status"] == "ok" and v["seal"]["chain_head_ok"], "rebuilt file is self-consistent")
v = verify(w("g2.splog"), "--expect", gsha, rc=1)
check(not v["expect"]["match"] and v["verdict"] == "failed", "rebuilt file caught by --expect")
v = verify(w("g2.splog"), "--anchor", w("g.anchor"), rc=1)
check(not v["anchor"]["file_sha256_match"] and not v["anchor"]["seal_sha256_match"] and v["verdict"] == "failed", "rebuilt file caught by the anchor record")
v = verify(w("g2.splog"), "--anchor", p.stdout.decode().strip(), rc=1)   # the record itself as the argument
check(not v["anchor"]["file_sha256_match"], "inline anchor record")
open(w("t1.splog"), "wb").write(bytearray(good[:-3]))
run("anchor", w("t1.splog"), rc=1)   # no anchor for a file that fails
# a record file with many lines (anchor ... >> anchors.jsonl): the line for this file is used, wherever it is
write_csv(w("m2.csv"), 2000, 7)
run("encode", w("m2.csv"), w("m2.splog"), "--keep-time", "--seal", "--key", w("lab.key"))
write_csv(w("m3.csv"), 2000, 8)
run("encode", w("m3.csv"), w("m3.splog"), "--keep-time", "--seal", "--key", w("lab.key"))
with open(w("many.jsonl"), "w") as f:
    for n in ("m2.splog", "g.splog"): f.write(run("anchor", w(n)).stdout.decode())
v = verify(w("g.splog"), "--anchor", w("many.jsonl"))
check(v["anchor"]["records"] == 2 and v["anchor"]["record_found"] and v["anchor"]["file_sha256_match"] and v["verdict"] == "ok", f"multi-line anchors: second line found {v['anchor']}")
v = verify(w("m2.splog"), "--anchor", w("many.jsonl"))
check(v["anchor"]["file_sha256_match"] and v["verdict"] == "ok", "multi-line anchors: first line found")
v = verify(w("m3.splog"), "--anchor", w("many.jsonl"), rc=4)
check(not v["anchor"]["record_found"] and v["anchor"]["file_sha256_match"] is None and v["verdict"] == "partial" and v["problems"] == [] and any("no record" in x for x in v["unverified"]), "multi-line anchors: a file with no line is not checked, not a mismatch")
shutil.copy(w("m3.splog"), w("sub_m2.splog")); os.makedirs(w("sub"), exist_ok=True); shutil.move(w("sub_m2.splog"), w("sub/m2.splog"))
v = verify(w("sub/m2.splog"), "--anchor", w("many.jsonl"), rc=1)
check(v["anchor"]["record_found"] and not v["anchor"]["file_sha256_match"], "multi-line anchors: a replaced file is caught by its name")

print("[5b] a file in which every value is missing (instrument stopped)")
with open(w("empty.csv"), "w") as f:
    f.write("time,temp\n" + "".join(f"2026-12-11T00:0{i}:00Z,\n" for i in range(5)))
run("encode", w("empty.csv"), w("empty.splog"), "--keep-time", "--seal", "--key", w("lab.key"), rc=2)
run("encode", w("empty.csv"), w("empty.splog"), "--keep-time", "--seal", "--key", w("lab.key"), "--allow-missing")
check(run("decode", w("empty.splog")).stdout.decode().count("NaN") == 5, "all-missing file: one value column + --allow-missing encodes 5 NaN")
with open(w("empty2.csv"), "w") as f:
    f.write("time,a,b\n" + "".join(f"2026-12-11T00:0{i}:00Z,,\n" for i in range(3)))
run("encode", w("empty2.csv"), w("empty2.splog"), "--allow-missing", rc=2)   # two value columns: still needs --column
run("encode", w("empty2.csv"), w("empty2.splog"), "--allow-missing", "--column", "b")

print("[6] acceptance 6: one file of a series removed -> verify --dir reports the missing number")
d = w("series"); os.makedirs(d)
for k in range(1, 7):
    write_csv(w(f"run{k}.csv"), 3000, 10 + k)
    run("encode", w(f"run{k}.csv"), os.path.join(d, f"run{k}.splog"), "--seal", "--key", w("lab.key"), "--sign", "--series", "HPLC-1", "--state", w("hplc.state"))
check(open(w("hplc.state")).read().splitlines()[2] == "last=6", "state file counts")
open(os.path.join(d, "notes.txt"), "w").write("not a splog file")
dv = json.loads(run("verify", "--dir", d, "--verify-key", w("lab.pub")).stdout)
check(dv["verdict"] == "ok" and dv["splog_files"] == 6 and dv["other_files_skipped"] == 1 and dv["series"][0]["missing"] == [], f"complete series {dv['verdict']} {dv['problems']}")
os.remove(os.path.join(d, "run3.splog"))
p = run("verify", "--dir", d, "--verify-key", w("lab.pub"), rc=1)
dv = json.loads(p.stdout)
sr = dv["series"][0]
check(sr["id"] == "HPLC-1" and sr["missing"] == [3] and sr["missing_count"] == 1 and sr["last"] == 6 and dv["verdict"] == "failed", f"missing number {sr}")
check(sr["sealer_fingerprints"] == [fp] and any("missing" in x for x in dv["problems"]), "series problems")
shutil.copy(os.path.join(d, "run2.splog"), os.path.join(d, "run2copy.splog"))
dv = json.loads(run("verify", "--dir", d, "--verify-key", w("lab.pub"), rc=1).stdout)
check(dv["series"][0]["duplicates"] == [2], "repeated number")
run("encode", w("run1.csv"), w("x.splog"), "--series", "OTHER", "--state", w("hplc.state"), rc=2)   # the state file belongs to HPLC-1
dv = json.loads(run("verify", "--dir", d, rc=1).stdout)   # without --verify-key the signed files are partial, plus the gap
check(dv["unverified"] and dv["verdict"] == "failed", "dir without key")

print("[6b] series: anchors by series number, a folder of records, times without points")
d = w("hourly"); os.makedirs(d); rd = w("records"); os.makedirs(rd)
def hourly(name, h, mins, out, state, series="pi", spike=None):
    with open(w("h.csv"), "w") as f:
        f.write("time,value\n" + "".join(f"2026-12-15T{h:02d}:{m:02d}:00+09:00,{-36 + (m % 5) / 10 + (6 if m == spike else 0):.1f}\n" for m in mins))
    run("encode", w("h.csv"), out, "--keep-time", "--seal", "--sign", "--key", w("lab.key"), "--series", series, "--state", w(state))
def H(n): return os.path.join(d, n)
hourly("a", 0, range(0, 27), H("T00.splg"), "pi.state")                              # off from 00:26 ...
hourly("b", 1, range(3, 60), H("T01.splg"), "pi.state")                              # ... to 01:03: 37 min step, 36 min missing
hourly("c", 2, [m for m in range(60) if not 20 <= m < 25], H("T02.splg"), "pi.state")   # 5 points missing inside the file
hourly("d", 5, range(60), H("T05.splg"), "pi.state")                                 # 03 and 04 never written: 120 min missing
dv = json.loads(run("verify", "--dir", d, "--verify-key", w("lab.pub")).stdout)
g = dv["series"][0]["time_gaps"]
check(dv["verdict"] == "ok" and dv["series"][0]["missing"] == [], "device off: files ok, no missing number")
check((g["count"], g["total_missing_s"], g["longest_missing_s"], g["listed_all"]) == (3, 161 * 60, 120 * 60, True), f"time gaps {g}")
check([(x["missing_s"], x["last_file_before"], x["first_file_after"]) for x in g["listed"]] == [(2160, "T00.splg", "T01.splg"), (300, "T02.splg", "T02.splg"), (7200, "T02.splg", "T05.splg")], f"where the gaps are {g['listed']}")
check(g["listed"][0]["from"] == "2026-12-15T00:26:00+09:00" and g["listed"][0]["to"] == "2026-12-15T01:03:00+09:00", "gap ends")
g = json.loads(run("verify", "--dir", d, "--verify-key", w("lab.pub"), "--list", "1").stdout)["series"][0]["time_gaps"]
check(g["count"] == 3 and len(g["listed"]) == 1 and not g["listed_all"], "--list limits the gaps listed, not the count")
v = verify(H("T02.splg"), "--verify-key", w("lab.pub"))
check(v["verdict"] == "ok" and v["time_gaps"]["count"] == 1 and v["time_gaps"]["listed"][0]["missing_s"] == 300, f"gap inside one file {v.get('time_gaps')}")
check("time_gaps" not in verify(H("T05.splg"), "--verify-key", w("lab.pub")), "no gap, no field")
open(os.path.join(rd, "day1.jsonl"), "w").write("".join(run("anchor", H(n)).stdout.decode() for n in ("T00.splg", "T01.splg")).rstrip("\n"))   # no line break at the end
open(os.path.join(rd, "day2.jsonl"), "w").write("".join(run("anchor", H(n)).stdout.decode() for n in ("T02.splg", "T05.splg")))
open(os.path.join(rd, "notes.txt"), "w").write("not a record")
for n in ("T01.splg", "T02.splg"):
    v = verify(H(n), "--anchor", rd, "--verify-key", w("lab.pub"))
    check(v["anchor"]["records"] == 4 and v["anchor"]["matched_by"] == "file_sha256" and v["verdict"] == "ok", f"folder of records {n} {v['anchor']}")
check(json.loads(run("verify", "--dir", d, "--anchor", rd, "--verify-key", w("lab.pub")).stdout)["verdict"] == "ok", "--dir with --anchor FOLDER")
one = run("anchor", H("T00.splg")).stdout.decode().strip()
v = verify(H("T01.splg"), "--anchor", one, "--verify-key", w("lab.pub"), rc=4)   # the record of another file of the series
check(not v["anchor"]["record_found"] and v["verdict"] == "partial", "another file's record is not a mismatch")
hourly("a", 0, range(0, 27), w("renamed.splg"), "pi2.state", spike=5)             # edited, sealed again as number 1, renamed
v = verify(w("renamed.splg"), "--anchor", rd, "--verify-key", w("lab.pub"), rc=1)
check(v["anchor"]["matched_by"] == "series_number" and not v["anchor"]["file_sha256_match"] and v["verdict"] == "failed", f"edited and renamed: caught by its series number {v['anchor']}")
hourly("a", 0, range(0, 27), w("T00.splg"), "pi3.state", series="other", spike=5)   # edited, other series, same name
v = verify(w("T00.splg"), "--anchor", rd, "--verify-key", w("lab.pub"), rc=1)
check(v["anchor"]["matched_by"] == "file" and v["verdict"] == "failed", "edited under another series: caught by its name")
run("verify", H("T00.splg"), "--anchor", d, rc=2)   # a folder without records

print("[7] acceptance 7: only the sealer identity changed -> chain broken (file header)")
b = bytearray(good)
other_pub = bytes.fromhex(open(w("other.pub")).read().split("\n")[1])
b[368:400] = other_pub; b[272:304] = hashlib.sha256(other_pub).digest()
struct.pack_into("<I", b, 508, crc32c(bytes(b[256:508])))
open(w("t7.splog"), "wb").write(b)
v = verify(w("t7.splog"), rc=1)
check(v["chain"]["status"] == "broken" and v["chain"]["file_header_changed"] and v["verdict"] == "failed", f"identity swapped: {v['chain']}")
check(v["sealer"]["public_key_fingerprint"] == hashlib.sha256(other_pub).hexdigest() and v["sealer"]["fingerprint_ok"], "the swapped identity is what the header says")
b = bytearray(open(w("s.splog"), "rb").read())   # signed file: the identity swap also breaks the signature
b[368:400] = other_pub; b[272:304] = hashlib.sha256(other_pub).digest(); struct.pack_into("<I", b, 508, crc32c(bytes(b[256:508])))
open(w("t7b.splog"), "wb").write(b)
v = verify(w("t7b.splog"), "--verify-key", w("other.pub"), rc=1)
check(v["signature"]["status"] == "mismatch" and v["chain"]["status"] == "broken", "identity swapped in a signed file")
b = bytearray(good); b[300] ^= 1; struct.pack_into("<I", b, 508, crc32c(bytes(b[256:508])))   # fingerprint no longer matches the key
open(w("t7c.splog"), "wb").write(b)
v = verify(w("t7c.splog"), rc=1)
check(not v["sealer"]["fingerprint_ok"] and v["verdict"] == "failed", "fingerprint mismatch")

print("[8] acceptance 8: old formats (no identity) -> content verified, verdict nonconforming")
fx = os.path.join(DATA, "v5_sealed.splog")   # written by splog 0.3.1 + the v0.4 fixes (format v5, sealed, times)
v = verify(fx, rc=5)
check(v["format_version"] == 5 and v["status"] == "ok" and v["seal"]["content_sha256_ok"] and v["seal"]["stats_match"] and v["order"]["witness_ok"], "v5 content checks")
check(v["verdict"] == "nonconforming" and not v["conformance"]["conforming"] and v["sealer"]["identity"] == "absent" and v["chain"]["status"] == "absent", f"v5 verdict {v['verdict']}")
check(any("identity" in x for x in v["conformance"]["nonconformities"]) and "nonconforming_note" in v, "v5 nonconformities")
s = json.loads(run("summary", fx).stdout)
check(s["sealer"] == {"identity": "absent", "public_key_fingerprint": None, "signature": "unsigned"}, "summary of a v5 file")
run("decode", fx)
# the v5 writer is kept for compatibility and is byte for byte what 0.3.1 wrote
with open(w("v5src.csv"), "w", newline="") as f:
    f.write("time,value\n")
    for i in range(10000):
        t = T0 + i * 10**8 - (3 * 10**8 if i % 997 == 5 else 0)
        f.write(f"{iso(t)},{20 + (i % 40) / 10 + (50 if i == 4321 else 0):.1f}\n")
run("encode", w("v5src.csv"), w("v5again.splog"), "--seal", "--version", "5", "--name", "v5fixture", "--quiet")
check(open(w("v5again.splog"), "rb").read() == open(fx, "rb").read(), "--version 5 output = the v5 fixture")

print("[9] acceptance 9: no chain and no identity -> never reported as conforming")
for ver in ("4", "3", "1"):
    run("encode", w("a.csv"), w(f"old{ver}.splog"), "--version", ver, "--quiet")
    v = verify(w(f"old{ver}.splog"), rc=5)
    check(v["verdict"] == "nonconforming" and not v["conformance"]["conforming"] and len(v["conformance"]["nonconformities"]) == 2, f"v{ver}: {v['verdict']} {v['conformance']}")
    i = json.loads(run("info", w(f"old{ver}.splog")).stdout)
    check(i["sealer"]["identity"] == "absent" and "conforming_format" not in i, f"info v{ver}: identity absent, no verdict outside verify")
dv = json.loads(run("verify", "--dir", WORK, rc=1).stdout)   # a folder with conforming, old and broken files
check(dv["verdict"] == "failed" and dv["nonconforming"], "dir with old files")
d2 = w("oldonly"); os.makedirs(d2); shutil.copy(w("old4.splog"), d2)
dv = json.loads(run("verify", "--dir", d2, rc=5).stdout)
check(dv["verdict"] == "nonconforming", "dir with only old files: nonconforming, never ok")

print("[10] random damage never crashes (verify / decode / summary / zoom / anchor exit 0, 1, 4 or 5)")
frng = random.Random(9)
src = open(w("s.splog"), "rb").read()
bad_rc = 0
for it in range(120):
    b = bytearray(src)
    if it % 3 == 0:
        for _ in range(frng.randint(1, 4)): b[frng.randrange(len(b))] ^= 1 << frng.randrange(8)
    elif it % 3 == 1: b = b[:frng.randrange(16, len(b))]
    else: b[frng.randrange(256, 512)] ^= 1 << frng.randrange(8)   # the v6 part of the header
    fn = w("fuzz.splog"); open(fn, "wb").write(b)
    for args in (["verify", fn, "--verify-key", w("lab.pub")], ["decode", fn], ["summary", fn], ["zoom", fn, "--start", "4000", "--count", "200"], ["anchor", fn], ["info", fn]):
        p = subprocess.run([SPLOG, *args], capture_output=True)
        if p.returncode not in (0, 1, 4, 5): bad_rc += 1; print("  rc", p.returncode, args[0], p.stderr.decode("utf-8", "replace")[:200])
check(bad_rc == 0, f"fuzz: {bad_rc} runs exited with something unexpected")

print("[11] addendum 2 (tests 10-13): default key, --version 4, fingerprint once, --sign")
env = dict(os.environ); env["SPLOG_KEY"] = w("fresh/sealer.key")
p1 = run("encode", w("a.csv"), w("k1.splog"), env=env)
p2 = run("encode", w("a.csv"), w("k2.splog"), env=env)
kfp = hashlib.sha256(bytes.fromhex(open(w("fresh/sealer.pub")).read().split("\n")[1])).hexdigest()
i1 = json.loads(run("info", w("k1.splog")).stdout); i2 = json.loads(run("info", w("k2.splog")).stdout)
check(i1["format_version"] == 6 and i1["sealer"]["public_key_fingerprint"] == kfp == i2["sealer"]["public_key_fingerprint"], "10: default key made once and reused (same fingerprint)")
check((p1.stdout + p1.stderr).decode().count(kfp) == 1 and kfp not in (p2.stdout + p2.stderr).decode(), "12: the fingerprint is shown once, on first use")
if os.name == "posix": check((os.stat(w("fresh/sealer.key")).st_mode & 0o777) == 0o600 and (os.stat(w("fresh")).st_mode & 0o777) == 0o700, "default key 0600 in a 0700 folder")
run("encode", w("a.csv"), w("v4.splog"), "--version", "4", "--quiet", env=env)
i4 = json.loads(run("info", w("v4.splog")).stdout)
check(i4["format_version"] == 4 and "chain" not in i4 and run("decode", w("v4.splog")).stdout == run("decode", w("k1.splog")).stdout, "11: --version 4 writes the old format, read back the same")
run("encode", w("a.csv"), w("k3.splog"), "--sign", "--quiet", env=env)
v = verify(w("k3.splog"), "--verify-key", w("fresh/sealer.pub"))
check(v["signature"]["status"] == "ok" and v["sealed"] and v["sealer"]["public_key_fingerprint"] == kfp, "13: --sign signs with the key in use")

print("[12] addendum 3 (tests 14-16): proof stays out of everyday output")
p3 = run("encode", w("a.csv"), w("k4.splog"), env=env)
out3 = (p3.stdout + p3.stderr).decode()
check(all(x not in out3.lower() for x in ("key", "fingerprint", "chain", "seal", "sign", "anchor", kfp)), f"14: second encode says nothing about the key or the proof: {out3!r}")
p4 = run("encode", w("a.csv"), w("k5.splog"), "--version", "4", env=env)
o6 = [l for l in out3.splitlines() if "bytes" not in l]; o4 = [l for l in (p4.stdout + p4.stderr).decode().splitlines() if "bytes" not in l]
check(o6 == o4, f"15: encode report is the same as for the old format {o6} {o4}")
words = ("nonconform", "conforming", "self-declared", "unsigned file", "not verified", "partial", "verify --")
for args in (["summary"], ["zoom", "--start", "100", "--count", "50"], ["decode"]):
    a6 = run(*args[:1], w("k4.splog"), *args[1:]).stdout.decode(); a4 = run(*args[:1], w("k5.splog"), *args[1:]).stdout.decode()
    if args[0] == "decode" or "csv" in args: check(a6 == a4, f"15: {args} output identical")
    else:
        j6 = json.loads(a6); j4 = json.loads(a4)
        extra = set(j6) - set(j4)
        for k in ("file", "format_version", "sealer"): j6.pop(k, None); j4.pop(k, None)
        check(j6 == j4 and extra <= {"sealer"}, f"15: {args} differs only in sealer: extra {extra}")
        check(list(json.loads(a6))[-1] == "sealer" if args[0] == "summary" else "sealer" not in a6, f"15: {args} sealer last / absent")
        check(not any(x in a6 for x in words), f"15: {args} carries no proof warnings")
nb = json.loads(run("summary", w("k4.splog")).stdout)["global"]["blocks"]
d = os.path.getsize(w("k4.splog")) - os.path.getsize(w("k5.splog"))
check(0 < d <= 8 * nb + 256 + 32, f"16: v6 costs at most 8 B per block plus the header and trailer ({d} B, {nb} blocks)")

print(f"{checks} checks, {fails} failed")
sys.exit(1 if fails else 0)
