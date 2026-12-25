# splog command line and JSON output (schema_version 1)

## Conventions

- Every JSON document has `"schema_version": 1` and `"command"`.
- Positions are 0-based indices. Ranges are half-open `[start, end)`.
- Values are real values. For a file stored as an integer times 10^scale_exp, the
  output already shows the scaled, exact decimal. A float32 value appears as
  `{"value": number | "NaN" | "Inf" | "-Inf", "bits": "0x…"}`; `bits` is
  authoritative. The number is the shortest decimal that reads back to the same
  float32 (`0.01`, not `0.00999999978`), the same form `decode` writes.
- `status` is `"ok"`, `"truncated"` or `"corrupt"`. `valid_samples` counts the points
  that were read correctly. `corrupt_blocks` is a list of
  `{block, start, end, reason}`. An `end` of null means nothing after `start` could
  be read.
- "Anomalies" always means `detected_anomalies`: the points the detector put in
  stream B under the settings in `detector`. A count of 0 does not prove there are no
  anomalies.
- When the file has a time axis, splog adds a `*_time` field (ISO 8601) next to
  positions and a `duration_s` field next to lengths.

Exit codes: 0 ok, 1 file truncated or corrupt (output is still written), 2 usage or
I/O error, 3 for `compare --strict` when the configs differ, or `encode` refusing a
lossy conversion.

Messages on stderr (and the `encode` report) are English by default and Japanese
with `SPLOG_LANG=ja` or a Japanese locale; `SPLOG_LANG=en` forces English. JSON
output never depends on the language.

## encode

```
splog encode <in|-> <out|-> [options]
```

| Option | Meaning |
|---|---|
| `--format raw\|csv` | default: csv for .csv/.tsv/.txt, raw otherwise |
| `--type i32\|f32\|i16\|u16\|f64` | raw input type (little-endian) |
| `--column NAME\|N`, `--time-column NAME\|N` | CSV columns (N is 1-based) |
| `--time-unit s\|ms\|us\|ns`, `--no-time` | numeric (Unix) time column unit; disable time-column detection |
| `--delimiter ,\|tab\|;`, `--header`, `--no-header` | override CSV detection |
| `--decimal auto\|float` | auto: store decimals exactly as scaled int32 when they fit |
| `--allow-lossy`, `--allow-missing` | accept value changes / store missing values as NaN (float32; missing points go to stream B, never to the mainline). A file in which every value is missing (an instrument that stopped) is encoded too: with `--allow-missing` when it has a single value column besides the time column, otherwise name the column with `--column` |
| `--start ISO8601`, `--period 300s\|5min\|1h\|2.5ms\|360Hz` | time axis |
| `--unit U`, `--name N` | metadata (23 / 63 bytes max) |
| `--k K`, `--adaptive`, `--level L`, `--quiet` | detector, zstd level |
| `--version 1..6` | format version; default 6 (always chained, with the sealer identity). `--version 4` writes the old format without chain or identity; `--version 5` the old v5 format (with `--keep-time`/`--seal`) |
| `--detector 1\|2` | detector rules (2 = default since v0.2; 1 = the v0.1 rules, for comparison only; see FORMAT.md) |
| `--keep-time` | store every point's time exactly, with the order witness (needs a CSV time column) |
| `--seal` | also write a seal (version 2: chain head, order statistics, file length, block count) and print the file's SHA-256 |
| `--key FILE` | the sealer key (made by `splog keygen`). Without it the default sealer key is used, created on first use (see Keys in FORMAT.md) |
| `--sign` | also sign the seal with Ed25519 using the sealer key (implies `--seal`) |
| `--series ID --state FILE` | write the next number of series ID (63 bytes max) into the header; the state file keeps the last number and is updated only after the file was written |

The report is the same as for the old formats: the chain and the key are not mentioned.
The only exception is the first encode without `--key`, which creates the default key
and prints its fingerprint once on stderr. With `--seal`/`--sign` the report gives the
file's SHA-256, and with `--series` the series number.

