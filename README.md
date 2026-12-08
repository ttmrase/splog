# splog

**Lossless time-series logs with a built-in anomaly index.**
[日本語](README.ja.md)

splog stores a numeric time series (sensor readings, instrument output, equipment
monitoring) in a compact file. The file splits into two streams:

- **Stream A (mainline):** the normal points, delta-coded and compressed with zstd.
- **Stream B (anomaly index):** the points that a robust detector flagged as unusual,
  with their positions.

You can answer "where are the unusual parts?" by reading stream B and the block
headers only, without decompressing the mainline. Decoding always restores every
value bit-exactly, including NaN, ±0 and ±Inf. The detector only decides which
stream a point goes into; it never changes a value.

On our benchmarks the file is about the same size as plain delta + byte-shuffle +
zstd (±1%). Stuck-value spikes, such as drops to 0 or rail values, compress better.
So the anomaly index costs essentially no space.

## Install

Download a binary for Windows, Linux or macOS from the Releases page. Or build from
source. The build needs CMake 3.16+ and a C++17 compiler (GCC, Clang or MSVC). There
are no other dependencies, because zstd is bundled.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure   # optional
```

The tests need Python 3. Most Python tests also need numpy (`pip install numpy`), and
the MCP test uses the `mcp` package when it is installed. Without numpy, only the C++
tests and the field-report regression test (`field`) run.

The single executable is `build/splog` (`build/Release/splog.exe` with Visual Studio).
Without CMake, run `scripts/build_unix.sh` (Linux/macOS) or `scripts\build_win_clang.bat`
(Windows with LLVM clang).

## Quick start

```sh
# CSV with an ISO 8601 time column -> splog (time axis and unit detected automatically)
splog encode temperature.csv temperature.splg

# What is in the file, and where are the unusual parts? (JSON)
splog summary temperature.splg

# Look closely at one place
splog zoom temperature.splg --center 12345 --window 20

# Get the values back (exactly as written in the CSV)
splog decode temperature.splg --out restored.csv
```

## Input

| Input | How |
|---|---|
| CSV / TSV | Delimiter, header row, unit row, quotes, BOM, CRLF and `#` comments are detected automatically. Choose columns with `--column NAME\|N` and `--time-column NAME\|N`. |
| stdin | Use `-` as the input path. Use `-` as the output path to write to stdout. |
| Raw binary | Little-endian values: `--type i32\|f32\|i16\|u16\|f64`. |

- **Values are lossless by default.** Decimal text such as `23.45` is stored as an
  integer times 10^-d, and decodes back to the same text. splog refuses a
  conversion that would change values (float64 → float32, or decimals with too many
  digits for int32) and exits with code 3. Add `--allow-lossy` to accept the change.
  The file then records how many points changed and the largest absolute error.
- **Missing values** (empty, `NaN`, `NA`) are an error unless you pass
  `--allow-missing`. A blank line in the middle of the data counts as missing; it is
  never skipped silently. Missing points are stored as NaN and kept out of the
  mainline; `summary` lists them as `missing_runs` with the level just before and
  after each run.
- **Time axis:** splog takes the start time and the period (the median interval) from
  the time column. You can also set them with `--start 2026-12-03T09:00:00+09:00` and
  `--period 300s|5min|360Hz`. Where the recorded timestamps jump, splog stores the
  real time at that point (up to 4 jumps), so the times it reports stay exact.
- Name and unit: `--name`, `--unit`. splog also reads them from headers such as
  `temp (degC)` or `温度[°C]`.

## Commands

| Command | Output |
|---|---|
| `splog encode <in> <out>` | splog file and a short report |
| `splog summary <file>` | JSON: health (CRC, corrupt blocks), detector settings, series metadata, anomaly statistics, top events, stuck values, steps, notable blocks |
| `splog compare <a> <b>` | JSON: differences in anomaly counts, where they changed, and whether the detector settings match |
| `splog zoom <file>` | JSON or CSV rows `[index, value, is_anomaly]` for a range |
| `splog decode <file>` | CSV (`index,time,value`) or raw values (`--format raw\|raw-src`) |
| `splog verify <file>` | JSON: integrity, seal and time order (format v5), the file's SHA-256 |
| `splog info <file>` | JSON from the file header only (instant) |

Every position in the output is a 0-based index. Ranges are half-open
`[start, end)`. When the file has a time axis, splog adds `*_time` (ISO 8601) and
`duration_s` fields. See [docs/CLI.md](docs/CLI.md) for the JSON fields and
[docs/FORMAT.md](docs/FORMAT.md) for the file format.

Messages (errors and the encode report) are in English by default. Set
`SPLOG_LANG=ja` for Japanese. Without `SPLOG_LANG`, splog follows the locale
(`LC_ALL` / `LC_MESSAGES` / `LANG` starting with `ja`, or a Japanese Windows display
language). `SPLOG_LANG=en` forces English. JSON output is the same in every language.

## Use from AI assistants (MCP)

`mcp/splog_mcp.py` is an MCP server, so Claude Desktop, Claude Code and other MCP
clients can read splog logs directly: an overview first, then exact values only where
needed. It is a single Python file with no dependencies, it is read-only by default,
and it only opens files inside the folder you give it.

```sh
claude mcp add splog -- python /path/to/splog/mcp/splog_mcp.py --root /path/to/logs
```

See [docs/MCP.md](docs/MCP.md) for Claude Desktop and the options.

## Robustness

- Every block carries CRC32C checksums. A trailer records the block count and total
  length, so splog detects truncation, bit flips, missing or reordered blocks.
- A damaged file still yields every intact block. `summary` and `zoom` list the
  corrupt ranges explicitly (`corrupt_blocks`), and never invent values for them.
- The core encoder and decoder do no heap allocation after `init`.

## Time order and seals (format v5)

`splog encode --keep-time` stores every point's time exactly, not just a start time
and a period. `--seal` adds a seal: the SHA-256 of the file and the time-order
statistics. In both cases the file carries an *order witness*: the fewest points
whose times break the order (late points, and points that jumped ahead such as a
clock glitch). `splog verify` checks it in one pass and reports how many points are
out of order and how late they are.

```sh
splog encode log.csv log.splg --seal      # prints the file's SHA-256: keep it somewhere else
splog verify log.splg --expect <sha256> --tolerance 1s
```

A seal shows that the file is self-consistent. To show that a file was not replaced
later, compare its SHA-256 with a copy kept somewhere the writer cannot change
(`--expect`). A seal cannot tell whether the clock was right. See
[docs/FORMAT.md](docs/FORMAT.md#version-5-time-records-order-witness-and-seal).

## Limitations

- One series per file. For a multi-column CSV, encode each column separately.
- Values are stored as 32-bit integers or float32. float64 data that float32 cannot
  represent needs `--allow-lossy`.
- The detector flags points that stand out from the local level, such as spikes,
  steps, dropouts and stuck values. It does not see changes in shape or rhythm alone,
  such as a slow drift or a beat that is merely early.

## License

MIT, see [LICENSE](LICENSE). Bundled zstd is BSD-licensed, see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
