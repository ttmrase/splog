#!/usr/bin/env python3
"""単体ツール splog のテスト（コマンドの振り分け、info、日本語のパス、出力の改行）。
使い方: python3 test_single.py <splog> <作業ディレクトリ>   必要: Python 3.8+、numpy"""
import json, os, subprocess, sys
import numpy as np

SPLOG, WORK = sys.argv[1:3]
os.makedirs(WORK, exist_ok=True)
fails = 0; checks = 0

def check(c, msg):
    global fails, checks
    checks += 1
    if not c:
        fails += 1
        print("FAIL", msg)

def run(*args, rc=0, inp=None):
    p = subprocess.run([SPLOG, *map(str, args)], capture_output=True, input=inp)
    check(p.returncode == rc, f"rc {p.returncode} != {rc}: {args} {p.stderr.decode('utf-8', 'replace')[:300]}")
    return p

def w(n): return os.path.join(WORK, n)

# 日本語と空白を含むパス（Windows では UTF-16 で開けるかの確認になる）
d = w("計測 データ")
os.makedirs(d, exist_ok=True)
csv = os.path.join(d, "温度ログ 1.csv")
spl = os.path.join(d, "温度ログ 1.splg")
rng = np.random.default_rng(7)
vals = np.round(20 + np.cumsum(rng.normal(0, 0.01, 20000)) + rng.normal(0, 0.05, 20000), 2)
vals[12345] = 95.5
with open(csv, "w", encoding="utf-8", newline="") as f:
    f.write("時刻,温度[°C]\n")
    for i, v in enumerate(vals):
        f.write(f"2026-12-03T{9 + i // 3600:02d}:{i // 60 % 60:02d}:{i % 60:02d}+09:00,{v:.2f}\n")

print("[1] encode / info / summary / zoom / decode")
p = run("encode", csv, spl)
check(b"20000 points" in p.stdout, "encode report")
check(os.path.exists(spl), "encoded file at a non-ASCII path")
info = json.loads(run("info", spl).stdout)
check(info["valid_header"] and info["format_version"] == 4 and info["unit"] == "°C" and info["name"] == "温度"
      and info["start"] == "2026-12-03T09:00:00+09:00" and info["period_s"] == 1 and info["scale_exp"] == -2, f"info {info}")
s = json.loads(run("summary", spl).stdout)
check(s["series"]["name"] == "温度" and s["global"]["mainline_samples"] + s["detected_anomalies"]["count"] == 20000, "summary")
ev = s["detected_anomalies"]["top_events"][0]
check(ev["peak_index"] == 12345 and ev["peak"] == 95.5 and ev["start_time"] == "2026-12-03T12:25:45+09:00", f"top event {ev}")
z = run("zoom", spl, "--center", "12345", "--window", "2").stdout
check(b"\r" not in z and json.loads(z)["rows"][2] == [12345, 95.5, 1], "zoom json, LF only")
out = run("decode", spl).stdout
check(b"\r" not in out and out.count(b"\n") == 20001, "decode csv to stdout, LF only")
back = os.path.join(d, "戻し.csv")
run("decode", spl, "--out", back)
lines = open(back, encoding="utf-8").read().split("\n")
check(lines[12346].split(",")[2] == "95.50" and len(lines) == 20002, "decode --out to a non-ASCII path")

print("[2] 単体ツールと従来の 2 本で同じ出力")
legacy_dir = os.path.dirname(os.path.abspath(SPLOG))
ext = ".exe" if os.name == "nt" else ""
cli = os.path.join(legacy_dir, "splog-cli" + ext)
if os.path.exists(cli):
    a = run("summary", spl).stdout
    b = subprocess.run([cli, "summary", spl], capture_output=True).stdout
    check(a == b, "summary identical to splog-cli")
else:
    print("  splog-cli が無いので省略")

print("[3] 標準入力・誤り")
x = np.round(rng.normal(0, 100, 5000)).astype("<i2")
p = run("encode", "-", "-", "--type", "i16", "--quiet", inp=x.tobytes())
open(w("stdin.splg"), "wb").write(p.stdout)
check(run("decode", w("stdin.splg"), "--format", "raw-src").stdout == x.tobytes(), "stdin -> stdout -> raw-src")
run("frobnicate", rc=2)
run("info", w("does-not-exist.splg"), rc=2)
open(w("junk.splg"), "wb").write(b"not a splog file at all")
check(json.loads(run("info", w("junk.splg"), rc=1).stdout)["valid_header"] is False, "info on junk")
v = run("version").stdout.decode()
check(v.startswith("splog ") and "format v4" in v, f"version {v}")
check(b"usage" in run("help").stdout, "help")

print(f"結果: {checks} 項目中 {checks - fails} 合格" + ("、すべて合格" if not fails else f"、{fails} 件失敗"))
sys.exit(1 if fails else 0)