If the first data rows have missing values, columns that are empty there are checked
further down to find the value column.

## summary

```
splog summary <file> [--top-events N] [--top-blocks N] [--max-steps N] [--max-notable N]
                     [--all-blocks] [--all-events] [--merge-gap n] [--no-verify-a]
                     [--baseline normal.splog] [--plateaus] [--drift]
```

Main fields:

- `series`: `source_type`, `stored_as`, `scale_exp`, `lossless`, and for lossy files
  `lossy_count` and `max_abs_error`. Also `name`, `unit`, and `time_axis`. The time
  axis holds `start`, `period_s`, `end`, `total_duration_s`, `irregular_intervals`,
  and `time_jumps` as a list of `{index, time, jump_s}`.
- Health: `status`, `valid_samples`, `expected_samples`, `a_crc_verified`,
  `corrupt_blocks`.
- `detector`: `k`, `adaptive`, `sigma0_raw`, `sigma0_approx` (in value units), `M`,
  `L`, `step_rule`, `rules` (detector rules, 1 or 2). With `--adaptive`, `adaptive_note`
  explains its sensitivity: the adaptive threshold follows the recent residual of the
  extrapolation, which on steady noise is about 1.7 times the fixed threshold for the
  same k. It suits signals whose noise level changes (spectra, day and night), but on a
  flat series it misses small single-point spikes that the fixed threshold catches
  (`--adaptive --k 5` is about as sensitive as the default on steady noise). When no
  oscillation is found, the note suggests encoding without `--adaptive`.
