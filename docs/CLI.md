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
| `--allow-lossy`, `--allow-missing` | accept value changes / store missing values as NaN (float32; missing points go to stream B, never to the mainline) |
| `--start ISO8601`, `--period 300s\|5min\|1h\|2.5ms\|360Hz` | time axis |
| `--unit U`, `--name N` | metadata (23 / 63 bytes max) |
| `--k K`, `--adaptive`, `--level L`, `--version 1..4`, `--quiet` | detector, zstd level, format version |
| `--detector 1\|2` | detector rules (2 = default since v0.2; 1 = the v0.1 rules, for comparison only; see FORMAT.md) |
| `--keep-time` | format v5: store every point's time exactly, with the order witness (needs a CSV time column) |
| `--seal` | format v5: also write a seal (SHA-256 of the file and the order statistics) and print the file's SHA-256; works without a time column too (seal only) |

If the first data rows have missing values, columns that are empty there are checked
further down to find the value column.

## summary

```
splog summary <file> [--top-events N] [--top-blocks N] [--max-steps N] [--max-notable N]
                     [--all-blocks] [--all-events] [--merge-gap n] [--no-verify-a]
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
and `sealed`.

## verify

```
splog verify <file> [--expect SHA256] [--tolerance 500ms] [--list N]
```

Reads every block (all CRCs), every time record and the seal, and prints JSON:

| Field | Meaning |
|---|---|
| `status` | `ok`, `truncated` or `corrupt` |
| `file_sha256` | SHA-256 of the whole file |
| `expect.match` | with `--expect`: whether `file_sha256` equals the value kept elsewhere |
| `sealed`, `seal.content_sha256_ok`, `seal.stats_match` | the seal's SHA-256 matches the bytes before it; the order statistics in the seal match the data |
| `time_stream.complete` | every block has its time record, in order |
| `order.outliers`, `jumped_ahead`, `late`, `max_lateness_s` | the order witness (see FORMAT.md) |
| `order.backward_steps`, `max_backward_s` | how often and how far the time went back from one point to the next |
| `order.witness_ok` | with the listed outliers removed, the times never decrease |
| `order.outliers_beyond_tolerance` | with `--tolerance`: outliers that jumped ahead or are late by more than the tolerance |
| `order.listed` | the first N outliers (`--list`, default 20): index, time, kind, lateness_s |
| `problems`, `verdict` | every failed check; `ok` or `failed` |

Exit code 0 when the verdict is ok, 1 when it failed, 2 for usage or I/O errors.
Without `--expect`, `ok` means the file is self-consistent, not that it was never
replaced (see "What a seal does and does not prove" in FORMAT.md).

In `summary`, format v5 files with time records also get an `order` section (outlier
counts, the first 5 outliers) and `series.time_axis.exact_times: true`; every `*_time`
is then the stored time of that index.
