#!/usr/bin/env python3
"""Tests for splog gui (the local web workbench): the HTTP API that the page uses.
Usage: python3 test_gui.py <splog> <work dir>   Needs: Python 3.8+ (standard library only)

Checks the access rules (127.0.0.1, token, Host), that every result is the CLI's own output
(encode messages and exit codes, summary / zoom / decode / verify JSON byte for byte), the
acceptance criteria 1 (a batch of 100 CSV files with failures), 3 (one flipped byte: verify fails,
library and viewer still work), 4 (a GUI-encoded file verifies the same in the CLI) and the
API side of 5 (no proof text in what the import / library / viewer screens show).

(日本語) splog gui（ローカル Web 作業台）のテスト。画面が使う HTTP API を確かめる。"""
import json, math, os, random, re, shutil, subprocess, sys, threading, time, urllib.error, urllib.parse, urllib.request

os.environ["SPLOG_LANG"] = "en"
SPLOG, WORK = sys.argv[1:3]
shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
LIB = os.path.join(WORK, "lib"); os.makedirs(LIB)
SRC = os.path.join(WORK, "src"); os.makedirs(SRC)
CLI = os.path.join(WORK, "cli"); os.makedirs(CLI)
# a fresh default key for this test, so the first encode creates it (the key note must not reach the import screen)
KEYDIR = os.path.join(WORK, "key")
os.environ["SPLOG_KEY"] = os.path.join(KEYDIR, "sealer.key")
fails = 0; checks = 0


def check(c, msg):
    global fails, checks
    checks += 1
    if not c:
        fails += 1
        print("FAIL", msg)


# ---- start the server
srv = subprocess.Popen([SPLOG, "gui", LIB, "--no-browser"], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
url = None
t0 = time.time()
while time.time() - t0 < 20:
    line = srv.stdout.readline().decode("utf-8", "replace")
    if not line:
        break
    m = re.search(r"(http://127\.0\.0\.1:(\d+)/\?t=([0-9a-f]+))", line)
    if m:
        url, PORT, TOKEN = m.group(1), int(m.group(2)), m.group(3)
        break
if not url:
    print("FAIL server did not start:", srv.stderr.read().decode("utf-8", "replace")[:500])
    srv.kill()
    sys.exit(1)
threading.Thread(target=lambda: srv.stdout.read(), daemon=True).start()
BASE = f"http://127.0.0.1:{PORT}"
OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))   # never through a proxy


def http(path, method="GET", body=None, token=True, host=None, raw=False):
    req = urllib.request.Request(BASE + path, data=body, method=method)
    if token:
        req.add_header("X-Splog-Token", TOKEN)
    if host:
        req.add_header("Host", host)
    try:
        with OPENER.open(req, timeout=120) as r:
            data = r.read()
            return r.status, (data if raw else json.loads(data)), dict(r.headers)
    except urllib.error.HTTPError as e:
        data = e.read()
        try:
            return e.code, json.loads(data), dict(e.headers)
        except ValueError:
            return e.code, data, dict(e.headers)


def q(**kw):
    return urllib.parse.urlencode({k: v for k, v in kw.items() if v is not None})


def upload(path, name=None):
    with open(path, "rb") as f:
        st, r, _ = http("/api/upload?" + q(name=name or os.path.basename(path)), "POST", f.read())
    check(st == 200 and "id" in r, f"upload {path}: {st} {r}")
    return r.get("id")


def cli(*args):
    p = subprocess.run([SPLOG, *map(str, args)], capture_output=True)
    return p.returncode, p.stdout, p.stderr.decode("utf-8", "replace")


