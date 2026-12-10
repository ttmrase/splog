# splog MCP server

`mcp/splog_mcp.py` lets an AI assistant that speaks the
[Model Context Protocol](https://modelcontextprotocol.io) (Claude Desktop, Claude Code
and others) read splog logs directly. The assistant gets an overview with
`splog_summary`, then zooms into the places that matter with `splog_zoom`, and cites
exact indexes, times and values.

The server is one Python file that uses only the standard library (Python 3.8+). It
calls the `splog` executable for every request and never loads a whole log into memory.

## Tools

| Tool | What it does |
|---|---|
| `splog_list_files` | Lists the `.splg` files in the data folder (and CSV/TSV inputs with `include_inputs`). |
| `splog_info` | Reads only the file header: type, unit, name, time axis, detector settings. |
| `splog_summary` | Overview of one log: health, detector, series, anomaly statistics, stuck values, steps, notable blocks; at the end `sealer` (identity, fingerprint, signature state), without any check or verdict. Optional detection channels, the same as the CLI's `--baseline` / `--plateaus` / `--drift`: `baseline` (a normal-operation log inside the data folder), `plateaus`, `drift`. Their output (`global.baseline`, `global.plateaus`, `global.drift`) is the CLI's JSON as is; without them the summary is unchanged. |
| `splog_compare` | Differences between two logs, with the main cause and the ranges that changed. |
| `splog_zoom` | Exact values of up to 2,000 points, with the anomaly flag of each point. |
| `splog_check` | Exact values of up to 100 listed indexes (any spread). The agent re-reads every value it cites right before answering. |
| `splog_verify` | Integrity, sealer and time order: CRCs, the hash chain, the seal (v5/v6), the signature (`verify_key`: a trusted `.pub` in the data folder), the sealer identity, the order witness and the file's SHA-256 (optionally compared with a value kept elsewhere). The only tool that gives verdicts (`ok`, `partial`, `nonconforming`, `failed`). |
| `splog_encode` | Converts a CSV/TSV/raw file into a new `.splg`. Only with `--allow-write`. |

All tools except `splog_encode` are read-only. The server also sends instructions
(how to investigate without making up values) and a prompt, `splog_investigate`.

Every tool description ends with an example call. When a call has a wrong argument
(a missing `count`, `indices` instead of `indexes`, a file that does not exist, ...), the
error reply says what was wrong, lists unknown argument names and shows a correct call
with the visible file names. The server keeps no state; retrying is up to the assistant.

The instructions tell the assistant to call `splog_verify` only when the user brings up
tampering, origin, integrity or trust, or when the summary shows corrupt blocks. In
ordinary reading it does not call it and does not bring up sealing in its answer. When
it does call it, it reports the verdict and its grounds (broken blocks, sealer, order
witness) only from the tool's output.

## Safety

- Every file a tool names must be inside the data folder (`--root`). Paths that leave
  it, including symbolic links that point outside, are refused.
- The absolute path of the data folder is removed from tool output.
- Without `--allow-write`, nothing is written. With it, `splog_encode` only creates
  `.splg` files inside the data folder, never overwrites unless asked, and refuses
  conversions that would change values unless the user agreed (`allow_lossy`).

## Setup

You need Python 3.8 or later and the `splog` executable. The server looks for `splog`
next to itself, in its parent folder, in `../build`, and on `PATH`; or pass
`--splog <path>`.

### Claude Code

```sh
claude mcp add splog -- python /path/to/splog/mcp/splog_mcp.py --root /path/to/logs
```

### Claude Desktop

Add this to `claude_desktop_config.json` (Settings > Developer > Edit Config) and restart
Claude Desktop:

```json
{
  "mcpServers": {
    "splog": {
      "command": "python",
      "args": ["C:\\splog\\mcp\\splog_mcp.py", "--root", "D:\\logs"]
    }
  }
}
```

On macOS / Linux use `python3` and forward slashes.

## Options

| Option | Meaning |
|---|---|
| `--root DIR` | Data folder (default: the current folder, or `SPLOG_MCP_ROOT`). |
| `--splog PATH` | The `splog` executable (default: see above, or `SPLOG_BIN`). |
| `--allow-write` | Enable `splog_encode`. |
| `--lang en\|ja` | Language of the tool descriptions, instructions and messages. Default: `SPLOG_LANG`, else the locale. |
| `--files a.splg,b.splg` | Show only these files (they also become an enum in the tool schema). |
| `--timeout S` | Seconds allowed per `splog` call (default 300). |

## Example questions

- "machine_temp.splg is a temperature sensor of an industrial machine. Where are the
  anomalies or signs of failure, and what is happening? Show the raw data."
- "Compare line_a_monday.splg and line_a_tuesday.splg. Why are there more anomalies?"
- "Is ecg_0412.splg intact? Up to where can it be read?"
- "normal_week.splg is a week of normal operation. Where does line_a.splg leave its normal range?"
  (the assistant passes `baseline`)
- "Has pump_7.splg been slowly losing pressure, and since when?" (the assistant passes `drift`)

The assistant's answers cite indexes and times that you can check yourself with
`splog zoom`.
