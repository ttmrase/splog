# splog file format (version 4, and version 5)

All integers are little-endian. CRCs are CRC32C (Castagnoli). Versions 1–3 remain
readable; version 4 differs from version 3 only in the file header. Version 5 is
version 4 plus extension records (every point's time, an order witness and a seal);
the encoder writes it only with `--keep-time` or `--seal`. See the end of this page.

```
file    = file_header  block*  trailer
block   = block_header  payload_A  payload_B
```

## File header (256 bytes)

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | magic `"SPLG"` (0x474C5053) |
| 4 | 1 | version = 4 |
| 5 | 1 | stored type: 1 = int32, 2 = float32 |
| 6 | 1 | flags: bit0 adaptive detector, bit1 separation on, bit2 σ0 given by the user |
| 7 | 1 | M (maximum spike length) |
| 8 | 4 | points per block (4096) |
| 12 | 1 | L (points needed to confirm a return or a step) |
| 13 | 1 | mainline history length |
| 14 | 1 | warm-up points for estimating σ0 |
| 15 | 1 | zstd level (int8) |
| 16 | 8 | k (float64, threshold in units of σ) |
| 24 | 8 | σ0 actually used (float64; in value units for float32 with rules 2, else in the order-preserving integer domain) |
| 32 | 8 | step rule (float64) |
| 40 | 1 | detector rules: 0 = v0.1 rules (written before v0.2), 2 = v0.2 rules (see below) |
| 41 | 7 | reserved (0) |
| 48 | 8 | period in seconds (float64) |
| 56 | 8 | start time, Unix ns, UTC (int64) |
| 64 | 1 | source type: 0 unknown, 1 i32, 2 f32, 3 i16, 4 u16, 5 f64, 6 text |
| 65 | 1 | scale_exp (int8): value = stored integer × 10^scale_exp |
| 66 | 1 | flags: bit0 lossy, bit1 has start, bit2 has period, bit3 time zone not given |
| 67 | 1 | number of time jumps recorded (0–4) |
| 68 | 4 | lossy_count (points whose stored value differs from the source) |
| 72 | 4 | irregular_count (intervals off the period by more than 1%) |
| 76 | 2 | display time-zone offset in minutes (int16) |
| 78 | 2 | reserved |
| 80 | 8 | max absolute error of lossy points (float64) |
| 88 | 24 | unit, UTF-8, NUL-terminated |
| 112 | 64 | series name, UTF-8, NUL-terminated |
| 176 | 8 | first index whose time is approximate (0 = none) |
| 184 | 64 | 4 × {index u64, real time Unix ns int64} for time jumps |
| 248 | 4 | reserved |
| 252 | 4 | CRC32C of bytes 0–251 |

Time of point i: start the count from the last recorded time jump at or before i
(or from the start time, if there is none). Then add `(i − that index) × period`.

## Block header (64 bytes)

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | n, points in the block (1–4096; only the last block may be shorter) |
| 4 | 4 | nB, points in stream B |
| 8 | 4 | length of payload A in bytes |
| 12 | 4 | length of payload B in bytes |
| 16 | 4 | flags: bit0 A stored uncompressed, bit1 B stored uncompressed |
| 20 | 4 | CRC32C of payload A |
| 24 | 4 | CRC32C of payload B |
| 28 | 4 | block sequence number |
| 32 | 4 | mainline minimum (raw 4 bytes) |
| 36 | 4 | mainline maximum (raw 4 bytes) |
| 40 | 8 | mainline mean (float64; NaN if the mainline is empty) |
| 48 | 2 | number of significant steps |
| 50 | 2 | position of the largest step in the block (0xFFFF = none) |
| 52 | 4 | size of that step (float32) |
| 56 | 4 | reserved |
| 60 | 4 | CRC32C of bytes 0–59 |

## Payloads

Each value goes through an order-preserving map to uint32. For int32 this is
`x ^ 0x80000000`. For float32 it is `x < 0 ? ~x : x | 0x80000000` on the bits.

- **A (mainline):** for each mainline point, the difference from the previous
  mainline point in the block, modulo 2^32. The first point's difference is taken
  from 0. Each difference is zigzag-coded. The array is byte-shuffled (all byte 0s,
  then all byte 1s, and so on) and then zstd-compressed.
- **B (anomaly index):** a varint gap (points since the previous B point in the block,
  minus 1) for each B point. Then the raw 4-byte values, byte-shuffled. The whole
  payload is zstd-compressed.

A payload is stored uncompressed when compression would not make it smaller. The
decoder merges A and B by position. It never re-runs the detector, so files written
under either detector rule decode the same way.

### Detector rules

- **Rules 2 (v0.2 and later, default):** float32 values are compared as numbers
  (σ0 is in value units; its lower bound is the decimal resolution for decimal text,
  else estimated from the leading points). NaN and ±Inf always go to B and do not
  enter the mainline history; the mainline restarts at the next finite point.
  Since v0.4, σ0 is estimated from the first 64 *finite* points (missing values before
  or between them do not count), so a log that starts with missing values gets the same
  σ0 and decisions as the same log without them. Files without missing values among
  their first points are written exactly as before.
- **Rules 0/1 (v0.1):** float32 values were compared through the order-preserving
  map, which is not linear: near zero, tiny changes looked huge. NaN could enter the
  mainline. `splog encode --detector 1` still writes this for comparison.

For int32 both rules make exactly the same decisions.

## Trailer (24 bytes)

`"SPLE"` (0x454C5053), block count (u32), total points (u64), chained CRC of every
block header's CRC (u32), CRC32C of the first 20 bytes. A file without a valid
trailer is reported as truncated. Every complete block before that point can still
be read.

## Version 5: time records, order witness and seal

Written by `splog encode --keep-time` (time records) or `--seal` (seal, plus time
records when there is a time column). The file header is the version 4 header with
version = 5 and byte 41 = flags: bit0 time records present, bit1 sealed. Blocks are
unchanged. Extension records go between blocks:

```
file    = file_header  (time_record block)*  [seal_record]  trailer
```

Readers older than version 5 refuse the file (unknown version). A version 5 reader
checks every record's CRCs, also when it does not need its contents.

### Extension record header (32 bytes)

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | magic `"SPLX"` (0x584C5053) |
| 4 | 1 | type: 1 = time record, 2 = seal |
| 5 | 1 | flags: bit0 payload stored uncompressed |
| 6 | 2 | reserved (0) |
| 8 | 4 | block number (time record) or block count (seal) |
| 12 | 4 | n, points in the block (time record; 0 for the seal) |
| 16 | 4 | n_out, order outliers in the block (time record; 0 for the seal) |
| 20 | 4 | payload length |
| 24 | 4 | CRC32C of the payload |
| 28 | 4 | CRC32C of bytes 0–27 |

### Time record (type 1)

Comes right before the block it describes. The payload (zstd-compressed unless
flag bit0) is:

- varint n_out, then n_out varint gaps: the in-block positions of the order
  outliers (gap = position − previous position − 1, previous = −1);
- n zigzag varints: the second difference of the times (Unix ns, int64, arithmetic
  modulo 2^64; the first value is t₀ itself, the second t₁ − t₀).

A regular log (every interval equal) gives a payload of a few dozen bytes per block.

**Order witness.** The outliers of all blocks form a set R such that the times of
all other points never decrease. Checking it takes one pass (n − |R| − 1
comparisons). The encoder picks a smallest such R (a longest non-decreasing
subsequence). An outlier is *late* if its time is below the largest time of the kept
points before it (lateness = that difference), otherwise it *jumped ahead* (for
example a clock glitch into the future). A verifier can only confirm "at most |R|
points are out of order", not that |R| is the smallest possible.

### Seal (type 2, 104-byte payload)

Comes just before the trailer.

| Offset | Size | Field |
|---:|---:|---|
| 0 | 1 | seal version = 1 |
| 1 | 1 | flags: bit0 time records, bit1 order witness |
| 2 | 6 | reserved |
| 8 | 8 | total points |
| 16 | 8 | number of order outliers |
| 24 | 8 | outliers that jumped ahead |
| 32 | 8 | largest lateness of the late outliers (ns) |
| 40 | 8 | backward steps (t_i < t_(i−1)) |
| 48 | 8 | largest backward step (ns) |
| 56 | 8 | smallest time (ns) |
| 64 | 8 | largest time (ns) |
| 72 | 32 | SHA-256 of every file byte before the seal record |

**What a seal does and does not prove.** It shows that the file is self-consistent:
nothing before the seal changed after the seal was written, and the recorded order
statistics match the data. Whoever writes a file can always write a new,
self-consistent file, so a seal alone does not prove that a file was not replaced. To
detect that, keep the file's SHA-256 (printed by `encode --seal` and by `verify`)
somewhere the writer cannot change: a signature, a timestamp service (RFC 3161), a
ticket or a Git commit. Then `splog verify --expect <sha256>` compares. A seal says
nothing about whether the clock that produced the times was right.
