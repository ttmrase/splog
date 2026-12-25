# splog file format (versions 4, 5 and 6)

All integers are little-endian. CRCs are CRC32C (Castagnoli). Versions 1–3 remain
readable; version 4 differs from version 3 only in the file header. Version 5 is
version 4 plus extension records (every point's time, an order witness and a seal).
Version 6 adds a SHA-256 hash chain over the blocks, the sealer's identity (an Ed25519
public key) in the file header, seal version 2, an optional Ed25519 signature and a
series number for acquisition-side sealing. Since splog 0.4 the encoder writes version 6
by default; `--version 4` and `--version 5` still write the old formats, byte for byte as
before. Every version can be read. See [Version history](#version-history) at the end.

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

**What a seal does and does not prove** (version 5; for version 6 see the trust boundary below). It shows that the file is self-consistent:
nothing before the seal changed after the seal was written, and the recorded order
statistics match the data. Whoever writes a file can always write a new,
self-consistent file, so a seal alone does not prove that a file was not replaced. To
detect that, keep the file's SHA-256 (printed by `encode --seal` and by `verify`)
somewhere the writer cannot change: a signature, a timestamp service (RFC 3161), a
ticket or a Git commit. Then `splog verify --expect <sha256>` compares. A seal says
nothing about whether the clock that produced the times was right.


## Version 6: hash chain, sealer identity, seal version 2, signature, series number

Version 6 turns the seal into evidence of tampering after acquisition: a program next to
the instrument (the *sealer*) encodes the instrument's output as soon as it arrives,
chains it, names itself with its public key, seals it (and optionally signs it), and
gives each file of a series the next number.

```
file    = file_header_v6  (time_record block)*  [seal_record]  trailer_v6
```

### Trust boundary

What a version 6 file can prove:

- Since it was sealed, the data, the anomaly index and the time information have not
  changed by a single bit.
- How the time order is broken: how many points, and how late (order witness, as in
  version 5).
- Which key sealed it (the sealer identity), and with a signature: that the holder of
  that key sealed it.
- With an external anchor: that a file with this content existed at the time it was
  anchored.

What it cannot prove:

- That the instrument really produced these values (as long as sealing happens outside
  the instrument).
- That the clock was right.
- That no experiment went unsealed. The series number only leaves a gap ("missing
  number") for a sealed file that is not handed in.
- The identity shows who sealed the file; it does not guarantee that the data are right.
  (The wording of the specification: 「識別子は封印者の帰属を示すものであって、データの内容の正しさを保証しない。」)

Distributing, protecting and revoking keys, binding a key to an organisation and keeping
the clock right are the operator's responsibility; splog has no mechanism for them.

### Everyday use stays quiet

The proof is recorded in every file, but it is shown only by `splog verify` (and
`verify --dir`). `encode`, `decode`, `summary` and `zoom` take the same arguments and
print the same things as for older formats; the only addition is the `sealer` field
(identity, fingerprint, signature state) at the end of the summary JSON and in `info`.
Notes such as "unsigned", "self-declared key" or "nonconforming" appear only in
`verify`. The default key is made silently on first use, and its fingerprint is printed
that one time. Nothing needs an account, a network or an outside service.

### Sealer identity

Every conforming version 6 file carries the sealer's Ed25519 public key and its
SHA-256 fingerprint in the file header. A seal without an identity is not a valid
seal. The identity is part of the file header, so it is covered by the hash chain
(H₋₁) and cannot be swapped afterwards without breaking the chain. A signature, when
present, is made with the same key: signing is optional, the identity is not, so even an
unsigned file still says who sealed it.

The purpose is attribution and accountability, not a guarantee that the content is
right. A vendor that builds splog into its own acquisition system as the sealer attaches
that system's public key to every file, and the files keep naming it. A fork that
replaces the key is told apart as a different sealer (the same structure as APK
signing). The link between a key and an organisation starts from what the organisation
declares (as with SSH host keys): publish the fingerprint where readers can find it.

### Third-party verification

The scheme assumes that at least one verifier is independent of whoever submits a file.
If the submitter and the verifier collude and both use forks that drop the rules, a
check between those two will pass. This is a limit of any attestation scheme, not a flaw
of this one. The defence is that anyone can verify again later:

1. The reference verifier (`splog verify`) is free, runs on its own and checks a file
   completely from the file alone, without the sealer's help and without a network.
2. An anchor record (below) is enough to re-check a file later with the reference
   verifier.
3. The reference verifier reads older files and files without an identity, checks
   everything they contain, and always reports them as **nonconforming**; it never
   treats them as conforming without saying so.

### Conformance and the name "splog compatible"

A file conforms when it is version 6 with the hash chain and a sealer identity, and
`splog verify` finds no problem. Versions 1–5 and version 6 files without an identity
are read and checked, and the verdict is `nonconforming`. An implementation may call
itself "splog compatible" only if the files it seals carry a sealer identity and pass
the reference verifier. The code licence (MIT) does not change; this rule is about the
name and about what the reference verifier reports.

### File header (512 bytes)

Bytes 0–255 are the version 4 header with version = 6 (its CRC at 252 still covers
bytes 0–251). Byte 41 = flags: bit0 time records present, bit1 sealed (as in version 5).
Bytes 256–511 are new:

| Offset | Size | Field |
|---:|---:|---|
| 256 | 1 | chain method: 1 = SHA-256 block chain (below) |
| 257 | 1 | signature: 0 = none, 1 = Ed25519 (with the sealer key) |
| 258 | 1 | flags: bit0 series number present |
| 259 | 1 | sealer identity: 1 = Ed25519 public key (0 = absent: nonconforming) |
| 260 | 4 | reserved (0) |
| 264 | 8 | series number (u64, 1 for the first file of a series; 0 without a series) |
| 272 | 32 | sealer public key fingerprint: SHA-256 of the 32 bytes at 368 |
| 304 | 64 | series ID, UTF-8, NUL-terminated (up to 63 bytes; empty without a series) |
| 368 | 32 | sealer public key (Ed25519, RFC 8032) |
| 400 | 108 | reserved (0) |
| 508 | 4 | CRC32C of bytes 256–507 |

A signed file is always sealed and always has an identity. A reader reports a
fingerprint that does not match the public key as a problem.

### Block header (72 bytes)

Bytes 0–59 are the version 3/4 block header. Then:

| Offset | Size | Field |
|---:|---:|---|
| 60 | 8 | link: the first 8 bytes of H of the previous block (of H₋₁ for block 0, see below) |
| 68 | 4 | CRC32C of bytes 0–67 (crcH) |

### Hash chain

```
H₋₁ = SHA-256(file header, 512 bytes)
Hᵢ  = SHA-256(Hᵢ₋₁ ‖ bytes of block i ‖ crcHᵢ)
```

The bytes of block i are its time record (extension header and payload, if the file has
time records), its 72-byte block header and payloads A and B, in file order. crcHᵢ is
the block header's CRC (4 bytes, little-endian). The last H (the chain head) goes into
the trailer and the seal. The seal record and the trailer are not part of any block.

Every block header carries the first 8 bytes of the H of the block before it, so a
reader finds the first block whose bytes no longer match: if the recomputed Hᵢ differs
from the link in block
i+1 (or from the trailer for the last block), block i was changed; if block 0's link
differs from H₋₁, the file header (for example the identity or the series number) was
changed. This detects changed, missing and reordered blocks without a seal, and the
encoder computes it while it writes each block (no second pass, no allocation). A chain
alone does not stop someone from rebuilding the whole chain; the seal, a signature or an
external anchor does.

The link is shortened to 8 bytes to keep the cost at 8 bytes per block: it only says
*where* the bytes changed. Whether anything changed is decided by the full 32-byte chain
head in the trailer and the seal, which every changed bit alters.

### Trailer (56 bytes)

`"SPLE"`, block count (u32), total points (u64), chained CRC of every block header's CRC
(u32), chain head (32 bytes), CRC32C of the first 52 bytes.

### Seal version 2 (type 2, 216-byte payload)

| Offset | Size | Field |
|---:|---:|---|
| 0 | 1 | seal version = 2 |
| 1 | 1 | flags: bit0 time records, bit1 order witness, bit2 signed |
| 2 | 6 | reserved |
| 8 | 64 | order statistics: total points, outliers, jumped ahead, largest lateness, backward steps, largest backward step, smallest time, largest time (as in seal version 1, offsets 8–71) |
| 72 | 32 | chain head |
| 104 | 8 | file length in bytes (the whole file, seal record and trailer included) |
| 112 | 4 | block count |
| 116 | 4 | reserved |
| 120 | 32 | seal hash: SHA-256 of bytes 0–119 |
| 152 | 64 | Ed25519 signature of the 32-byte seal hash with the sealer key (0 if unsigned) |

The chain head covers the file header (so also the identity, the series number and the
settings), every time record and every block; the seal hash covers the chain head, the
order statistics, the file length and the block count. Version 5 files keep seal
version 1 and are read as before.

### Verifying (`splog verify`)

The JSON keeps the version 5 fields and adds: `chain` (`ok`, `broken` with
`first_bad_block` or `file_header_changed`, `incomplete`, or `absent` before version 6),
`sealer` (`identity` present/absent, `public_key`, `public_key_fingerprint`,
`fingerprint_ok`, `signature`), `signature` (`unsigned`, `ok`, `mismatch`, or
`not_checked` when no `--verify-key` was given; `valid_for_embedded_key` tells whether it
matches the key in the file), `seal` (version 2 checks), `conformance`, `unverified`
and, with `--dir`, `series`. The verdict is `failed` (any problem), `nonconforming`
(no problem, but no chain or no identity), `partial` (no problem, but something could
not be checked, such as a signature without `--verify-key`) or `ok`, with exit codes 1,
5, 4 and 0. Only `ok` means that everything the file claims was checked.

### Series number

`splog encode --series ID --state FILE` reads the last number of series ID from the
state file, writes the next one into the header and updates the state file only after
the file was written completely. The state file is text: `splog-series-state 1`,
`series=ID`, `last=N`. `splog verify --dir DIR` reads every splog file in a folder,
groups them by series ID and reports every number from 1 to the highest one that is
missing, every number used twice, and series sealed with more than one key. A missing
number at the end of a series (the newest file removed) cannot be seen from the files
alone; compare the highest number with the state file or with an anchor record. A device
that was off writes no file, so the numbers show nothing; for files with time records
`verify --dir` reports the times without points as `time_gaps`.

### External anchor

`splog anchor FILE` checks the file and prints one JSON line with the file's SHA-256,
the seal hash, the chain head, the series and the sealer fingerprint. Keep it where the
writer cannot change it: an RFC 3161 timestamp authority, OpenTimestamps, an
institutional repository, or a paper lab notebook. splog has no anchoring service of its
own. `splog verify --expect SHA256` or `--anchor RECORD` compares a file with it later;
a file rebuilt and sealed again is self-consistent but fails this comparison.

With a Git repository, the dates that `git log` shows are set by the machine that made the
commit; they are not the time of arrival. That a line cannot be removed later comes from
the repository's rules (no force push, no deletion). For the time of arrival, use what the
receiving side recorded itself (for example the time it fetched the line) or a timestamp
authority.

### Keys

Key files are text: a first line `splog-ed25519-secret-key 1` or
`splog-ed25519-public-key 1`, then 64 hex digits (the 32-byte Ed25519 seed or public
key). Ed25519 is Monocypher's (RFC 8032, SHA-512).

- `splog keygen NAME` writes NAME.key (secret) and NAME.pub. It never overwrites a file
  and never prints the secret.
- `splog encode --key NAME.key` seals with that key; `--sign` also signs with it.
- Without `--key`, the encoder uses the default sealer key: `$SPLOG_KEY` if set, else
  `%APPDATA%\splog\sealer.key` on Windows and `$XDG_CONFIG_HOME/splog/sealer.key` or
  `~/.config/splog/sealer.key` elsewhere. On first use it creates the key (and
  sealer.pub next to it) and prints the fingerprint once, like an SSH host key.
- The secret key is created with permission 0600 (owner only) on Linux and macOS, in a
  folder created with 0700. On Windows it gets the permissions of its folder (the
  per-user `%APPDATA%` is readable only by that user by default). Back it up; anyone who
  holds it can seal and sign as you.
- **For instruments, prepare the key explicitly**: create it with `splog keygen` on the
  acquisition PC, keep the .key file in a folder only the sealer's account can read,
  publish the fingerprint (lab wiki, SOP, instrument log book), and run the sealer with
  `--key`. On shared machines and in containers the default key can be shared by
  several people or vanish with the container, so it is meant for personal use and for
  trying splog out.

## Version history

| Version | splog | Changes |
|---:|---|---|
| 1 | 0.1 (development) | blocks without checksums |
| 2 | 0.1 (development) | CRC32C for headers and payloads, trailer |
| 3 | 0.1 (development) | encoder settings in the file header, block statistics |
| 4 | 0.1.0 | series information (types, decimals, time axis, unit, name) |
| 5 | 0.3.1 | time records, order witness, seal version 1 (`--keep-time`, `--seal`) |
| 6 | 0.5.0 | default format. SHA-256 block chain with 8-byte per-block links; 512-byte header with the sealer identity (Ed25519 public key + fingerprint), series number; 72-byte block header; 56-byte trailer; seal version 2; Ed25519 signature with the sealer key |

This page is the specification. A change to the format changes this page and the
version number first; the implementation follows.