try:
    # ---- access rules
    st, _, _ = http("/api/state", token=False)
    check(st == 403, f"no token: {st}")
    st, _, _ = http("/api/state", host="evil.example:%d" % PORT)
    check(st == 403, f"foreign Host: {st}")
    st, page, _ = http("/?t=" + TOKEN, token=False, raw=True)
    check(st == 200 and b"<html" in page, f"page: {st}")
    st, _, _ = http("/", token=False, raw=True)
    check(st == 403, f"page without token: {st}")
    st, s, _ = http("/api/state")
    check(st == 200 and os.path.samefile(s["workdir"], LIB), f"state {s}")
    st, r, _ = http("/api/summary?" + q(f="../x.splg"))
    check(st == 400, f"path outside the work folder refused: {st}")
    st, r, _ = http("/api/settings")
    check(st == 200 and r["exists"] is False and r["fingerprint"] is None, f"no default key yet: {r}")

    # ---- acceptance 1: 100 CSV files, a few of them failing in different ways
    rnd = random.Random(7)
    cases = {}
    for i in range(100):
        name = f"f{i:03d}.csv"
        p = os.path.join(SRC, name)
        if i in (11, 47):      # lossy: more digits than float32 keeps
            text = "t,v\n" + "".join(f"2026-01-01T00:00:{k:02d},{1.123456789012 + k}\n" for k in range(30))
            kind = "lossy"
        elif i in (23, 71):    # no numeric column
            text = "a;b\nfoo;bar\nbaz;qux\n"
            kind = "columns"
        elif i == 88:          # missing values (needs --allow-missing)
            text = "t,v\n" + "".join(f"2026-01-01T00:00:{k:02d},{'' if k == 5 else k}\n" for k in range(30))
            kind = "missing"
        elif i == 95:          # two numeric columns: the CLI picks the first (note); the GUI can re-run with --column
            text = "x,y\n" + "".join(f"{k},{k * 2 + 0.5}\n" for k in range(300))
            kind = "two_columns"
        else:
            n = rnd.randint(200, 3000)
            text = "time,value\n" + "".join(
                f"2026-01-01T{(k // 3600) % 24:02d}:{(k // 60) % 60:02d}:{k % 60:02d},{20 + 3 * math.sin(k / 50) + rnd.gauss(0, 0.05) + (6 if k == n // 2 else 0):.2f}\n"
                for k in range(n))
            kind = "ok"
        with open(p, "w") as f:
            f.write(text)
        cases[name] = kind

    results = {}
    for name, kind in cases.items():
        uid = upload(os.path.join(SRC, name))
        st, r, _ = http("/api/encode?" + q(id=uid), "POST")
        check(st == 200, f"encode {name}: {st}")
        # the same file through the CLI: same exit code, same messages (paths aside)
        rc, out, err = cli("encode", os.path.join(SRC, name), os.path.join(CLI, name + ".splg"))
        check(r["exit"] == rc, f"{name}: GUI exit {r['exit']} != CLI {rc}")
        check(r["stderr"].strip() == err.strip(), f"{name}: stderr differs\n GUI {r['stderr']!r}\n CLI {err!r}")
        check((r.get("stdout") or "").strip() == out.decode().strip(), f"{name}: report differs")
        results[name] = (uid, r)
        if kind in ("ok", "two_columns"):
            check(r["exit"] == 0 and r["output"] == name[:-4] + ".splg", f"{name}: {r}")
        elif kind == "lossy":
            check(r["exit"] == 3 and r["output"] is None and "allow-lossy" in r["stderr"], f"{name}: lossy refusal {r}")
        else:
            check(r["exit"] == 2 and r["output"] is None and r["stderr"], f"{name}: {kind} {r}")
    # only successful files exist, nothing half-written, no temporary files left
    listed = sorted(os.listdir(LIB))
    want = sorted(n[:-4] + ".splg" for n, k in cases.items() if k in ("ok", "two_columns"))
    check(listed == want, f"work folder holds exactly the successes: {len(listed)} vs {len(want)} {set(listed) ^ set(want)}")
    # the first encode created the default key: the note went to the settings screen, not to the import screen
    st, s, _ = http("/api/settings")
    check(s["exists"] and s["fingerprint"] and len(s["fingerprint"]) == 64, f"key created: {s}")
    created = [r for _, r in results.values() if r.get("default_key_created")]
    check(len(created) == 1 and "sealer" not in created[0]["stderr"], f"key note kept out of the import screen: {created}")
    # explicit per-file choices: lossy allowed, missing allowed, a chosen column
    uid, _ = results["f011.csv"]
    st, r, _ = http("/api/encode?" + q(id=uid, allow_lossy=1), "POST")
    rc, _, _ = cli("encode", os.path.join(SRC, "f011.csv"), os.path.join(CLI, "l.splg"), "--allow-lossy")
    check(r["exit"] == 0 == rc and r["output"] == "f011.splg" and "--allow-lossy" in r["options"], f"lossy allowed: {r}")
    uid, _ = results["f047.csv"]   # still refused without the choice: never lossy silently
    st, r, _ = http("/api/encode?" + q(id=uid), "POST")
    check(r["exit"] == 3 and r["output"] is None, f"not lossy without the choice: {r}")
    uid, _ = results["f088.csv"]
    st, r, _ = http("/api/encode?" + q(id=uid, allow_missing=1, column=2, time_column=1), "POST")
    check(r["exit"] == 0 and r["output"] == "f088.splg", f"missing allowed: {r}")
    uid, _ = results["f095.csv"]
    st, r, _ = http("/api/encode?" + q(id=uid, column=2, no_time=1), "POST")
    check(r["exit"] == 0 and r["output"] == "f095 (2).splg" and "--column 2" in r["options"], f"chosen column, free name: {r}")
    st, h, _ = http("/api/head?" + q(id=results["f023.csv"][0]))
    check(h["text"].replace("\r\n", "\n").startswith("a;b\nfoo;bar\n"), f"head for the column chooser: {h}")

    # ---- library and viewer data = the CLI's JSON, byte for byte
    st, lib, _ = http("/api/library")
    names = [f["name"] for f in lib["files"]]
    check(len(names) == len(want) + 3, f"library lists the files: {len(names)}")
    f0 = os.path.join(LIB, "f000.splg")
    for path, args in (("/api/summary?" + q(f="f000.splg"), ["summary", f0]),
                       ("/api/summary?" + q(f="f000.splg", all_blocks=1), ["summary", f0, "--all-blocks"]),
                       ("/api/summary?" + q(f="f000.splg", top_events=50), ["summary", f0, "--top-events", "50"]),
                       ("/api/summary?" + q(f="f000.splg", plateaus=1, drift=1, baseline="f001.splg"),
                        ["summary", f0, "--plateaus", "--drift", "--baseline", os.path.join(LIB, "f001.splg")]),
                       ("/api/zoom?" + q(f="f000.splg", start=10, count=50), ["zoom", f0, "--start", "10", "--count", "50", "--json"]),
                       ("/api/info?" + q(f="f000.splg"), ["info", f0])):
        st, r, _ = http(path)
        rc, out, _ = cli(*args)
        a, b = dict(r["result"] or {}), json.loads(out)
        a.pop("file", None); b.pop("file", None)   # the path as given (the GUI passes its absolute form)
        check(st == 200 and r["exit"] == rc and a == b, f"same JSON as the CLI: {args[0]} {args[2:]}")
    st, csv, hd = http("/api/decode?" + q(f="f000.splg", t=TOKEN), token=False, raw=True)
    rc, _, _ = cli("decode", f0, "--format", "csv", "--out", os.path.join(WORK, "d.csv"))
    check(st == 200 and csv == open(os.path.join(WORK, "d.csv"), "rb").read() and "attachment" in hd.get("Content-Disposition", ""), "decode = CLI decode")
    st, csv, hd = http("/api/decode?" + q(f="f000.splg", start=5, count=7, t=TOKEN), token=False, raw=True)
    rc, out, _ = cli("decode", f0, "--format", "csv", "--start", "5", "--count", "7")
    check(st == 200 and csv == out and "f000_5-12.csv" in hd.get("Content-Disposition", ""), "decode of a range")

    # ---- acceptance 4: a GUI-encoded file verifies the same in the CLI and in the verify screen
    for n in ("f000.splg", "f050.splg"):
        p = os.path.join(LIB, n)
        st, r, _ = http("/api/verify?" + q(f=n), "POST")
        rc, out, _ = cli("verify", p)
        j = json.loads(out)
        check(r["exit"] == rc == 0 and r["result"]["verdict"] == j["verdict"] == "ok", f"verify {n}: GUI {r['result'].get('verdict')} CLI {j['verdict']}")
        check(r["result"]["file_sha256"] == j["file_sha256"], "same hash")
        st, r2, _ = http("/api/verify?" + q(f=n, expect=j["file_sha256"]), "POST")
        check(r2["result"]["expect"]["match"] is True, "--expect matches")
        st, r3, _ = http("/api/verify?" + q(f=n, expect="0" * 64), "POST")
        check(r3["result"]["verdict"] == "failed" and r3["exit"] == 1, "--expect mismatch fails")
    st, r, _ = http("/api/verify?" + q(f="f000.splg", expect="xyz"), "POST")
    check(st == 400, "bad --expect refused")

    # ---- acceptance 3: one flipped byte. Verify fails and names the block; library and viewer still work
    with open(os.path.join(SRC, "long.csv"), "w") as f:   # several blocks, so the rest stays readable
        f.write("v\n" + "".join(f"{100 + rnd.gauss(0, 20):.1f}\n" for k in range(20000)))
    st, r, _ = http("/api/encode?" + q(id=upload(os.path.join(SRC, "long.csv"))), "POST")
    check(r["exit"] == 0 and r["output"] == "long.splg", f"long: {r}")
    bad = os.path.join(LIB, "long.splg")
    b = bytearray(open(bad, "rb").read())
    b[len(b) // 2] ^= 1
    open(bad, "wb").write(b)
    st, r, _ = http("/api/verify?" + q(f="long.splg"), "POST")
    v = r["result"]
    check(r["exit"] == 1 and v["verdict"] == "failed" and v["chain"]["status"] == "broken" and v["chain"]["first_bad_block"] is not None, f"tampered: {v.get('verdict')} {v.get('chain')}")
    rc, out, _ = cli("verify", bad)
    check(rc == 1 and json.loads(out)["verdict"] == "failed", "CLI agrees")
    st, r, _ = http("/api/summary?" + q(f="long.splg"))
    s = r["result"]
    check(st == 200 and s and s["status"] == "corrupt" and len(s["corrupt_blocks"]) >= 1, "library: summary still read, with corrupt blocks")
    st, r, _ = http("/api/summary?" + q(f="long.splg", all_blocks=1))
    check(r["result"] and len(r["result"]["blocks"]) >= 1, "viewer: blocks of a corrupt file")
    st, r, _ = http("/api/zoom?" + q(f="long.splg", start=0, count=100))
    check(r["result"] and r["result"]["returned"] >= 0, "viewer: zoom of a corrupt file")

    # ---- verify of uploads and folders (series numbers)
    sid = os.path.join(WORK, "series"); os.makedirs(sid)
    state = os.path.join(WORK, "s.state")
    for k in range(4):
        cli("encode", os.path.join(SRC, "f000.csv"), os.path.join(sid, f"s{k}.splg"), "--series", "lab1", "--state", state)
    ids = [upload(os.path.join(sid, f"s{k}.splg")) for k in (0, 1, 3)]   # number 3 of 4 missing
    st, r, _ = http("/api/verify_dir?" + q(ids=",".join(ids)), "POST")
    v = r["result"]
    check(v and v["verdict"] == "failed" and v["series"] and v["series"][0]["missing"], f"folder: missing number found: {v and v.get('series')}")
    check(sorted(r["names"].values()) == ["s0.splg", "s1.splg", "s3.splg"], f"names shown as given: {r['names']}")
    check(not os.path.exists(r["temp_folder"]), "temporary folder removed")
    st, r, _ = http("/api/verify_dir?" + q(workdir=1), "POST")
    rc, out, _ = cli("verify", "--dir", LIB)
    check(r["exit"] == rc and r["result"]["verdict"] == json.loads(out)["verdict"] == "failed", "work folder verify = CLI")
    uid = upload(bad, "long.splg")
    st, r, _ = http("/api/verify?" + q(id=uid), "POST")
    check(r["result"]["verdict"] == "failed" and r["file"] == "long.splg", "verify of an upload")

    # ---- acceptance 5 (API side): what the import / library / viewer screens show has no proof text
    proof = re.compile(r"seal|signature|signed|chain|verif|sha-?256|fingerprint|witness|証明|封印|署名|連鎖", re.I)
    for name, (_, r) in results.items():
        shown = (r.get("stdout") or "") + r["stderr"]
        check(not proof.search(shown), f"import screen text of {name}: {shown!r}")
    page = http("/?t=" + TOKEN, token=False, raw=True)[1].decode()
    outside = re.sub(r'<section id="tab-verify".*?</section>', "", page, flags=re.S)
    outside = re.sub(r'<section id="tab-settings".*?</section>', "", outside, flags=re.S)
    outside = re.sub(r'<button data-tab="verify".*?</button>', "", outside, flags=re.S)   # the tab's own label
    check(not proof.search(re.sub(r"<[^>]+>", " ", outside)), "page text outside the verify screen")
    st, js, _ = http("/app.js", token=False, raw=True)
    m = re.search(r"const I18N = \{(.*?)\n\};", js.decode(), re.S)
    bad_keys = []
    for km in re.finditer(r"(\w+): \[('(?:[^'\\]|\\.)*', '(?:[^'\\]|\\.)*')\]", m.group(1) if m else ""):
        if not km.group(1).startswith(("v_", "s_", "verify", "drop_splog", "pick_folder_batch", "tab_verify", "settings")) and proof.search(km.group(2)):
            bad_keys.append(km.group(1))
    check(m and not bad_keys, f"proof words only in the verify / settings strings: {bad_keys}")
finally:
    srv.terminate()
    try:
        srv.wait(10)
    except subprocess.TimeoutExpired:
        srv.kill()

print(f"{checks - fails}/{checks} checks passed" + ("" if fails == 0 else f", {fails} FAILED"))
sys.exit(1 if fails else 0)