- `global`: mainline min, max and mean. Also the exact positions
  (`mainline_min_index`, `mainline_max_index`) and the run of identical values around
  them (`mainline_min_run`, `mainline_max_run`). `sustained_level`: the mainline
  median per window of W points (W = points / 256, clamped to 16..4096), its typical
  value, and the `lowest` / `highest` window with its `extent` (neighbouring windows
  past halfway from typical to the extreme). Slow drifts that the spike / step detector
  does not flag show up here. It always exists, so it is a place to look, not a finding.
  `trends` (v0.3): where the mainline rose or fell consistently, spikes ignored. The
  mainline medians of the same windows are scanned with a ZigZag (reversal = 20% of the
  visible spread, or 10x the noise of a window median if larger); in each swing the part
  that kept moving is kept, skipping up to 3 windows that make no progress, and pinned to
  points where a running median passes 5% and 95% of the change. `segments` (largest 12 by
  change, in index order): `{direction, abrupt, start, end, length, start_time, end_time,
  duration_s, level_before, level_after, spikes, missing}`; `abrupt` = done within one
  window, `level_before` / `level_after` = medians just outside the segment, `spikes` =
  anomaly clusters inside it. `omitted` counts smaller swings left out. A regular
  up-and-down (for example a daily cycle) is reported once as `oscillation`
  `{start, end, period_points, period_s, cycles, amplitude}` and removed before the
  segments are searched. `no_trend: true` when the medians vary less than 10x their noise.
  `baseline` (only with `--baseline`; the rest of the output does not change): compares
  the same window medians with a log of normal operation. The baseline file is cut into
  windows of the same W; its range `[low, high]` is the window medians with the lowest and
  highest 1% set aside, widened by `margin` = the largest of 0.1 x (high - low), 4 x the
  noise of a window median (measured inside the baseline windows, so a slope or a daily
  cycle does not widen it) and one step of the stored resolution for int32 baselines.
  `intervals` (largest 12 by `beyond_range`, in index order): runs of adjacent windows
  past `high + margin` (`side: above`) or below `low - margin` (`below`), with `start`,
  `end`, `length`, times, `peak_median` and `beyond_range` (distance of the peak from the
  range). Also `windows_compared`, `windows_outside`, `intervals_total`. `state` is `ok`,
  `cannot_open`, `unreadable`, `baseline_too_short` (fewer than 8 windows) or
  `target_too_short`. Values are compared in real units, so the two files may differ in
  type or scale. It tells that the level left the normal range, not why; a change that
  stays inside the range (for example a shift during the low part of a daily cycle) is not
  reported. Costs one sequential read of the baseline (about 0.2 s for 10M points).
  `plateaus` (only with `--plateaus`; the rest of the output does not change): short level
  shifts that return, about 4 to 40 points, which the spike detector (at most 3 points) and
  the step detector miss. Mainline values only. For windows of w = 4, 8, 16, 32 points
  (every max(1, w/4) points) the window is compared with the medians of the K points before
  and after it (K = max(16, 2w)); both sides must agree, so a step is not a plateau, and at
  least 4 points and a majority of the window must have moved. `score` = the smaller of the
  two shifts / the noise of window medians at that scale (`scales[].noise`); windows above
  `threshold` (5) merge into `intervals` (largest 12 by score, in index order) with
  `direction`, `start`, `end`, `length`, times, `level` (window median) and `level_around`.
  `intervals_total` counts all. On server-type metrics it can report dozens of intervals per
  file; the shown 12 are the strongest. Costs about 5 s for 10M points (4 threads) and 8 bytes
  of memory per point.
  `drift` (only with `--drift`; the rest of the output does not change): slow drifts (a
  leak, wear) out of the normal range, flagged near where they start. Windows of
  Wd = max(16, W / 4) points; the first 20% of the windows (at least 16) are the reference:
  range `[low, high]` = their medians with the lowest and highest 1% set aside, `margin` =
  0.1 x (high - low). Two CUSUMs add up how far window medians go past `high + margin` or
  below `low - margin`, in units of `noise` (the noise of a window median, at least one int32
  step and the smallest gap between distinct reference medians). `intervals` (largest 12 by
  `peak`, in index order): `{direction, start, alarm, end, length, times, level_change,
  peak}`; `start` = where the sum left 0, `alarm` = where it passed `threshold` (5), `end` =
  where it came back to 0 (or the end of the file), `level_change` = median of the window
  medians in the second half of the interval - `reference_level`. `state` is `ok` or
  `too_short`. The reference must cover the normal variation: on a daily cycle a drift
  leaves the range near each peak, so it shows as one interval per day, and a file that
  starts at night flags the first afternoon. A drift that stays inside the range is not
  reported. Costs one more sequential read (about 0.2 s for 10M points).
- `missing`: missing values (NaN). `count`, `runs`, and `missing_runs` (longest 20,
  in index order): `{start, end, length, start_time, duration_s, before, after,
  change}`. `before` / `after` are the mainline medians of up to 64 points just
  before / after the run, `change = after - before`. Missing points are not
  anomalies: they are left out of `detected_anomalies` (except `nonfinite`, which
  counts every NaN/Inf in stream B).
- `detected_anomalies`:
  - `count`, `rate` (per non-missing point), `max_run`, `events`.
  - `abs_diff_from_block_mean` quantiles and `amplitude_sigma_hist`.
  - `anomaly_rate_by_decile`, and the same rate with stuck values excluded. Counted at
    the real positions; a tenth that is entirely missing is null.
  - `anomaly_share_by_decile`.
  - `stuck_value_candidates`, with the first and last index.
  - `top_events`, each with start, duration, peak index, peak value and difference
    from the block mean.
- `step_candidates`: index, jump, `level_before` / `level_after` (mainline medians of
  the 64 points before the step and from it), `level_shift = level_after -
  level_before`, and `persistent` (|level_shift| >= |jump| / 2, same sign). Works in a
  file of a single block.
- `notable_blocks`: blocks that stand out by anomaly count, mean or range. Each lists
  its reasons and the positions of its min and max.

## compare

```
splog compare <a> <b> [--strict] [--merge-gap n]
```

The output has:

- `series` and health for both files.
- `config_diff`: the detector settings, stored type and scale that differ.
- `detected_anomalies`: counts, delta, rates and quantiles.
- `stuck_values` and `delta_breakdown` (stuck values versus the rest).
- `position_bias`: rates and shares by decile.
- `changed_ranges`: 8-block windows where the counts differ significantly.
- Mainline statistics and step counts.

## zoom

```
splog zoom <file> (--start i --count n | --center i --window w) [--json | --csv]
```

The output contains rows `[index, value, is_anomaly]`. Float files add a `bits`
column. Missing points (value `NaN`) are not anomalies and have `is_anomaly` 0
(since v0.4; as in `summary`). With a time axis, the output adds `start_time`, `period_s` and `time_rule`,
and `time_jump_in_range` when a recorded jump falls inside the range. Corrupt blocks
inside the range are listed, and their rows are omitted. For files that store every
point's time (format v5), the JSON has `row_times` (the exact time of each row, in the
order of `rows`) and the CSV has a `time` column.

## decode

```
splog decode <file> [--start i --count n] [--format csv|raw|raw-src] [--out path]
```

- `csv`: `index,value`, or `index,time,value` when the file has both a start time and
  a period. For format v5 files with time records, the time column is the stored time
  of every point (exact, as many fraction digits as needed). Values match the source text: decimals keep their digits, and floats use
  the shortest form that round-trips.
- `raw`: the stored 4-byte values.
- `raw-src`: the original binary type. i16, u16 and f64 inputs come back
  byte-identical. A text source has no binary original, so `raw-src` refuses it.
- In CSV, corrupt blocks are skipped and reported on stderr. Raw output stops at the
  first corrupt block.

## info

```
splog info <file>
```

Reads only the file header and prints its settings and series metadata. It does not
verify the data; use `summary` or `verify` for that. Format v5 files add `time_stream`
and `sealed`. Every file gets `sealer` (`identity` present/absent, `public_key`,
`public_key_fingerprint`, `signature` unsigned/not_checked); format v6 files also give
`chain`, `signed`, `series_id` and `series_number`. `summary` ends with the same
`sealer` object (without `public_key`). Neither checks or judges anything; that is
`verify`'s job.

## verify

```
splog verify <file> [--expect SHA256] [--anchor RECORD] [--verify-key KEY.pub] [--tolerance 500ms] [--list N]
splog verify --dir <folder> [--anchor RECORD] [--verify-key KEY.pub] [--tolerance 500ms] [--list N]
```

Reads every block (all CRCs), the hash chain, every time record, the seal and the
signature, and prints JSON. It needs only the file (and the optional key or anchor
record): no network, no help from the sealer.

| Field | Meaning |
|---|---|
| `status` | `ok`, `truncated` or `corrupt` |
| `file_sha256` | SHA-256 of the whole file |
| `chain` | `present`, `status` (`ok`, `broken`, `incomplete`, `absent`), `first_bad_block` (or `file_header_changed`), `blocks_checked`, `head` |
| `series_id`, `series_number` | format v6 files written with `--series` |
| `sealed`, `seal` | seal version 1 (`content_sha256_ok`) or 2 (`seal_sha256_ok`, `chain_head_ok`, `file_length_ok`, `block_count_ok`, `flags_ok`); `stats_match`: the order statistics in the seal match the data |
| `sealer` | `identity` (present/absent), `algorithm`, `public_key`, `public_key_fingerprint`, `fingerprint_ok`, `matches_verify_key` (with `--verify-key`), `signature`, `note` |
| `signature` | `status`: `unsigned`, `ok`, `mismatch`, or `not_checked` (signed, but no `--verify-key`); `valid_for_embedded_key`: the signature matches the key in the file |
| `expect.match`, `anchor` | with `--expect` / `--anchor`: whether the file matches the value or record kept elsewhere; see "Anchor records" below |
| `time_gaps` | only when there is one: times without points inside the file (a step of more than 1.5 periods), `count`, `total_missing_s`, `longest_missing_s` and the first N as `listed` (`from`, `to`, `missing_s`). Information only: the verdict does not depend on it |
| `time_stream.complete` | every block has its time record, in order |
| `order.outliers`, `jumped_ahead`, `late`, `max_lateness_s` | the order witness (see FORMAT.md) |
| `order.backward_steps`, `max_backward_s` | how often and how far the time went back from one point to the next |
| `order.witness_ok` | with the listed outliers removed, the times never decrease |
| `order.outliers_beyond_tolerance` | with `--tolerance`: outliers that jumped ahead or are late by more than the tolerance |
| `order.listed` | the first N outliers (`--list`, default 20): index, time, kind, lateness_s |
| `problems` | every failed check |
| `unverified` | everything that could not be checked (a signature without `--verify-key`, a file with no anchor record) |
| `conformance` | `conforming`, `nonconformities` (no chain, no sealer identity) |
| `verdict` | `failed`, `nonconforming`, `partial` or `ok` (in that order of precedence) |

