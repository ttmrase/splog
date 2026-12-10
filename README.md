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

## Workbench in the browser (splog gui)

```sh
splog gui            # the current folder is the work folder
splog gui D:\logs    # or name one; --port N, --no-browser
```

`splog gui` serves a small web page from the splog executable itself and opens it in
your browser. It listens on 127.0.0.1 only, the address carries a random token for
this run, and nothing is sent anywhere else. There is nothing to install: the page is
inside the executable.

- **Import:** drop CSV / TSV files or whole folders and encode them in one go. Each file
  shows its result. A refused lossy conversion (exit 3) shows the reason and a button
  that allows the change for that file only; nothing is ever made lossy silently. When
  the CLI stops on a file (for example columns it cannot pick, or missing values), you
  can choose the value and time columns, or `--allow-missing`, and encode it again.
  The defaults are the CLI's.
- **Library:** the splog files in the work folder with points, period, anomalies,
  missing values, corrupt blocks and format version; search by name, sort by anomalies
  or date.
- **Viewer:** a chart that stays interactive for 10 million points (block summaries
  when zoomed out, the real points when zoomed in), anomalies as markers, missing runs
  and unreadable blocks as bands, top events linked to the chart, and the optional
  `--baseline` / `--plateaus` / `--drift` channels drawn as intervals. Save the whole
  file or the shown range as CSV.
- **Verify:** the only screen that shows the proof: verdict, hash chain, sealer and
  signature, order witness, `--expect`, and folders with missing series numbers.
- **Settings:** the default sealer key's fingerprint (making keys is the CLI's job).

Every number on the page is the JSON of `splog summary`, `zoom`, `info`, `verify` (or
the `encode` report), run by the same executable: the page and the CLI cannot disagree.
See [docs/CLI.md](docs/CLI.md#gui).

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
| `splog summary <file> --baseline <normal>` | Same JSON plus `global.baseline`: where the level left the range of a log of normal operation |
| `splog summary <file> --plateaus` | Same JSON plus `global.plateaus`: short level shifts (about 4 to 40 points) that return |
| `splog summary <file> --drift` | Same JSON plus `global.drift`: slow drifts out of the range of the start of the file (CUSUM) |
| `splog compare <a> <b>` | JSON: differences in anomaly counts, where they changed, and whether the detector settings match |
| `splog zoom <file>` | JSON or CSV rows `[index, value, is_anomaly]` for a range |
| `splog decode <file>` | CSV (`index,time,value`) or raw values (`--format raw\|raw-src`) |
| `splog verify <file>` | JSON: hash chain, seal, signature, sealer identity, series number, time order, conformance verdict (also `--dir` for a folder) |
| `splog anchor <file>` | one JSON line to keep elsewhere, for `verify --anchor` |
| `splog keygen <name>` | a sealer key pair `<name>.key` / `<name>.pub` |
| `splog info <file>` | JSON from the file header only (instant) |
| `splog gui [folder]` | the local workbench in the browser (see above) |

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

## Sealing at acquisition (format v6)

Every file splog writes is format v6: each block is linked into a SHA-256 hash chain,
and the file header carries the public key of the *sealer* (the program that encoded
it) and its fingerprint. Run splog next to the instrument and encode its output as soon
as it arrives; any later change to the values, the anomaly index or the times, and any
missing, reordered or truncated block, is detected, and `splog verify` names the first
block that differs.

```sh
splog encode run.csv run.splg --keep-time --seal --sign --series lab1-hplc2 --state lab1.state
splog anchor run.splg >> anchors.jsonl      # keep this line where the writer cannot change it
splog verify run.splg --anchor anchors.jsonl --verify-key sealer.pub
splog verify --dir runs/                    # also reports missing series numbers
```

Everyday use does not change: `encode`, `decode`, `summary` and `zoom` take the same
arguments and print the same things as before (the summary JSON gains one `sealer`
field at the end). The proof only shows when you run `splog verify`. Nothing needs an
account, a network or an outside service; anchoring a file elsewhere is up to you.

Why the chain is on by default: proof that has to be switched on is rarely used (PGP is
the precedent), the chain costs 8 bytes per block of thousands of points (plus 288 bytes per file), and the
format is young enough that this is the cheapest time to change the default. A future
where raw data must be handed in needs files that are chained from the start.

- `--keep-time` stores every point's time; the file then carries an *order witness*
  (the fewest points that break the time order, and how late they are).
- `--seal` seals the chain head, the order statistics, the file length and the block
  count; `--sign` adds an Ed25519 signature made with the sealer key.
- `--series ID --state FILE` numbers the files of a series, so a sealed file that is not
  handed in leaves a missing number.
- `splog keygen NAME` makes a key pair. Without `--key`, the first encode makes a
  per-user default key (like an SSH host key) and prints its fingerprint once. For an
  instrument, prepare the key explicitly with `splog keygen` and pass it with `--key`;
  see [Keys](docs/FORMAT.md#keys) for where keys live and their permissions.
- `--version 4` and `--version 5` still write the old formats. Every older file can be
  read and verified, and is reported as *nonconforming* (no sealer identity).

`verify` exits 0 when everything checks out, 1 when something is wrong, 4 when
something could not be checked (for example a signature without `--verify-key`), and 5
when the file is readable but nonconforming. "Could not check" is never reported as
success.

### Trust boundary

What a sealed file can prove:

- Since it was sealed, the data, the anomaly index and the time information have not
  changed by a single bit.
- How the time order is broken: how many points, and how late (order witness).
- With a signature: that the holder of that key sealed it.
- With an external anchor: that a file with this content existed at the time it was
  anchored.

What it cannot prove:

- That the instrument really produced these values (as long as sealing happens outside
  the instrument).
- That the clock was right.
- That no experiment went unsealed (but the series number leaves a missing number).
- The identity shows who sealed the file; it does not guarantee that the data are right.

The sealer identity is there for attribution and accountability, not to guarantee that
the content is right. A vendor that builds splog into its acquisition system as the
sealer attaches that system's public key to every file; a fork that replaces the key is
told apart as a different sealer (as with APK signing). The link between a key and an
organisation starts from what the organisation declares, as with SSH host keys.

**Third-party verification.** The scheme assumes that at least one verifier is
independent of whoever submits a file. If the submitter and the verifier collude and
both use forks that drop the rules, a check between those two will pass; this is a
limit of any attestation scheme, not a flaw of this one. The defence is that anyone can
verify again later: `splog verify` is free, runs offline on its own and checks a file
completely from the file alone; an anchor line is enough to re-check a file later; and
older files and files without an identity are always reported as readable but
nonconforming.

**The name "splog compatible".** An implementation may call itself splog compatible
only if the files it seals carry a sealer identity and pass the reference verifier. The
code licence (MIT) does not change.

See [docs/FORMAT.md](docs/FORMAT.md#version-6-hash-chain-sealer-identity-seal-version-2-signature-series-number)
for the format and [docs/CLI.md](docs/CLI.md) for the verify JSON.

## Limitations

- One series per file. For a multi-column CSV, encode each column separately.
- Values are stored as 32-bit integers or float32. float64 data that float32 cannot
  represent needs `--allow-lossy`.
- The detector flags points that stand out from the local level, such as spikes,
  steps, dropouts and stuck values. It does not see changes in shape or rhythm alone,
  such as a slow drift or a beat that is merely early.

## License

MIT, see [LICENSE](LICENSE). splog bundles zstd (BSD license) and Monocypher 4.0.2
for Ed25519 (CC0-1.0, or BSD-2-Clause as a fallback); their licence texts are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
