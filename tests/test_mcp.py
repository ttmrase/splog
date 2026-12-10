#!/usr/bin/env python3
"""Tests for the splog MCP server (protocol, tools, path safety, Japanese paths, damaged files).
Usage: python3 test_mcp.py <splog> <splog_mcp.py> <work dir>     Needs: Python 3.8+, numpy
If the official MCP Python SDK (pip install mcp) is installed, a session through its stdio client is tested too."""
import json, os, shutil, subprocess, sys
import numpy as np

os.environ["SPLOG_LANG"] = "en"
SPLOG, SERVER, WORK = (os.path.abspath(x) for x in sys.argv[1:4])
fails = 0; checks = 0

def check(c, msg):
    global fails, checks
    checks += 1
    if not c:
        fails += 1
        print("FAIL", msg)

# ---------------------------------------------------------------- data
root = os.path.join(WORK, "mcp_root")
shutil.rmtree(root, ignore_errors=True)
os.makedirs(os.path.join(root, "計測 2026"))
rng = np.random.default_rng(7)
n = 50000
x = (20 + 0.5 * np.sin(np.arange(n) / 500) + rng.normal(0, 0.05, n)).round(2)
x[30000:30002] += 15                      # short spike (<= M points, so the detector puts it in B)
x[40000:40200] = 0                        # dropout
with open(os.path.join(root, "temp.csv"), "w", encoding="utf-8") as f:
    f.write("time,temp (degC)\n")
    for i in range(n):
        s = 1767225600 + 60 * i            # 2026-01-01T00:00:00Z, 1 min
        f.write(f"{s},{x[i]:.2f}\n")
def enc(*a, rc=0):
    p = subprocess.run([SPLOG, "encode", *a, "--quiet"], capture_output=True)
    if p.returncode != rc: print("encode failed", a, p.stderr.decode(errors="replace"))
enc(os.path.join(root, "temp.csv"), os.path.join(root, "temp.splg"), "--time-column", "1", "--time-unit", "s")
shutil.copy(os.path.join(root, "temp.splg"), os.path.join(root, "計測 2026", "温度 ログ.splg"))
y = x.copy(); y[10000:10050] += 9
with open(os.path.join(root, "temp_b.csv"), "w") as f:
    f.write("v\n" + "\n".join(f"{v:.2f}" for v in y) + "\n")