| Exit code | Verdict |
|---:|---|
| 0 | `ok`: everything the file claims was checked and holds |
| 1 | `failed`: at least one check failed |
| 4 | `partial`: nothing failed, but something could not be checked |
| 5 | `nonconforming`: readable and checked, but no chain or no sealer identity (versions 1–5) |
| 2 | usage or I/O error |

Without `--expect` or `--anchor`, `ok` means the file is self-consistent, not that it
was never replaced (see "Trust boundary" in FORMAT.md).

`--dir` checks every splog file in the folder (not subfolders) and adds `series`:
for each series ID the numbers found, `missing` numbers, `duplicates`, the sealer
fingerprints and `time_gaps`. The verdict is the worst of the files, and `failed` if a
number is missing.

**A device that was off.** A logger that is switched off writes nothing, so there are no
missing values and no missing series number, and every file is `ok`. `series[].time_gaps`
shows it for files with time records (`--keep-time`): it adds the gaps inside the files to
the gaps between one file and the next, and lists `from`, `to`, `missing_s`,
`last_file_before` and `first_file_after`. `missing_s` is the step minus one period. It is
information, not a failure: splog cannot tell a power cut from a pause that was intended.

**Anchor records.** `--anchor` takes one record, a file with any number of records, or a
folder (every `*.jsonl` directly in it). The record for a file is the one with the same
`file_sha256`, else the last one with the same series ID and number, else the last one
with the same file name; a single record is used as it is, unless it belongs to another
file of a numbered series. `anchor.matched_by` says which rule applied.

| `anchor` | Verdict | Meaning |
|---|---|---|
| `record_found: true`, `file_sha256_match: true` | not affected | the file is the one that was anchored |
| `record_found: true`, `file_sha256_match: false` | `failed` | a record for this file exists and the file differs from it |
| `record_found: false`, `file_sha256_match: null` | `partial` | no record for this file, nothing to compare with: look for the right record file; do not treat the file as confirmed |

## anchor

```
splog anchor <file>
```

Checks the file and prints one JSON line: `file_sha256`, `bytes`, `format_version`,
`points`, `seal_sha256`, `chain_head`, `series_id`, `series_number`,
`sealer_fingerprint`, `conforming`. Keep the line somewhere the writer cannot change
(a timestamp authority, a repository, a lab notebook); `verify --anchor` takes a file
with such lines, or a folder of `*.jsonl` files (see "Anchor records" above).

## keygen

```
splog keygen <name>
```

Writes `<name>.key` (secret, permission 0600) and `<name>.pub` and prints the
fingerprint. Never overwrites a file and never prints the secret.

In `summary`, format v5 files with time records also get an `order` section (outlier
counts, the first 5 outliers) and `series.time_axis.exact_times: true`; every `*_time`
is then the stored time of that index.