enc(os.path.join(root, "temp_b.csv"), os.path.join(root, "temp_b.splg"))
# damaged copy: flip one byte in the middle of the file (inside some block's payload)
b = bytearray(open(os.path.join(root, "temp.splg"), "rb").read()); b[len(b) // 2] ^= 0x20
open(os.path.join(root, "damaged.splg"), "wb").write(bytes(b))
outside = os.path.join(WORK, "outside.splg"); shutil.copy(os.path.join(root, "temp.splg"), outside)

# ---------------------------------------------------------------- a tiny stdio client
class Client:
    def __init__(self, *extra, env=None):
        e = dict(os.environ, **(env or {}))
        self.p = subprocess.Popen([sys.executable, SERVER, "--root", root, "--splog", SPLOG, *extra],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=e)
        self.id = 0
    def send(self, obj):
        self.p.stdin.write(json.dumps(obj).encode() + b"\n"); self.p.stdin.flush()
    def recv(self):
        line = self.p.stdout.readline()
        return json.loads(line) if line else None
    def req(self, method, params=None):
        self.id += 1
        self.send({"jsonrpc": "2.0", "id": self.id, "method": method, **({"params": params} if params is not None else {})})
        r = self.recv()
        check(r is not None and r.get("id") == self.id, f"response id for {method}: {r}")
        return r
    def init(self, ver="2025-06-18"):
        r = self.req("initialize", {"protocolVersion": ver, "capabilities": {}, "clientInfo": {"name": "test", "version": "0"}})
        self.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        return r
    def tool(self, name, args):
        r = self.req("tools/call", {"name": name, "arguments": args})
        res = r.get("result", {})
        return res.get("content", [{}])[0].get("text", ""), res.get("isError")
    def close(self):
        self.p.stdin.close(); self.p.wait(timeout=10)

print("[1] protocol")
c = Client()
r = c.init()
res = r["result"]
check(res["protocolVersion"] == "2025-06-18" and res["serverInfo"]["name"] == "splog" and "tools" in res["capabilities"], f"initialize {res}")
check("splog_zoom" in res.get("instructions", "") and "[start, end)" in res["instructions"], "instructions included")
tools = c.req("tools/list")["result"]["tools"]
names = [t["name"] for t in tools]
check(names == ["splog_list_files", "splog_info", "splog_summary", "splog_compare", "splog_zoom", "splog_check", "splog_verify"], f"tool names {names}")
check(all(t["inputSchema"]["type"] == "object" and t["annotations"]["readOnlyHint"] for t in tools), "schemas and read-only hints")
check(c.req("ping")["result"] == {}, "ping")
check(c.req("frobnicate")["error"]["code"] == -32601, "unknown method")
c.send({"jsonrpc": "2.0", "method": "notifications/cancelled", "params": {"requestId": 99}})   # no reply expected
c.p.stdin.write(b"{not json\n"); c.p.stdin.flush()
check(c.recv()["error"]["code"] == -32700, "parse error")
c.send([{"jsonrpc": "2.0", "id": 100, "method": "ping"}, {"jsonrpc": "2.0", "method": "notifications/x"}])
br = c.recv(); check(isinstance(br, list) and len(br) == 1 and br[0]["id"] == 100, f"batch {br}")
pl = c.req("prompts/list")["result"]["prompts"]; check(pl[0]["name"] == "splog_investigate", "prompts/list")
pg = c.req("prompts/get", {"name": "splog_investigate", "arguments": {"files": "temp.splg"}})["result"]
check("temp.splg" in pg["messages"][0]["content"]["text"], "prompts/get")
r2 = Client(); res2 = r2.init("1999-01-01")["result"]; r2.close()
check(res2["protocolVersion"] == "2025-11-25", "unknown protocol version -> newest supported")

print("[2] tools")
t, e = c.tool("splog_list_files", {})
fl = json.loads(t)["files"]; fn = sorted(f["file"] for f in fl)
check(not e and fn == ["damaged.splg", "temp.splg", "temp_b.splg", "計測 2026/温度 ログ.splg"], f"list_files {fn}")
t, e = c.tool("splog_list_files", {"include_inputs": True, "pattern": "*.csv"})
check(sorted(f["file"] for f in json.loads(t)["files"]) == ["temp.csv", "temp_b.csv"], "list_files inputs")
t, e = c.tool("splog_info", {"file": "temp.splg"})
info = json.loads(t)
check(not e and info["valid_header"] and info["format_version"] == 6 and info["unit"] == "degC", f"info {t[:200]}")
t, e = c.tool("splog_summary", {"file": "temp.splg", "top_events": 5, "merge_gap": 0})
s = json.loads(t)
check(not e and s["status"] == "ok" and s["valid_samples"] == n, "summary ok")
check(s["series"]["time_axis"]["start"].startswith("2026-01-01T00:00:00") and s["series"]["time_axis"]["period_s"] == 60, f"time axis {s['series'].get('time_axis')}")
check(s["global"]["mainline_min_run"]["start"] == 40000 and s["global"]["mainline_min_run"]["end"] == 40200, f"dropout run {s['global'].get('mainline_min_run')}")
check(root not in t and root.replace("\\", "\\\\") not in t, "data folder path hidden")
sl = s.get("sealer", {})
check(list(s)[-1] == "sealer" and set(sl) == {"identity", "public_key_fingerprint", "signature"}, f"sealer is last, three fields only {list(s)[-3:]} {sl}")
check(sl.get("identity") == "present" and len(sl.get("public_key_fingerprint") or "") == 64 and sl.get("signature") == "unsigned", f"summary sealer {sl}")
check(not any(w in t for w in ("verify_verdict", "nonconform", "self-declared", "conforming")), "no proof notes in the overview (addendum 3, R3)")
t, e = c.tool("splog_zoom", {"file": "temp.splg", "start": 29995, "count": 20})
z = json.loads(t)
rows = z["rows"]
check(not e and rows[0][0] == 29995 and len(rows) == 20 and abs(rows[5][1] - x[30000]) < 1e-9, f"zoom rows {rows[:6]}")
check(rows[5][-1] == 1 and rows[6][-1] == 1 and rows[4][-1] == 0, f"zoom flags the spike {rows[3:8]}")
check("start_time" in z, "zoom start_time")
t, e = c.tool("splog_check", {"file": "temp.splg", "indexes": [30001, 5, 30000, 45000, 5, 49999, 50000]})
ck = json.loads(t) if not e else {}
pv = {p["index"]: p for p in ck.get("points", [])}
check(not e and sorted(pv) == [5, 30000, 30001, 45000, 49999] and ck.get("unreadable") == [50000], f"check points {ck}")
check(pv.get(30000, {}).get("value") == rows[5][1] and pv[30000]["is_anomaly"] == 1 and pv.get(5, {}).get("is_anomaly") == 0, "check values == zoom")
t, e = c.tool("splog_check", {"file": "temp.splg", "indexes": list(range(101))})
check(e and "1..100" in t, "check count limit")
t, e = c.tool("splog_zoom", {"file": "temp.splg", "start": 0, "count": 5000})
check(e and "count must be" in t, "zoom count limit")
t, e = c.tool("splog_verify", {"file": "temp.splg"})
vf = json.loads(t) if not e else {}
check(not e and vf.get("verdict") == "ok" and vf.get("sealed") is False and len(vf.get("file_sha256", "")) == 64, f"verify {t[:200]}")
check(vf.get("sealer", {}).get("public_key_fingerprint") == sl.get("public_key_fingerprint") and vf.get("chain", {}).get("status") == "ok", "verify sealer")
t, e = c.tool("splog_verify", {"file": "temp.splg", "verify_key": "temp.splg"})
check(e and ".pub" in t, "verify_key must be a .pub file")
t, e = c.tool("splog_verify", {"file": "temp.splg", "expect": "0" * 64, "tolerance": "500ms"})
vf = json.loads(t) if not e else {}
check(not e and vf.get("verdict") == "failed" and vf["expect"]["match"] is False, "verify --expect mismatch")
t, e = c.tool("splog_verify", {"file": "temp.splg", "expect": "zz"})
check(e and "SHA-256" in t, "verify expect validated")
t, e = c.tool("splog_verify", {"file": "temp.splg", "tolerance": "1; rm"})
check(e and "tolerance" in t, "verify tolerance validated")
t, e = c.tool("splog_compare", {"file_a": "temp.splg", "file_b": "temp_b.splg", "strict": False})
cmp_ = json.loads(t)
check(not e and "delta_breakdown" in cmp_ and "changed_ranges" in cmp_, "compare")
t, e = c.tool("splog_summary", {"file": "計測 2026/温度 ログ.splg", "top_events": 3, "merge_gap": 0})
check(not e and json.loads(t)["valid_samples"] == n, "Japanese path with spaces")
t, e = c.tool("splog_summary", {"file": "damaged.splg", "top_events": 3, "merge_gap": 0})
d = json.loads(t)
check(not e and d["status"] == "corrupt" and d["corrupt_blocks"], f"damaged file reports corrupt {t[:200]}")

print("[3] path safety")
for bad in ("../outside.splg", outside, "/etc/passwd" if os.name != "nt" else "C:\\Windows\\win.ini", "計測 2026/../../outside.splg", "", "."):
    t, e = c.tool("splog_info", {"file": bad})
    check(e and t.startswith("error:"), f"refused {bad!r}: {t[:120]}")
t, e = c.tool("splog_info", {"file": "missing.splg"})
check(e and "not found" in t, "missing file")
t, e = c.tool("splog_encode", {"input": "temp.csv", "output": "x.splg"})
check(e and "unknown tool" in t, "encode disabled by default")
t, e = c.tool("splog_zoom", {"file": "temp.splg", "start": "abc", "count": 1})
check(e and t.startswith("error:"), "bad argument type")
c.close()
if os.name != "nt":
    os.symlink(outside, os.path.join(root, "link.splg"))
    c = Client(); c.init()
    t, e = c.tool("splog_info", {"file": "link.splg"})
    check(e and "outside" in t, "symlink pointing outside is refused")
    c.close()
    os.remove(os.path.join(root, "link.splg"))

print("[4] --files and --allow-write")
c = Client("--files", "temp.splg,temp_b.splg", "--allow-write")
c.init()
tools = c.req("tools/list")["result"]["tools"]
def bad_kw(x, path=""):     # schema keywords the Claude API rejects in tool definitions (found in the field: maxItems)
    out = []
    if isinstance(x, dict):
        for k, v in x.items():
            if k == "maxItems" or (k == "minItems" and v not in (0, 1)):
                out.append(path + "/" + k)
            out += bad_kw(v, path + "/" + k)
    elif isinstance(x, list):
        for i, v in enumerate(x): out += bad_kw(v, f"{path}[{i}]")
    return out
check(not any(bad_kw(t.get("inputSchema")) for t in tools), f"no schema keywords the API rejects {[bad_kw(t.get('inputSchema')) for t in tools]}")
zs = [t for t in tools if t["name"] == "splog_zoom"][0]
check(zs["inputSchema"]["properties"]["file"]["enum"] == ["temp.splg", "temp_b.splg"], "file enum when restricted")
check(tools[-1]["name"] == "splog_encode" and not tools[-1]["annotations"]["readOnlyHint"], "encode listed with --allow-write")
t, e = c.tool("splog_info", {"file": "damaged.splg"})
check(e and "unknown file" in t, "files outside --files are refused")
c.close()
c = Client("--allow-write"); c.init()
t, e = c.tool("splog_encode", {"input": "temp.csv", "output": "new/x.splg"})
check(e and "folder" in t, "missing output folder")
t, e = c.tool("splog_encode", {"input": "temp.csv", "output": "enc.splg", "unit": "degC", "name": "temp"})
check(not e and "points" in t and os.path.exists(os.path.join(root, "enc.splg")), f"encode {t[:200]}")
t, e = c.tool("splog_encode", {"input": "temp.csv", "output": "enc.splg"})
check(e and "already exists" in t, "no overwrite by default")
t, e = c.tool("splog_encode", {"input": "temp.csv", "output": "enc.splg", "overwrite": True})
check(not e, "overwrite=true")
t, e = c.tool("splog_encode", {"input": "temp.csv", "output": "../escape.splg"})
check(e and "outside" in t and not os.path.exists(os.path.join(WORK, "escape.splg")), "encode output outside refused")
t, e = c.tool("splog_encode", {"input": "temp.csv", "output": "enc.txt"})
check(e and ".splg" in t, "output must be .splg")
with open(os.path.join(root, "f64.csv"), "w") as f:
    f.write("v\n" + "\n".join(f"{v:.12f}" for v in rng.normal(0, 1, 1000)) + "\n")
t, e = c.tool("splog_encode", {"input": "f64.csv", "output": "f64.splg"})
check(e and "--allow-lossy" in t and not os.path.exists(os.path.join(root, "f64.splg")), f"lossy refused {t[:200]}")
t, e = c.tool("splog_list_files", {})
check("enc.splg" in [f["file"] for f in json.loads(t)["files"]], "new file listed")
c.close()

print("[5] Japanese")
c = Client("--lang", "ja", "--allow-write"); r = c.init()
check("全体像" in r["result"]["instructions"], "Japanese instructions")
tools = c.req("tools/list")["result"]["tools"]
check("まず最初にこれを呼ぶ" in [t for t in tools if t["name"] == "splog_summary"][0]["description"], "Japanese descriptions")
t, e = c.tool("splog_encode", {"input": "f64.csv", "output": "f64.splg"})
check(e and "値が変わります" in t, "encoder messages follow the language")
t, e = c.tool("splog_info", {"file": "../outside.splg"})
check(e and "フォルダの外" in t, "Japanese error")
c.close()

print("[6] official MCP SDK client")
try:
    import anyio
    from mcp import ClientSession, StdioServerParameters
    from mcp.client.stdio import stdio_client
except Exception:
    print("  skipped: the mcp package is not installed")
else:
    def g(o, *names):   # field names differ between SDK versions (serverInfo / server_info)
        for nm in names:
            if hasattr(o, nm): return getattr(o, nm)
        return None
    async def sdk():
        params = StdioServerParameters(command=sys.executable, args=[SERVER, "--root", root, "--splog", SPLOG], env=dict(os.environ))
        async with stdio_client(params) as (rd, wr):
            async with ClientSession(rd, wr) as session:
                ini = await session.initialize()
                check(g(g(ini, "server_info", "serverInfo"), "name") == "splog" and bool(ini.instructions), "sdk initialize")
                lt = await session.list_tools()
                check(len(lt.tools) == 7, "sdk list_tools")
                cr = await session.call_tool("splog_zoom", {"file": "temp.splg", "start": 40198, "count": 4})
                rows = json.loads(cr.content[0].text)["rows"]
                check(not g(cr, "is_error", "isError") and [r[0] for r in rows] == [40198, 40199, 40200, 40201] and rows[0][1] == 0, f"sdk call_tool {rows}")
                cr = await session.call_tool("splog_info", {"file": "../outside.splg"})
                check(g(cr, "is_error", "isError"), "sdk error result")
                pr = await session.get_prompt("splog_investigate", {"files": "temp.splg"})
                check("temp.splg" in pr.messages[0].content.text, "sdk get_prompt")
    anyio.run(sdk)

print("[7] detection channels (baseline / plateaus / drift) and error hints")
def cli_summary(*a):
    p = subprocess.run([SPLOG, "summary", *a], capture_output=True, cwd=root)
    return p.stdout.decode("utf-8").strip()
c = Client(); c.init()
tools = {t["name"]: t for t in c.req("tools/list")["result"]["tools"]}
sp = tools["splog_summary"]["inputSchema"]
check({"baseline", "plateaus", "drift"} <= set(sp["properties"]) and sp["required"] == ["file", "top_events", "merge_gap"],
      f"summary: optional channel arguments, required unchanged {sp['required']}")
check(all("Example: {" in t["description"] for t in tools.values()), "every tool description carries an example call")
base = ["temp_b.splg", "--top-events", "20", "--merge-gap", "0"]
# without the channels: the same JSON as the CLI, and no channel sections (opt-in, as in the CLI)
t0, e = c.tool("splog_summary", {"file": "temp_b.splg", "top_events": 20, "merge_gap": 0})
check(not e and t0 == cli_summary(*base), "summary without channels == CLI")
g0 = json.loads(t0)["global"]
check(not any(k in g0 for k in ("baseline", "plateaus", "drift")), "no channel sections unless asked")
t1, e = c.tool("splog_summary", {"file": "temp_b.splg", "top_events": 20, "merge_gap": 0, "plateaus": False, "drift": "false", "baseline": ""})
check(not e and t1 == t0, "false / empty channel arguments == no channels")
# each channel alone and all three together: byte-identical to the CLI with the same file and options
for args, cli in (({"baseline": "temp.splg"}, ["--baseline", "temp.splg"]), ({"plateaus": True}, ["--plateaus"]), ({"drift": True}, ["--drift"]),
                  ({"baseline": "計測 2026/温度 ログ.splg", "plateaus": True, "drift": True}, ["--baseline", "計測 2026/温度 ログ.splg", "--plateaus", "--drift"])):
    t, e = c.tool("splog_summary", {"file": "temp_b.splg", "top_events": 20, "merge_gap": 0, **args})
    want = cli_summary(*base, *cli)
    check(not e and t == want and json.loads(t) == json.loads(want), f"summary {args} == CLI {cli}")
    g = json.loads(t)["global"] if not e else {}
    for k, on in (("baseline", "baseline" in args), ("plateaus", args.get("plateaus")), ("drift", args.get("drift"))):
        check((k in g) == bool(on), f"global.{k} present only when asked {args}")
    if "baseline" in g:
        check(g["baseline"]["state"] == "ok" and "intervals" in g["baseline"], f"baseline state {g['baseline'].get('state')}")
check(root not in t and root.replace("\\", "\\\\") not in t, "data folder path hidden (channels)")
# baseline obeys the same path rules as every file
for bad in ("../outside.splg", outside, "計測 2026/../../outside.splg"):
    t, e = c.tool("splog_summary", {"file": "temp_b.splg", "top_events": 20, "merge_gap": 0, "baseline": bad})
    check(e and "outside" in t, f"baseline outside the data folder refused {bad!r}: {t[:100]}")
t, e = c.tool("splog_summary", {"file": "temp_b.splg", "top_events": 20, "merge_gap": 0, "baseline": "nope.splg"})
check(e and "not found" in t, "baseline missing")
t, e = c.tool("splog_summary", {"file": "temp_b.splg", "top_events": 20, "merge_gap": 0, "baseline": 3})
check(e and "baseline" in t, "baseline must be a string")
t, e = c.tool("splog_summary", {"file": "temp_b.splg", "top_events": 20, "merge_gap": 0, "plateaus": "maybe"})
check(e and "plateaus must be true or false" in t and "correct call" in t, f"bad boolean with hint {t[:200]}")
# error replies show how to call the tool (the server keeps no state)
t, e = c.tool("splog_zoom", {"file": "temp.splg", "start": 100, "end": 120})
check(e and "count is required" in t and "unknown argument(s) end" in t and '"count": 21' in t, f"zoom end -> hint {t}")
t, e = c.tool("splog_check", {"file": "temp.splg", "indices": [1, 2]})
check(e and "the key is indexes" in t and '"indexes": [' in t, f"check indices -> hint {t}")
t, e = c.tool("splog_check", {"file": "temp.splg", "indexes": 5})
check(not e and json.loads(t)["points"][0]["index"] == 5, "check accepts a single integer")
t, e = c.tool("splog_summary", {"file": "temp.splg", "top_events": "twenty", "merge_gap": 0})
check(e and "top_events must be an integer" in t and "correct call" in t, f"summary bad int -> hint {t[:200]}")
t, e = c.tool("splog_info", {"file": "missing.splg"})
check(e and "not found" in t and "correct call" in t, "file not found -> hint")
t, e = c.tool("splog_nope", {})
check(e and "the tools are" in t, "unknown tool -> tool names")
c.close()
if os.name != "nt":
    os.symlink(outside, os.path.join(root, "link.splg"))
    c = Client(); c.init()
    t, e = c.tool("splog_summary", {"file": "temp.splg", "top_events": 20, "merge_gap": 0, "baseline": "link.splg"})
    check(e and "outside" in t, "baseline symlink pointing outside is refused")
    c.close()
    os.remove(os.path.join(root, "link.splg"))
c = Client("--files", "temp.splg,temp_b.splg"); c.init()
t, e = c.tool("splog_summary", {"file": "temp_b.splg", "top_events": 20, "merge_gap": 0, "baseline": "damaged.splg"})
check(e and "unknown file" in t, "baseline outside --files refused")
sp = [x for x in c.req("tools/list")["result"]["tools"] if x["name"] == "splog_summary"][0]["inputSchema"]["properties"]
check(sp["baseline"].get("enum") == ["temp.splg", "temp_b.splg"], "baseline enum when restricted")
t, e = c.tool("splog_zoom", {"file": "temp.splg", "start": 1})
check(e and '"file": "temp.splg"' in t, f"hint uses the visible file names {t}")
t, e = c.tool("splog_summary", {"file": "temp_b.splg", "top_events": 20, "merge_gap": 0, "baseline": "temp.splg"})
check(not e and json.loads(t)["global"]["baseline"]["state"] == "ok", "baseline within --files")
c.close()
c = Client("--lang", "ja"); c.init()
t, e = c.tool("splog_zoom", {"file": "temp.splg", "start": 1, "end": 5})
check(e and "正しい呼び方の例" in t, "Japanese hint")
c.close()

print(f"result: {checks - fails} of {checks} passed" + (", all passed" if not fails else f", {fails} FAILED"))
sys.exit(1 if fails else 0)
