// splog.hpp - lossless log with a built-in anomaly index (C++17 single header, zero allocation)
//
// Input:  a time series of int32_t or float (IEEE 754 binary32).
// Output: one byte sequence made of blocks (4,096 points by default), each holding
//           Stream A (mainline: first difference, zigzag -> byte shuffle -> zstd)
//           Stream B (anomaly index: in-block gaps as varint + raw 4-byte values (shuffled) -> zstd)
//         Each block header stores the lengths of A and B, so B can be read without
//         decompressing A at all.
//
// Losslessness: values are mapped to uint32 by an order-preserving map (float: flip by sign,
//         int32: offset binary), and residuals are differences mod 2^32. Floating-point math is used
//         only to decide which points go to B; the decoder uses only the positions in B, so
//         decoding is always bit-exact (including NaN, +-0, +-Inf and subnormals). Old logs stay
//         readable even if the detector changes in the future.
//
// Zero allocation: Encoder / Decoder hold only fixed-size arrays, and the zstd contexts live in a
//         caller-supplied workspace via ZSTD_initStaticCCtx / ZSTD_initStaticDCtx.
//         No heap allocation from init on (init included).
//
// Depends on: zstd (uses the ZSTD_STATIC_LINKING_ONLY API).
//
// (日本語)
// splog.hpp — 異常索引付き・完全可逆ログ（C++17 単一ヘッダ、ゼロアロケーション）
//
// 入力: int32_t または float（IEEE754 binary32）の時系列。
// 出力: ブロック（既定 4,096 点）ごとに
//         Stream A（本線: 1次差分 zigzag → バイトシャッフル → zstd）
//         Stream B（異常索引: ブロック内間隔 varint ＋ 生の 4 バイト値（シャッフル） → zstd）
//       をまとめた単一のバイト列。各ブロックのヘッダに A/B の長さがあるので、
//       A を一切展開せずに B だけを読める。
//
// 可逆性: 値は順序保存の整数写像（float は符号で反転、int32 はオフセットバイナリ）で
//         uint32 にし、残差は mod 2^32 の差。浮動小数演算は「どの点を B に送るか」の判定
//         にしか使わず、デコーダは B の位置だけを使うので、復元は常にビット単位で厳密
//         （NaN・±0・±Inf・非正規化数も含む）。判定ロジックを将来変えても過去ログは読める。
//
// ゼロアロケーション: Encoder / Decoder はすべて固定長配列を内蔵し、zstd のコンテキストは
//         呼び出し側が渡す作業領域に ZSTD_initStaticCCtx / ZSTD_initStaticDCtx で置く。
//         init 以降（init を含む）ヒープ確保は 0 回。
//
// 依存: zstd（ZSTD_STATIC_LINKING_ONLY の API を使用）。
#pragma once
#ifndef ZSTD_STATIC_LINKING_ONLY
#define ZSTD_STATIC_LINKING_ONLY
#endif
#include <zstd.h>

#include "splog_sha256.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>

namespace splog {

enum class DType : uint8_t { I32 = 1, F32 = 2 };

constexpr uint32_t kBlock = 4096;          // maximum points per block
constexpr int kHist = 4;                   // mainline history
constexpr int kM = 3;                      // maximum spike length
constexpr int kL = 3;                      // points needed to confirm a return
constexpr int kWarm = 64;                  // leading points used to estimate sigma0
constexpr int kRing = 8;                   // look-ahead ring (at least M+L=6 points, power of two)
constexpr uint32_t kFileHeader = 16;
constexpr uint32_t kBlockHeaderV1 = 20;    // version 1 (no checksums)
constexpr uint32_t kBlockHeaderV2 = 32;    // version 2: + crcA, crcB, crcH
constexpr uint32_t kBlockHeaderV3 = 64;    // version 3: + block number, mainline min/max/mean, step info
constexpr uint32_t kFileHeaderV3 = 48;     // version 3: + encoder settings (k, adaptive, sigma0, M, L, ...)
constexpr uint32_t kFileHeaderV4 = 256;    // version 4: + series info (source type, decimal digits, start time, period, unit, name)
constexpr double kStepRule = 2.0;          // significant step = the new level holds for L points and the jump is >= kStepRule * delta
constexpr uint32_t kTrailer = 24;          // version 2 trailer: magic, block count, total points, chained CRC, own CRC
constexpr uint32_t kTrailerMagic = 0x454C5053u;   // "SPLE" (cannot collide with a block's n <= 4096)
constexpr uint32_t kMagic = 0x474C5053u;   // "SPLG"
constexpr uint8_t kVersion = 4;           // version written by default (1-3 can also be read and written)
constexpr uint8_t kVersionMax = 6;        // version 5 = version 4 + extension records (time stream, order witness, seal)
                                          // version 6 = version 5 + SHA-256 block chain, seal version 2, signature, series number
constexpr uint32_t kFileHeaderV6 = 512;    // version 6: version 4 header (256 B) + chain method, sealer identity, signature, series number (256 B)
constexpr uint32_t kFileHeaderMax = kFileHeaderV6;
constexpr uint32_t kBlockHeaderV6 = 72;    // version 6: version 3 header bytes 0-59 + link (first 8 bytes of H of the previous block) + crcH
constexpr uint32_t kLinkLen = 8;           // the link only locates the first changed block; the chain head (trailer, seal) is the full SHA-256
constexpr uint32_t kTrailerV6 = 56;        // version 6: version 2 trailer + chain head (32 B)
constexpr uint8_t kChainSha256 = 1;        // version 6 chain method: H_i = SHA-256(H_(i-1) || block i bytes || crcH_i)
constexpr uint8_t kSigNone = 0, kSigEd25519 = 1;
inline uint32_t trailer_len(int ver) { return ver >= 6 ? kTrailerV6 : kTrailer; }
// Version 5 extension record (32 B header + payload). Placed before the block it belongs to, and the seal just before the trailer.
//   0 "SPLX", 4 type (1 time, 2 seal), 5 flags (bit0 payload stored uncompressed), 6 reserved u16,
//   8 seq (block number; for the seal, the block count), 12 n (points in the block), 16 n_out (order outliers in the block),
//   20 payload length, 24 CRC32C of the payload, 28 CRC32C of bytes 0-27
constexpr uint32_t kExtMagic = 0x584C5053u;   // "SPLX" (cannot collide with a block's n <= 4096)
constexpr uint32_t kExtHeader = 32;
constexpr uint8_t kExtTime = 1, kExtSeal = 2;
constexpr uint32_t kSealLen = 104;            // seal payload length (version 1 of the seal, format v5)
constexpr uint32_t kSealLenV2 = 216;          // seal version 2 (format v6)
constexpr uint32_t kSealHashed = 120;         // seal version 2: the seal hash covers payload bytes 0-119
// file header byte 41 (version 5): bit0 time records present, bit1 sealed
constexpr uint8_t kExtFlagTime = 1, kExtFlagSeal = 2;

// ------------------------------------------------------------------ CRC32C (Castagnoli)
// The software version is slice-by-8 (the 8 KiB table is generated statically by constexpr, no allocation).
// Builds with SSE4.2 on x86 or the CRC extension on ARMv8 use the dedicated instructions (same result).
namespace detail {
struct Crc32cTable {
  uint32_t t[8][256];
  constexpr Crc32cTable() : t{} {
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1u)));
      t[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; ++i)
      for (int k = 1; k < 8; ++k) t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 0xFF];
  }
};
inline constexpr Crc32cTable kCrcTable{};
}  // namespace detail

inline uint32_t crc32c_sw(uint32_t crc, const uint8_t* p, size_t n) {
  const auto& T = detail::kCrcTable.t;
  crc = ~crc;
  while (n >= 8) {
    uint32_t lo, hi;
    std::memcpy(&lo, p, 4); std::memcpy(&hi, p + 4, 4);
    lo ^= crc;
    crc = T[7][lo & 0xFF] ^ T[6][(lo >> 8) & 0xFF] ^ T[5][(lo >> 16) & 0xFF] ^ T[4][lo >> 24] ^
          T[3][hi & 0xFF] ^ T[2][(hi >> 8) & 0xFF] ^ T[1][(hi >> 16) & 0xFF] ^ T[0][hi >> 24];
    p += 8; n -= 8;
  }
  while (n--) crc = (crc >> 8) ^ T[0][(crc ^ *p++) & 0xFF];
  return ~crc;
}
}  // namespace splog
#if defined(__SSE4_2__)
#include <nmmintrin.h>
#elif defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#endif
namespace splog {
inline uint32_t crc32c(uint32_t crc, const void* data, size_t n) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
#if defined(__SSE4_2__) && defined(__x86_64__)
  uint64_t c = ~crc;
  while (n >= 8) { uint64_t v; std::memcpy(&v, p, 8); c = _mm_crc32_u64(c, v); p += 8; n -= 8; }
  uint32_t c32 = static_cast<uint32_t>(c);
  while (n--) c32 = _mm_crc32_u8(c32, *p++);
  return ~c32;
#elif defined(__ARM_FEATURE_CRC32) && defined(__aarch64__)
  uint32_t c = ~crc;
  while (n >= 8) { uint64_t v; std::memcpy(&v, p, 8); c = __crc32cd(c, v); p += 8; n -= 8; }
  while (n--) c = __crc32cb(c, *p++);
  return ~c;
#else
  return crc32c_sw(crc, p, n);
#endif
}
inline const char* crc32c_impl() {
#if defined(__SSE4_2__) && defined(__x86_64__)
  return "SSE4.2";
#elif defined(__ARM_FEATURE_CRC32) && defined(__aarch64__)
  return "ARMv8 CRC";
#else
  return "software slice-by-8";
#endif
}


// ------------------------------------------------------------------ value <-> integer domain
inline uint32_t to_dom(uint32_t raw, DType t) {
  if (t == DType::F32) return (raw & 0x80000000u) ? ~raw : (raw | 0x80000000u);
  return raw ^ 0x80000000u;                       // int32 offset binary
}
inline uint32_t from_dom(uint32_t d, DType t) {
  if (t == DType::F32) return (d & 0x80000000u) ? (d & 0x7FFFFFFFu) : ~d;
  return d ^ 0x80000000u;
}
inline uint32_t zigzag(uint32_t diff) {            // diff is a difference mod 2^32
  int32_t s = static_cast<int32_t>(diff);
  return (static_cast<uint32_t>(s) << 1) ^ static_cast<uint32_t>(s >> 31);
}
inline uint32_t unzigzag(uint32_t z) { return (z >> 1) ^ (0u - (z & 1u)); }

inline void put_u32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }   // assumes little-endian
inline uint32_t get_u32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }

inline void shuffle4(const uint32_t* src, uint32_t n, uint8_t* dst) {
  const uint8_t* s = reinterpret_cast<const uint8_t*>(src);
  for (uint32_t i = 0; i < n; ++i) {
    dst[i] = s[4 * i]; dst[n + i] = s[4 * i + 1]; dst[2 * n + i] = s[4 * i + 2]; dst[3 * n + i] = s[4 * i + 3];
  }
}
inline void unshuffle4(const uint8_t* src, uint32_t n, uint32_t* dst) {
  uint8_t* d = reinterpret_cast<uint8_t*>(dst);
  for (uint32_t i = 0; i < n; ++i) {
    d[4 * i] = src[i]; d[4 * i + 1] = src[n + i]; d[4 * i + 2] = src[2 * n + i]; d[4 * i + 3] = src[3 * n + i];
  }
}

// ------------------------------------------------------------------ common format parts (shared by both decoders)
inline double raw_value(uint32_t raw, DType t) {     // raw 4 bytes -> number (for comparison and statistics)
  if (t == DType::F32) { float f; std::memcpy(&f, &raw, 4); return static_cast<double>(f); }
  return static_cast<double>(static_cast<int32_t>(raw));
}

// Series info (version 4). Records what the values mean and the time axis. Not used for compression or separation.
//   src        ... source data type. I16/U16 are stored as I32, F64 as F32 (F64 is lossy if values change)
//   scale_exp  ... real value = stored integer x 10^scale_exp (negative when decimals are held losslessly as integers)
//   lossy      ... some stored values differ from the source (lossy_count points, largest absolute error max_abs_error)
//   time       ... time of point i = start_unix_ns + i * period_s. irregular_count is the number of intervals that
//                differ from the period by 1% or more. The first 4 have an "anchor" (the real time at that point);
//                after an anchor, anchor + (i - anchor index) * period_s is exact. From the 5th (first_irregular) on, approximate.
//                tz_offset_min is the UTC offset for display
enum class SrcType : uint8_t { Unknown = 0, I32 = 1, F32 = 2, I16 = 3, U16 = 4, F64 = 5, Text = 6 };
struct SeriesMeta {
  SrcType src = SrcType::Unknown;
  int8_t scale_exp = 0;
  bool lossy = false, has_start = false, has_period = false, tz_naive = false;
  int16_t tz_offset_min = 0;
  uint32_t lossy_count = 0, irregular_count = 0;
  uint64_t first_irregular = 0;   // point after the first jump no anchor covers (when irregular_count > n_anchors; times from here on are approximate)
  static constexpr int kAnchors = 4;
  uint8_t n_anchors = 0;
  uint64_t anchor_index[kAnchors] = {};
  int64_t anchor_ns[kAnchors] = {};
  double period_s = 0, max_abs_error = 0;
  int64_t start_unix_ns = 0;
  char unit[24] = {};   // UTF-8, NUL-terminated (up to 23 B)
  char name[64] = {};   // UTF-8, NUL-terminated (up to 63 B)
};

// File info (version 3+ also carries the encoder settings; for versions 1/2 they are unknown, has_config=false.
// Version 4 also carries the series info, has_meta)
struct FileInfo {
  int version = 0;
  DType dtype = DType::I32;
  uint32_t header_len = 0;
  bool has_config = false;
  bool adaptive = false, separate = true, sigma0_given = false;
  uint8_t M = 0, L = 0, hist = 0, warm = 0;
  int level = 0;
  double k = 0, sigma0 = 0, step_rule = 0;
  int det_ver = 1;       // detector rules: 1 = v0.1 (float32 compared as order-preserving integers), 2 = v0.2 (see SepConfig)
  bool has_meta = false;
  SeriesMeta meta{};
  uint8_t ext = 0;       // version 5/6: kExtFlagTime / kExtFlagSeal
  // version 6
  uint8_t chain = 0;     // chain method (kChainSha256), 0 before version 6
  uint8_t sig_alg = 0;   // kSigNone / kSigEd25519
  bool has_series = false;
  uint64_t seq = 0;      // series number (1, 2, ...)
  uint8_t id_alg = 0;    // sealer identity: kSigEd25519 (required for a conforming file), 0 = absent
  uint8_t sealer_pk[32] = {};   // the sealer's public key
  uint8_t key_fp[32] = {};      // SHA-256 of the public key, as written
  bool fp_ok = false;           // key_fp == SHA-256(sealer_pk)
  char series_id[64] = {};
  bool has_identity() const { return id_alg != 0; }
  bool has_time_records() const { return (ext & kExtFlagTime) != 0; }
  bool sealed() const { return (ext & kExtFlagSeal) != 0; }
  bool is_signed() const { return sig_alg != kSigNone; }
};
// Looks at the first 16 B and returns the length of the whole file header (0 if invalid)
inline uint32_t file_header_len(const uint8_t* h) {
  if (get_u32(h) != kMagic) return 0;
  if (h[4] == 1 || h[4] == 2) return kFileHeader;
  if (h[4] == 3) return kFileHeaderV3;
  if (h[4] == 4 || h[4] == 5) return kFileHeaderV4;
  if (h[4] == 6) return kFileHeaderV6;
  return 0;
}
// Checks and reads the whole file header (file_header_len bytes)
inline bool parse_file_header(const uint8_t* h, FileInfo& fi) {
  fi = FileInfo{};
  fi.header_len = file_header_len(h);
  if (!fi.header_len) return false;
  fi.version = h[4];
  if (h[5] != 1 && h[5] != 2) return false;
  fi.dtype = static_cast<DType>(h[5]);
  if (get_u32(h + 8) != kBlock) return false;
  if (fi.version == 2 && get_u32(h + 12) != crc32c(0, h, 12)) return false;
  if (fi.version == 3 && get_u32(h + 44) != crc32c(0, h, 44)) return false;
  if (fi.version >= 4 && get_u32(h + 252) != crc32c(0, h, 252)) return false;
  if (fi.version >= 3) {
    fi.has_config = true;
    fi.adaptive = h[6] & 1; fi.separate = (h[6] >> 1) & 1; fi.sigma0_given = (h[6] >> 2) & 1;
    fi.M = h[7]; fi.L = h[12]; fi.hist = h[13]; fi.warm = h[14];
    fi.level = static_cast<int8_t>(h[15]);
    std::memcpy(&fi.k, h + 16, 8); std::memcpy(&fi.sigma0, h + 24, 8); std::memcpy(&fi.step_rule, h + 32, 8);
    fi.det_ver = h[40] >= 2 ? h[40] : 1;   // byte 40 was 0 before v0.2
  }
  if (fi.version >= 5) {
    fi.ext = h[41];
    if (fi.ext & ~(kExtFlagTime | kExtFlagSeal)) return false;
  }
  if (fi.version == 6) {
    if (get_u32(h + 508) != crc32c(0, h + 256, 252)) return false;
    fi.chain = h[256]; fi.sig_alg = h[257]; fi.id_alg = h[259];
    if (fi.chain != kChainSha256 || fi.sig_alg > kSigEd25519 || h[258] > 1 || fi.id_alg > kSigEd25519) return false;
    if (fi.sig_alg != kSigNone && !(fi.ext & kExtFlagSeal)) return false;   // a signature lives in the seal
    if (fi.sig_alg != kSigNone && fi.id_alg == 0) return false;            // and is made with the sealer's key
    fi.has_series = h[258] & 1;
    std::memcpy(&fi.seq, h + 264, 8);
    std::memcpy(fi.key_fp, h + 272, 32);
    std::memcpy(fi.series_id, h + 304, 64); fi.series_id[63] = 0;
    std::memcpy(fi.sealer_pk, h + 368, 32);
    if (fi.id_alg) { uint8_t fp[32]; Sha256 c; c.update(fi.sealer_pk, 32); c.final(fp); fi.fp_ok = std::memcmp(fp, fi.key_fp, 32) == 0; }
    if (fi.has_series && (fi.seq == 0 || fi.series_id[0] == 0)) return false;
  }
  if (fi.version >= 4) {
    SeriesMeta& m = fi.meta;
    fi.has_meta = true;
    std::memcpy(&m.period_s, h + 48, 8); std::memcpy(&m.start_unix_ns, h + 56, 8);
    if (h[64] > 6) return false;
    m.src = static_cast<SrcType>(h[64]);
    m.scale_exp = static_cast<int8_t>(h[65]);
    m.lossy = h[66] & 1; m.has_start = (h[66] >> 1) & 1; m.has_period = (h[66] >> 2) & 1; m.tz_naive = (h[66] >> 3) & 1;
    m.lossy_count = get_u32(h + 68); m.irregular_count = get_u32(h + 72);
    std::memcpy(&m.tz_offset_min, h + 76, 2);
    std::memcpy(&m.max_abs_error, h + 80, 8);
    std::memcpy(m.unit, h + 88, 24); m.unit[23] = 0;
    std::memcpy(m.name, h + 112, 64); m.name[63] = 0;
    std::memcpy(&m.first_irregular, h + 176, 8);
    m.n_anchors = h[67];
    if (m.n_anchors > SeriesMeta::kAnchors) return false;
    for (int k = 0; k < SeriesMeta::kAnchors; ++k) { std::memcpy(&m.anchor_index[k], h + 184 + 16 * k, 8); std::memcpy(&m.anchor_ns[k], h + 192 + 16 * k, 8); }
  }
  return true;
}
// Writes the series info into bytes 48-251 of the version 4 file header (256 B); the caller writes the CRC
inline void put_series_meta(uint8_t* h, const SeriesMeta& m) {
  std::memcpy(h + 48, &m.period_s, 8); std::memcpy(h + 56, &m.start_unix_ns, 8);
  h[64] = static_cast<uint8_t>(m.src);
  h[65] = static_cast<uint8_t>(m.scale_exp);
  h[66] = static_cast<uint8_t>((m.lossy ? 1 : 0) | (m.has_start ? 2 : 0) | (m.has_period ? 4 : 0) | (m.tz_naive ? 8 : 0));
  put_u32(h + 68, m.lossy_count); put_u32(h + 72, m.irregular_count);
  std::memcpy(h + 76, &m.tz_offset_min, 2);
  std::memcpy(h + 80, &m.max_abs_error, 8);
  std::memcpy(h + 88, m.unit, 23);
  std::memcpy(h + 112, m.name, 63);
  std::memcpy(h + 176, &m.first_irregular, 8);
  h[67] = m.n_anchors;
  for (int k = 0; k < SeriesMeta::kAnchors; ++k) { std::memcpy(h + 184 + 16 * k, &m.anchor_index[k], 8); std::memcpy(h + 192 + 16 * k, &m.anchor_ns[k], 8); }
}
inline uint32_t block_header_len(int ver) { return ver == 1 ? kBlockHeaderV1 : ver == 2 ? kBlockHeaderV2 : ver >= 6 ? kBlockHeaderV6 : kBlockHeaderV3; }   // versions 4/5 blocks are the same as version 3

// Block header contents. Version 3 also carries mainline (A) statistics and step info (has_stats).
//   min_raw / max_raw ... mainline min / max (raw 4 bytes; floats compare in IEEE total order, NaN at the ends)
//   mean             ... mainline mean (double; NaN if the mainline has 0 points)
//   nsteps           ... number of significant steps. step_pos is the in-block position of the largest jump (0xFFFF if none),
//                      step_delta is that jump (in value units)
// The overall min/max including B follows from these plus the B values (available from scan).
struct BlockHdr {
  uint32_t n = 0, nb = 0, la = 0, lb = 0, flags = 0, crcA = 0, crcB = 0, crcH = 0;
  bool has_stats = false;
  uint32_t seq = 0, min_raw = 0, max_raw = 0, nsteps = 0, step_pos = 0xFFFF;
  double mean = 0;
  float step_delta = 0;
  uint8_t link[kLinkLen] = {};   // version 6: first 8 bytes of H of the previous block (H_-1 = SHA-256 of the file header for block 0)
};
// Checks and reads a block header (block_header_len(ver) bytes). false means corrupt.
inline bool parse_block_header(const uint8_t* h, int ver, BlockHdr& b) {
  b = BlockHdr{};
  b.n = get_u32(h); b.nb = get_u32(h + 4); b.la = get_u32(h + 8); b.lb = get_u32(h + 12); b.flags = get_u32(h + 16);
  if (ver >= 2) {
    const uint32_t hl = block_header_len(ver);
    b.crcH = get_u32(h + hl - 4);
    if (b.crcH != crc32c(0, h, hl - 4)) return false;
    b.crcA = get_u32(h + 20); b.crcB = get_u32(h + 24);
  }
  if (ver >= 3) {
    b.has_stats = true;
    b.seq = get_u32(h + 28); b.min_raw = get_u32(h + 32); b.max_raw = get_u32(h + 36);
    std::memcpy(&b.mean, h + 40, 8);
    b.nsteps = static_cast<uint32_t>(h[48] | (h[49] << 8));
    b.step_pos = static_cast<uint32_t>(h[50] | (h[51] << 8));
    std::memcpy(&b.step_delta, h + 52, 4);
  }
  if (ver >= 6) std::memcpy(b.link, h + 60, kLinkLen);
  return !(b.n == 0 || b.n > kBlock || b.nb > b.n || b.flags > 3);
}

// ------------------------------------------------------------------ version 5 extension records
// Time record payload (before compression):
//   varint(n_out), n_out x varint(gap) (in-block positions of the order outliers; gap = pos - previous pos - 1, previous = -1),
//   then n x zigzag-varint of the second difference of the times (int64 ns, wrapping mod 2^64; d_0 = 0, so the first
//   value is t_0 itself and the second is t_1 - t_0).
// Order witness: the outliers are a set R such that the times of all other points never decrease (checked with
// n - |R| - 1 comparisons). The encoder picks a smallest such R (longest non-decreasing subsequence).
constexpr size_t kMaxTimePlain = 5 + kBlock * 2 + kBlock * 10;
struct ExtHdr {
  uint8_t type = 0, flags = 0;
  uint32_t seq = 0, n = 0, n_out = 0, len = 0, crc = 0;
};
inline void put_ext_header(uint8_t* h, const ExtHdr& e) {
  std::memset(h, 0, kExtHeader);
  put_u32(h, kExtMagic);
  h[4] = e.type; h[5] = e.flags;
  put_u32(h + 8, e.seq); put_u32(h + 12, e.n); put_u32(h + 16, e.n_out); put_u32(h + 20, e.len); put_u32(h + 24, e.crc);
  put_u32(h + 28, crc32c(0, h, 28));
}
inline bool parse_ext_header(const uint8_t* h, ExtHdr& e) {
  if (get_u32(h) != kExtMagic || get_u32(h + 28) != crc32c(0, h, 28)) return false;
  e.type = h[4]; e.flags = h[5];
  e.seq = get_u32(h + 8); e.n = get_u32(h + 12); e.n_out = get_u32(h + 16); e.len = get_u32(h + 20); e.crc = get_u32(h + 24);
  if (e.flags > 1) return false;
  if (e.type == kExtTime) return e.n >= 1 && e.n <= kBlock && e.n_out <= e.n;
  if (e.type == kExtSeal) return (e.len == kSealLen || e.len == kSealLenV2) && e.flags == 0;
  return false;
}
inline size_t put_varint(uint8_t* p, uint64_t v) {
  size_t k = 0;
  do { uint8_t b = v & 0x7F; v >>= 7; p[k++] = b | (v ? 0x80 : 0); } while (v);
  return k;
}
inline bool get_varint(const uint8_t* p, size_t n, size_t& q, uint64_t& v) {
  v = 0;
  for (int sh = 0; sh < 64; sh += 7) {
    if (q >= n) return false;
    uint8_t c = p[q++];
    v |= static_cast<uint64_t>(c & 0x7F) << sh;
    if (!(c & 0x80)) return true;
  }
  return false;
}
inline uint64_t zigzag64(uint64_t d) { return (d << 1) ^ (0 - (d >> 63)); }
inline uint64_t unzigzag64(uint64_t z) { return (z >> 1) ^ (0 - (z & 1)); }
// Builds a time record's plaintext. outpos: in-block positions (ascending). Returns the length.
inline size_t build_time_plain(const int64_t* t, uint32_t n, const uint32_t* outpos, uint32_t n_out, uint8_t* dst) {
  size_t q = put_varint(dst, n_out);
  int64_t prev = -1;
  for (uint32_t i = 0; i < n_out; ++i) { q += put_varint(dst + q, static_cast<uint64_t>(outpos[i] - prev - 1)); prev = outpos[i]; }
  uint64_t pt = 0, pd = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const uint64_t ti = static_cast<uint64_t>(t[i]);
    const uint64_t d = i ? ti - pt : ti;
    q += put_varint(dst + q, zigzag64(i ? d - pd : d));
    pt = ti; pd = i ? d : 0;
  }
  return q;
}
// Parses a time record's plaintext. false if it does not match n / n_out exactly.
inline bool parse_time_plain(const uint8_t* p, size_t len, uint32_t n, uint32_t n_out, int64_t* t, uint32_t* outpos) {
  size_t q = 0; uint64_t v;
  if (!get_varint(p, len, q, v) || v != n_out) return false;
  int64_t pos = -1;
  for (uint32_t i = 0; i < n_out; ++i) {
    if (!get_varint(p, len, q, v) || v >= n) return false;
    pos += static_cast<int64_t>(v) + 1;
    if (pos >= static_cast<int64_t>(n)) return false;
    outpos[i] = static_cast<uint32_t>(pos);
  }
  uint64_t pt = 0, pd = 0;
  for (uint32_t i = 0; i < n; ++i) {
    if (!get_varint(p, len, q, v)) return false;
    const uint64_t dd = unzigzag64(v);
    const uint64_t d = i ? pd + dd : dd;
    const uint64_t ti = i ? pt + d : d;
    t[i] = static_cast<int64_t>(ti);
    pt = ti; pd = i ? d : 0;
  }
  return q == len;
}
// Seal payload (kSealLen bytes):
//   0 seal version (1), 1 flags (bit0 time records, bit1 order witness), 2-7 reserved,
//   8 total points, 16 k (order outliers), 24 k_early (outliers above the running maximum of the kept points),
//   32 largest lateness of the other outliers (ns), 40 backward steps (t_i < t_(i-1)), 48 largest backward step (ns),
//   56 smallest time, 64 largest time, 72 SHA-256 of every file byte before the seal record (32 B)
// Seal version 2 payload (kSealLenV2 bytes, format v6):
//   0 seal version (2), 1 flags (bit0 time records, bit1 order witness, bit2 signed), 2-7 reserved,
//   8-71 order statistics (as in version 1), 72 chain head (32 B), 104 file length (u64, the whole file),
//   112 block count (u32), 116 reserved, 120 seal hash = SHA-256 of bytes 0-119 (32 B),
//   152 Ed25519 signature of the seal hash (64 B; 0 if unsigned)
struct Seal {
  uint8_t version = 1;
  uint8_t flags = 0;
  uint64_t total = 0, k = 0, k_early = 0, backward = 0;
  int64_t max_late_ns = 0, max_back_ns = 0, t_min = 0, t_max = 0;
  uint8_t sha[32] = {};        // version 1: SHA-256 of every file byte before the seal record
  // version 2
  uint8_t chain[32] = {};      // chain head
  uint64_t file_len = 0;
  uint32_t nblocks = 0;
  uint8_t seal_hash[32] = {};  // as stored
  uint8_t sig[64] = {};
  bool seal_hash_ok = false;   // parse_seal: the stored seal hash equals SHA-256 of payload bytes 0-119
};
inline uint32_t seal_len(const Seal& s) { return s.version >= 2 ? kSealLenV2 : kSealLen; }
// Writes the payload. Version 2: also computes the seal hash (into s.seal_hash and the payload); the signature is
// taken from s.sig, so sign s.seal_hash and call again (only bytes 152-215 change).
inline void put_seal(uint8_t* p, Seal& s) {
  std::memset(p, 0, seal_len(s));
  p[0] = s.version; p[1] = s.flags;
  std::memcpy(p + 8, &s.total, 8); std::memcpy(p + 16, &s.k, 8); std::memcpy(p + 24, &s.k_early, 8);
  std::memcpy(p + 32, &s.max_late_ns, 8); std::memcpy(p + 40, &s.backward, 8); std::memcpy(p + 48, &s.max_back_ns, 8);
  std::memcpy(p + 56, &s.t_min, 8); std::memcpy(p + 64, &s.t_max, 8);
  if (s.version < 2) { std::memcpy(p + 72, s.sha, 32); return; }
  std::memcpy(p + 72, s.chain, 32); std::memcpy(p + 104, &s.file_len, 8); put_u32(p + 112, s.nblocks);
  Sha256 h; h.update(p, kSealHashed); h.final(s.seal_hash);
  std::memcpy(p + 120, s.seal_hash, 32);
  std::memcpy(p + 152, s.sig, 64);
  s.seal_hash_ok = true;
}
// Reads a payload of len bytes (kSealLen for version 1, kSealLenV2 for version 2)
inline bool parse_seal(const uint8_t* p, uint32_t len, Seal& s) {
  s = Seal{};
  s.version = p[0];
  if (!((s.version == 1 && len == kSealLen && p[1] <= 3) || (s.version == 2 && len == kSealLenV2 && p[1] <= 7))) return false;
  s.flags = p[1];
  std::memcpy(&s.total, p + 8, 8); std::memcpy(&s.k, p + 16, 8); std::memcpy(&s.k_early, p + 24, 8);
  std::memcpy(&s.max_late_ns, p + 32, 8); std::memcpy(&s.backward, p + 40, 8); std::memcpy(&s.max_back_ns, p + 48, 8);
  std::memcpy(&s.t_min, p + 56, 8); std::memcpy(&s.t_max, p + 64, 8);
  if (s.version == 1) { std::memcpy(s.sha, p + 72, 32); return true; }
  std::memcpy(s.chain, p + 72, 32); std::memcpy(&s.file_len, p + 104, 8); s.nblocks = get_u32(p + 112);
  std::memcpy(s.seal_hash, p + 120, 32); std::memcpy(s.sig, p + 152, 64);
  uint8_t h[32]; Sha256 c; c.update(p, kSealHashed); c.final(h);
  s.seal_hash_ok = std::memcmp(h, s.seal_hash, 32) == 0;
  return true;
}

// ------------------------------------------------------------------ detector
// If Sink has step(index, raw, ref_raw), it is called at each significant step (optional).
template <class S, class = void> struct has_step_hook : std::false_type {};
template <class S>
struct has_step_hook<S, std::void_t<decltype(std::declval<S&>().step(uint64_t(), uint32_t(), uint32_t()))>> : std::true_type {};

struct SepConfig {
  DType dtype = DType::I32;
  bool adaptive = false;   // false: delta = k * sigma0 (default, for sensors) / true: delta = k * EWMA (for spectra, Poisson noise)
  double k = 8.0;
  double sigma0 = 0.0;     // if > 0, skip the estimate (no wait for the first 64 points)
  // Detector rules. 2 (default): float32 values are compared as numbers (sigma0 is then in value units), and
  // non-finite values (NaN = missing, +-Inf) always go to B without touching the mainline history; the mainline
  // restarts at the next finite point. 1: v0.1 rules (float32 compared as order-preserving integers).
  // For int32 both rules give the same result.
  int det_ver = 2;
  double quantum = 0.0;    // float32 with det_ver 2: value resolution (e.g. 0.01 for decimals with 2 digits); lower bound for sigma0.
                           // 0 = unknown (estimated from the leading points)
};

// One-pass detector with a fixed look-ahead. Sink has a(index, raw) and b(index, raw).
// They are called in ascending index order, exactly once per index.
// Fixed-size state (about 0.7 KB, of which 512 B hold the first 64 points for the sigma0 estimate; not needed if sigma0 is given).
// det_ver 2, float32: non-finite points do not count toward the 64; they are held as runs (raw, count) and replayed in order,
// so a log that starts with missing values estimates sigma0 from its first 64 finite points.
template <class Sink>
class Separator {
  struct WarmRun { uint32_t raw; uint32_t pos; uint64_t count; };   // non-finite run held during the warm-up
  static constexpr int kWarmRuns = 16;
 public:
  void init(const SepConfig& c) {
    cfg_ = c;
    vs_ = c.dtype == DType::F32 && c.det_ver >= 2;
    reset_next_ = false;
    nwarm_ = 0; nruns_ = 0; nin_ = 0; i_ = 0; nstep_ = 0; nsig_ = 0;
    warmed_ = c.sigma0 > 0;
    sigma0_ = warmed_ ? c.sigma0 : 1.0;
    ewma_ = sigma0_ * 0.8;
    dfixed_ = cfg_.k * sigma0_;
  }
  void push(uint32_t raw, Sink& s) {
    if (!warmed_) {
      if (nonfinite(raw)) {                          // det_ver 2, float32 only (always false otherwise)
        if (nruns_ > 0 && runs_[nruns_ - 1].pos == nwarm_ && runs_[nruns_ - 1].raw == raw) { ++runs_[nruns_ - 1].count; return; }
        if (nruns_ < kWarmRuns) { runs_[nruns_++] = WarmRun{raw, nwarm_, 1}; return; }
        start(s);                                    // too many separate gaps: estimate from what we have
        feed(raw, s);
        return;
      }
      warm_[nwarm_++] = raw;
      if (nwarm_ == kWarm) start(s);
      return;
    }
    feed(raw, s);
  }
  void finish(Sink& s) {
    if (!warmed_) start(s);
    while (i_ < nin_) decide(s);
  }
  double sigma0() const { return sigma0_; }
  uint64_t steps() const { return nstep_; }              // number of history resets (small undetected spikes also cause them)
  uint64_t significant_steps() const { return nsig_; }   // number of significant steps

 private:
  void start(Sink& s) {
    // sigma0 from the MAD of the second differences of the leading points (same formula and order of operations as the Python version)
    if (vs_) { start_values(s); return; }
    int nd = static_cast<int>(nwarm_) - 2;
    if (nd > 0) {
      double d2[kWarm], ad[kWarm];
      for (int j = 0; j < nd; ++j) {
        double a = dom(warm_[j]), b = dom(warm_[j + 1]), c = dom(warm_[j + 2]);
        d2[j] = (c - b) - (b - a);
      }
      double med = median(d2, nd);
      for (int j = 0; j < nd; ++j) ad[j] = std::fabs(d2[j] - med);
      double mad = median(ad, nd);
      double s0 = 1.4826 * mad / std::sqrt(6.0);
      sigma0_ = s0 > 1.0 ? s0 : 1.0;
    } else {
      sigma0_ = 1.0;
    }
    ewma_ = sigma0_ * 0.8;
    dfixed_ = cfg_.k * sigma0_;
    warmed_ = true;
    for (uint32_t j = 0; j < nwarm_; ++j) feed(warm_[j], s);
  }
  // det_ver 2, float32: the same estimate in value units, using only triples of finite points.
  // Lower bound: quantum if given, else the smallest non-zero step between finite leading points,
  // else 2^-20 of the typical magnitude.
  void start_values(Sink& s) {
    double d2[kWarm], ad[kWarm];
    int nd = 0;
    double minstep = INFINITY, mag = 0;
    int nmag = 0;
    // warm_ holds only finite points. x[j] = position of warm_[j] counted from the first held point
    // (a run at pos p sits just before warm_[p]). Neighbours (no gap) use the plain second difference, exactly as before;
    // across a gap the second divided difference is scaled to the same noise variance (6 sigma^2), so a log with
    // missing values in its first points still gets an estimate (linear trends cancel either way).
    int r = 0;
    double x[kWarm];
    {
      uint64_t off = 0;
      int t = 0;
      for (uint32_t j = 0; j < nwarm_; ++j) {
        while (t < nruns_ && runs_[t].pos == j) off += runs_[t++].count;
        x[j] = static_cast<double>(off + j);
      }
    }
    for (uint32_t j = 0; j < nwarm_; ++j) {
      const double a = dv(warm_[j]);
      mag += std::fabs(a); ++nmag;
      if (j + 1 < nwarm_) {
        const double b = dv(warm_[j + 1]);
        const double h1 = x[j + 1] - x[j];
        if (h1 == 1.0 && b != a) minstep = std::min(minstep, std::fabs(b - a));
        if (j + 2 < nwarm_) {
          const double c = dv(warm_[j + 2]);
          const double h2 = x[j + 2] - x[j + 1];
          if (h1 == 1.0 && h2 == 1.0) {
            d2[nd++] = (c - b) - (b - a);
          } else {
            const double u = 1.0 / h1, v = 1.0 / h2;
            d2[nd++] = ((c - b) * v - (b - a) * u) * std::sqrt(6.0 / (u * u + (u + v) * (u + v) + v * v));
          }
        }
      }
    }
    double floor = cfg_.quantum > 0 ? cfg_.quantum
                 : std::isfinite(minstep) ? minstep
                 : std::ldexp(nmag ? std::max(mag / nmag, 1e-30) : 1.0, -20);
    double s0 = 0;
    if (nd > 0) {
      double med = median(d2, nd);
      for (int j = 0; j < nd; ++j) ad[j] = std::fabs(d2[j] - med);
      s0 = 1.4826 * median(ad, nd) / std::sqrt(6.0);
    }
    sigma0_ = s0 > floor ? s0 : floor;
    ewma_ = sigma0_ * 0.8;
    dfixed_ = cfg_.k * sigma0_;
    warmed_ = true;
    for (uint32_t j = 0; j < nwarm_; ++j) {          // replay in the original order
      while (r < nruns_ && runs_[r].pos == j) feed_run(runs_[r++], s);
      feed(warm_[j], s);
    }
    while (r < nruns_) feed_run(runs_[r++], s);
    nruns_ = 0;
  }
  void feed_run(const WarmRun& w, Sink& s) {
    for (uint64_t t = 0; t < w.count; ++t) feed(w.raw, s);
  }
  static double median(double* a, int n) {
    std::sort(a, a + n);
    return (n & 1) ? a[n / 2] : 0.5 * (a[n / 2 - 1] + a[n / 2]);
  }
  double dom(uint32_t raw) const { return static_cast<double>(to_dom(raw, cfg_.dtype)); }
  // the quantity the detector compares: the value itself (det_ver 2, float32) or the order-preserving integer
  // (int32: same differences as the value; exactly representable in a double)
  double dv(uint32_t raw) const {
    if (vs_) { float f; std::memcpy(&f, &raw, 4); return static_cast<double>(f); }
    return static_cast<double>(to_dom(raw, cfg_.dtype));
  }
  bool nonfinite(uint32_t raw) const { return vs_ && (raw & 0x7F800000u) == 0x7F800000u; }
  uint32_t to_raw(double v) const {   // detector quantity -> raw (for the step reference)
    if (vs_) { float f = static_cast<float>(v); uint32_t r; std::memcpy(&r, &f, 4); return r; }
    return from_dom(static_cast<uint32_t>(static_cast<int64_t>(std::llround(v))), cfg_.dtype);
  }
  uint32_t at(uint64_t j) const { return ring_[j & (kRing - 1)]; }

  void feed(uint32_t raw, Sink& s) {
    ring_[nin_ & (kRing - 1)] = raw;
    ++nin_;
    while (nin_ - i_ >= static_cast<uint64_t>(kM + kL)) {
      if (i_ != 0 && fast_accept(s)) continue;
      decide(s);
    }
  }
  // Handles inline only the common case "goes straight onto the mainline" (same decision as decide)
  inline bool fast_accept(Sink& s) {
    if (reset_next_) return false;
    const uint32_t raw = at(i_);
    const double v = dv(raw);
    const int64_t gap = static_cast<int64_t>(i_) - i1_;
    const double p = v1d_ + static_cast<double>(gap) * slope_;
    const double r = std::fabs(v - p);
    const double D = dcur();
    if (!(r <= (gap == 1 ? D : tol(D, gap)))) return false;   // NaN fails here too   // tol(D,1) == D (D*1.0)
    hpush(static_cast<int64_t>(i_), v);
    if (cfg_.adaptive) ewma_ += (1.0 / 64) * (std::min(r, 4 * D) - ewma_);
    s.a(i_, raw);
    ++i_;
    return true;
  }
  double dcur() const { return cfg_.adaptive ? cfg_.k * (ewma_ / 0.8) : dfixed_; }
  // The mainline history is a ring of 4 points. Extrapolation uses only the oldest (i0,v0) and newest (i1,v1),
  // so the slope is computed once when the history changes and cached (same operations and rounding as the Python version).
  void hrecalc() {
    int64_t i0 = hidx_[hpos_];
    double v0 = hval_[hpos_];
    int last = (hpos_ + kHist - 1) & (kHist - 1);
    i1_ = hidx_[last];
    double v1 = hval_[last];
    slope_ = (i1_ != i0) ? (v1 - v0) / static_cast<double>(i1_ - i0) : 0.0;
    v1d_ = v1;
  }
  void hpush(int64_t j, double v) {
    hidx_[hpos_] = j; hval_[hpos_] = v;
    hpos_ = (hpos_ + 1) & (kHist - 1);
    hrecalc();
  }
  void hreset(int64_t j, double v) {
    for (int t = 0; t < kHist; ++t) { hidx_[t] = j; hval_[t] = v; }
    hpos_ = 0;
    i1_ = j; slope_ = 0.0; v1d_ = v;
  }
  // extrapolated value at position j and the number of points elapsed (including those skipped by a spike)
  double pred(int64_t j, int64_t& gap) const {
    gap = j - i1_;
    return v1d_ + static_cast<double>(j - i1_) * slope_;
  }
  static double tol(double D, int64_t gap) { return D * (1.0 + 0.25 * static_cast<double>(gap - 1)); }

  // Decides point i_. When not at the end, i_..i_+5 are in the ring. At the end, nin_ is the total point count.
  void decide(Sink& s) {
    const int64_t i = static_cast<int64_t>(i_);
    const uint32_t raw = at(i_);
    if (nonfinite(raw)) {                            // det_ver 2: missing / infinite -> B; the history is kept
      s.b(i_, raw);
      ++i_;
      reset_next_ = true;
      return;
    }
    const double v = dv(raw);
    if (i == 0 || reset_next_) {                     // the first point (and the first finite point after non-finite ones) goes to the mainline
      reset_next_ = false;
      hreset(i, v);
      hpush(i, v);
      if (cfg_.adaptive) ewma_ += (1.0 / 64) * (0.0 - ewma_);
      s.a(i_, raw);
      ++i_;
      return;
    }
    const double D = dcur();
    int64_t gap;
    double p = pred(i, gap);
    double r = std::fabs(v - p);
    if (r <= tol(D, gap)) {
      hpush(i, v);
      if (cfg_.adaptive) ewma_ += (1.0 / 64) * (std::min(r, 4 * D) - ewma_);
      s.a(i_, raw);
      ++i_;
      return;
    }
    int spike = 0;
    for (int m = 1; m <= kM; ++m) {
      if (static_cast<uint64_t>(i + m + kL - 1) >= nin_) break;   // look-ahead would pass the end
      bool ok = true;
      for (int t = 0; t < kL; ++t) {
        int64_t j = i + m + t, g;
        double pj = pred(j, g);
        if (!(std::fabs(dv(at(j)) - pj) <= tol(D, g))) { ok = false; break; }   // a non-finite point never confirms a return
      }
      if (ok) { spike = m; break; }
    }
    if (spike) {
      for (int t = 0; t < spike; ++t) s.b(i_ + t, at(i_ + t));
      for (int t = 0; t < kL; ++t) {                 // the L points that confirmed the return go straight to the mainline
        uint64_t j = i_ + spike + t;
        hpush(static_cast<int64_t>(j), dv(at(j)));
        s.a(j, at(j));
      }
      i_ += spike + kL;
    } else {                                         // step: follow it and reset the history
      // Significant step (does not affect the B decision; for statistics and the summary):
      //   the new level holds over the next L points (within tolerance of a zero-slope extrapolation) and the jump is >= kStepRule * delta
      double mh = 0;
      for (int t = 0; t < kHist; ++t) mh += hval_[t];
      mh /= kHist;
      bool sig = std::fabs(v - mh) >= kStepRule * D;
      for (int t = 1; t <= kL && sig; ++t) {
        if (static_cast<uint64_t>(i + t) >= nin_) { sig = false; break; }
        if (!(std::fabs(dv(at(i + t)) - v) <= tol(D, t))) sig = false;
      }
      if (sig) {
        ++nsig_;
        if constexpr (has_step_hook<Sink>::value) {
          uint32_t ref = to_raw(mh);
          s.step(i_, raw, ref);
        }
      }
      hreset(i, v);
      ++nstep_;
      s.a(i_, raw);
      ++i_;
    }
  }

  SepConfig cfg_{};
  uint32_t warm_[kWarm]{};
  uint32_t nwarm_ = 0;
  WarmRun runs_[kWarmRuns]{};
  int nruns_ = 0;
  bool warmed_ = false, vs_ = false, reset_next_ = false;
  uint32_t ring_[kRing]{};
  uint64_t nin_ = 0, i_ = 0, nstep_ = 0, nsig_ = 0;
  int64_t hidx_[kHist]{};
  double hval_[kHist]{};
  int hpos_ = 0;
  int64_t i1_ = 0;
  double slope_ = 0.0, v1d_ = 0.0;
  double sigma0_ = 1.0, ewma_ = 0.8, dfixed_ = 8.0;
};

// ------------------------------------------------------------------ output sink
// write(user, p, n) returning false is an error. Called a few times per block.
struct Writer {
  bool (*write)(void* user, const void* p, size_t n) = nullptr;
  void* user = nullptr;
};

// ------------------------------------------------------------------ encoder
struct EncConfig {
  SepConfig sep{};
  bool separate = true;  // false puts every point in A (same as the baseline d1+shuffle+zstd)
  int level = 3;
  bool checksum = true;  // false: version 1 (no checksums; for comparison and compatibility)
  int version = 4;       // version when checksum=true: 4 (default; 3 + series info), 3 (statistics and settings), 2
  SeriesMeta meta{};     // series info written into the version 4 header
  // Version 5 (any of these set switches the file to version 5; the caller keeps the arrays alive until finish()):
  const int64_t* times = nullptr;      // real time (Unix ns) of every point, in input order; writes a time record per block
  uint64_t ntimes = 0;                 // must equal the number of points pushed
  const uint64_t* outliers = nullptr;  // order witness: ascending global indices (see build_time_plain); may be empty
  uint64_t noutliers = 0;
  bool seal = false;                   // write a seal record (SHA-256 of the file so far + the order statistics in seal_stats)
  Seal seal_stats{};                   // order statistics for the seal (sha and total are filled in by the encoder)
  // Version 6 (written whenever times / seal / chain / sign / series is set, unless version == 5 asks for the old format):
  bool chain = false;                  // SHA-256 block chain without anything else (it is always on in version 6)
  // Sealer identity: the sealer's Ed25519 public key, written into the header with its SHA-256 fingerprint
  // (a conforming version 6 file always has one).
  bool identity = false;
  uint8_t sealer_pk[32] = {};
  // Signature with the same key: sign(user, seal hash, signature) is called once in finish(). Needs the identity and
  // implies a seal. The core has no cryptography of its own beyond SHA-256 (the caller brings Ed25519).
  bool (*sign)(void* user, const uint8_t msg[32], uint8_t sig[64]) = nullptr;
  void* sign_user = nullptr;
  bool series = false;                 // series number
  uint64_t seq = 0;                    // 1, 2, ...
  char series_id[64] = {};             // UTF-8, up to 63 bytes
};

// File header (16 B): "SPLG", version, type, reserved x2, points per block, [v2] crc32c(first 12 B)
// Block header (v1: 20 B / v2: 32 B):
//   n, nB, lenA, lenB, flags(bit0: A stored uncompressed, bit1: B stored uncompressed)
//   [v2] crcA = crc32c(compressed A), crcB = crc32c(compressed B), crcH = crc32c(first 28 B of the header)
// Trailer (v2, 24 B): "SPLE", block count, total points (u64), chained CRC (crcH of all blocks in order), crc32c(first 20 B)
// B plaintext: varint(in-block gap) x nB || raw values 4 B x nB, byte-shuffled
class Encoder {
 public:
  static constexpr size_t kMaxA = kBlock * 4;
  static constexpr size_t kMaxB = kBlock * 2 + kBlock * 4;   // gaps are <= 4095, so a varint is at most 2 B
  static constexpr size_t kCapA = ZSTD_COMPRESSBOUND(kMaxA);
  static constexpr size_t kCapB = ZSTD_COMPRESSBOUND(kMaxB);

  // zstd workspace (allocated by the caller and passed to init)
  // Compression parameters are fixed to the tier for inputs <= 16 KiB (windowLog 14).
  // B plaintext can reach 24 KiB in the worst case, but that only limits the window to 16 KiB; it still compresses correctly.
  // This shrinks the level 3 workspace from 542 KB to 284 KB.
  static ZSTD_parameters zparams(int level) { return ZSTD_getParams(level, kMaxA, 0); }
  static size_t zstd_workspace_size(int level) {
    return ZSTD_estimateCCtxSize_usingCParams(zparams(level).cParams);
  }
  // size of the Encoder object itself (including the fixed buffers)
  static constexpr size_t object_size();

  bool init(const EncConfig& c, void* zstd_ws, size_t ws_size, Writer w) {
    cfg_ = c; w_ = w; err_ = false;
    sink_.enc = this;
    sep_.init(c.sep);
    zp_ = zparams(c.level);
    cctx_ = ZSTD_initStaticCCtx(zstd_ws, ws_size);
    if (!cctx_ || ws_size < zstd_workspace_size(c.level)) return false;
    {
      const ZSTD_compressionParameters& cp = zp_.cParams;
      const std::pair<ZSTD_cParameter, int> ps[] = {
          {ZSTD_c_windowLog, static_cast<int>(cp.windowLog)}, {ZSTD_c_hashLog, static_cast<int>(cp.hashLog)},
          {ZSTD_c_chainLog, static_cast<int>(cp.chainLog)},   {ZSTD_c_searchLog, static_cast<int>(cp.searchLog)},
          {ZSTD_c_minMatch, static_cast<int>(cp.minMatch)},   {ZSTD_c_targetLength, static_cast<int>(cp.targetLength)},
          {ZSTD_c_strategy, static_cast<int>(cp.strategy)},   {ZSTD_c_contentSizeFlag, 1},
          {ZSTD_c_checksumFlag, 0}};
      for (const auto& kv : ps)
        if (ZSTD_isError(ZSTD_CCtx_setParameter(cctx_, kv.first, kv.second))) return false;
    }
    reset_block();
    total_ = 0; total_in_ = 0; nb_total_ = 0; bytes_ = 0; nblocks_ = 0; chain_crc_ = 0;
    ver_ = !c.checksum ? 1 : (c.version == 2 ? 2 : c.version == 3 ? 3 : 4);
    ext_ = 0; wcur_ = 0; sha_.reset(); fsha_.reset(); hash_file_ = c.checksum && c.seal; fsha_ready_ = false;
    chain_.reset(); chain_feed_ = false; std::memset(hprev_, 0, 32); seal_on_ = false;
    const bool sealing = c.seal || c.sign;
    if (c.checksum && (c.times || sealing || c.chain || c.series || c.identity)) {
      if (c.version == 5) {                        // the old format, kept for compatibility tests
        if (c.chain || c.sign || c.series || c.identity) return false;
        ver_ = 5;
      } else {
        ver_ = 6;
        hash_file_ = sealing;                      // whole-file SHA-256 only for sealed files (anchor computes it otherwise)
        if (c.series && (c.seq == 0 || c.series_id[0] == 0)) return false;
        if (c.sign && !c.identity) return false;
      }
      ext_ = static_cast<uint8_t>((c.times ? kExtFlagTime : 0) | (sealing ? kExtFlagSeal : 0));
      seal_on_ = sealing;
    }
    hdr_written_ = false;
    // The version 3 file header records the sigma0 actually used, so it is delayed until just before the first block
    // (the separator emits nothing before its sigma0 estimate is done, so the first block always comes after it;
    // without leading missing values that is after 64 points, long before the first block at 4,096).
    return ver_ >= 3 ? true : write_file_header();
  }
  bool push(const void* samples, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(samples);
    for (size_t i = 0; i < n && !err_; ++i) {
      uint32_t raw; std::memcpy(&raw, p + 4 * i, 4);
      if (cfg_.separate) sep_.push(raw, sink_); else sink_.a(total_in_, raw);
      ++total_in_;
    }
    return !err_;
  }
  bool finish() {
    if (cfg_.separate) sep_.finish(sink_);
    if (cnt_ > 0) flush();
    if (!hdr_written_ && !err_) write_file_header();
    if (cfg_.times && total_ != cfg_.ntimes) err_ = true;   // every point needs a time
    chain_feed_ = false;                             // the seal and the trailer are not part of any block
    if (seal_on_ && !err_) {
      Seal s = cfg_.seal_stats;
      s.total = total_;
      uint8_t pl[kSealLenV2];
      if (ver_ == 5) {
        s.version = 1;
        sha_.final(s.sha);
      } else {
        s.version = 2;
        if (cfg_.times) s.flags |= 1;
        if (cfg_.sign) s.flags |= 4;
        std::memcpy(s.chain, hprev_, 32);
        s.nblocks = nblocks_;
        s.file_len = bytes_ + kExtHeader + kSealLenV2 + kTrailerV6;
      }
      ext_ &= static_cast<uint8_t>(~kExtFlagSeal);   // stop hashing (version 5)
      put_seal(pl, s);
      if (ver_ >= 6 && cfg_.sign) {
        if (!cfg_.sign(cfg_.sign_user, s.seal_hash, s.sig)) { err_ = true; return false; }
        put_seal(pl, s);
      }
      std::memcpy(seal_hash_, s.seal_hash, 32);
      const uint32_t sl = seal_len(s);
      ExtHdr e; e.type = kExtSeal; e.seq = nblocks_; e.len = sl; e.crc = crc32c(0, pl, sl);
      uint8_t eh[kExtHeader];
      put_ext_header(eh, e);
      out(eh, kExtHeader) && out(pl, sl);
    }
    if (ver_ >= 2 && !err_) {
      uint8_t t[kTrailerV6];
      const uint32_t tl = trailer_len(ver_);
      put_u32(t, kTrailerMagic);
      put_u32(t + 4, nblocks_);
      uint64_t tot = total_;
      std::memcpy(t + 8, &tot, 8);
      put_u32(t + 16, chain_crc_);
      if (ver_ >= 6) std::memcpy(t + 20, hprev_, 32);
      put_u32(t + tl - 4, crc32c(0, t, tl - 4));
      out(t, tl);
    }
    if (hash_file_ && !err_) { fsha_.final(fsha_out_); fsha_ready_ = true; }
    return !err_;
  }
  uint64_t anomalies() const { return nb_total_; }
  uint64_t significant_steps() const { return sep_.significant_steps(); }
  uint64_t bytes_written() const { return bytes_; }
  double sigma0() const { return sep_.sigma0(); }
  // sealed files and every version 6 file: SHA-256 of the whole file as written (after finish())
  bool file_sha_ready() const { return fsha_ready_; }
  std::string file_sha_hex() const { return Sha256::hex(fsha_out_); }
  // version 6 (after finish()): chain head, and the seal hash of a sealed file
  int version() const { return ver_; }
  std::string chain_head_hex() const { return Sha256::hex(hprev_); }
  std::string seal_hash_hex() const { return Sha256::hex(seal_hash_); }

 private:
  struct BlockSink {
    Encoder* enc;
    void a(uint64_t idx, uint32_t raw) { enc->emit_a(idx, raw); }
    void b(uint64_t idx, uint32_t raw) { enc->emit_b(idx, raw); }
    void step(uint64_t, uint32_t raw, uint32_t ref) { enc->emit_step(raw, ref); }
  };
  friend struct BlockSink;

  bool out(const void* p, size_t n) {
    if (!w_.write || !w_.write(w_.user, p, n)) { err_ = true; return false; }
    if (ver_ == 5 && (ext_ & kExtFlagSeal)) sha_.update(p, n);
    if (chain_feed_) chain_.update(p, n);
    if (hash_file_) fsha_.update(p, n);
    bytes_ += n;
    return true;
  }
  bool write_file_header() {
    hdr_written_ = true;
    uint8_t h[kFileHeaderMax] = {};
    put_u32(h, kMagic);
    h[4] = static_cast<uint8_t>(ver_);
    h[5] = static_cast<uint8_t>(cfg_.sep.dtype);
    put_u32(h + 8, kBlock);
    if (ver_ == 2) put_u32(h + 12, crc32c(0, h, 12));
    if (ver_ < 3) return out(h, kFileHeader);
    h[6] = static_cast<uint8_t>((cfg_.sep.adaptive ? 1 : 0) | (cfg_.separate ? 2 : 0) | (cfg_.sep.sigma0 > 0 ? 4 : 0));
    h[7] = kM; h[12] = kL; h[13] = kHist; h[14] = kWarm;
    h[15] = static_cast<uint8_t>(static_cast<int8_t>(cfg_.level));
    double k = cfg_.sep.k, s0 = cfg_.separate ? sep_.sigma0() : 0.0, rule = kStepRule;
    std::memcpy(h + 16, &k, 8); std::memcpy(h + 24, &s0, 8); std::memcpy(h + 32, &rule, 8);
    h[40] = static_cast<uint8_t>(cfg_.sep.det_ver >= 2 ? cfg_.sep.det_ver : 0);
    if (ver_ == 3) {
      put_u32(h + 44, crc32c(0, h, 44));
      return out(h, kFileHeaderV3);
    }
    if (ver_ >= 5) h[41] = static_cast<uint8_t>(ext_ | (seal_on_ ? kExtFlagSeal : 0));
    put_series_meta(h, cfg_.meta);
    put_u32(h + 252, crc32c(0, h, 252));
    if (ver_ < 6) return out(h, kFileHeaderV4);
    h[256] = kChainSha256;
    h[257] = cfg_.sign ? kSigEd25519 : kSigNone;
    h[258] = cfg_.series ? 1 : 0;
    if (cfg_.series) { std::memcpy(h + 264, &cfg_.seq, 8); std::memcpy(h + 304, cfg_.series_id, 63); }
    if (cfg_.identity) {
      h[259] = kSigEd25519;
      Sha256 c; c.update(cfg_.sealer_pk, 32); c.final(h + 272);
      std::memcpy(h + 368, cfg_.sealer_pk, 32);
    }
    put_u32(h + 508, crc32c(0, h + 256, 252));
    // H_-1 = SHA-256(file header); the chain context then starts block 0 with it
    chain_.reset(); chain_.update(h, kFileHeaderV6); chain_.final(hprev_);
    if (!out(h, kFileHeaderV6)) return false;
    chain_.reset(); chain_.update(hprev_, 32); chain_feed_ = true;
    return true;
  }
  void reset_block() {
    cnt_ = 0; na_ = 0; nb_ = 0; ngap_ = 0; prev_ = 0; lastb_ = -1;
    mind_ = 0xFFFFFFFFu; maxd_ = 0; sum_ = 0; nstepb_ = 0; steppos_ = 0xFFFF; stepdelta_ = 0;
  }
  void emit_step(uint32_t raw, uint32_t ref) {
    double d = raw_value(raw, cfg_.sep.dtype) - raw_value(ref, cfg_.sep.dtype);
    ++nstepb_;
    if (steppos_ == 0xFFFF || std::fabs(d) > std::fabs(stepdelta_)) { steppos_ = cnt_; stepdelta_ = d; }
  }
  void emit_a(uint64_t, uint32_t raw) {
    uint32_t d = to_dom(raw, cfg_.sep.dtype);
    resid_[na_++] = zigzag(d - prev_);
    prev_ = d;
    if (ver_ >= 3) {
      if (d < mind_) mind_ = d;
      if (d > maxd_) maxd_ = d;
      sum_ += raw_value(raw, cfg_.sep.dtype);
    }
    if (++cnt_ == kBlock) flush();
  }
  void emit_b(uint64_t, uint32_t raw) {
    uint32_t gap = static_cast<uint32_t>(static_cast<int32_t>(cnt_) - lastb_ - 1);
    lastb_ = static_cast<int32_t>(cnt_);
    do {                                         // varint
      uint8_t byte = gap & 0x7F; gap >>= 7;
      gaps_[ngap_++] = byte | (gap ? 0x80 : 0);
    } while (gap);
    bval_[nb_++] = raw;
    ++nb_total_;
    if (++cnt_ == kBlock) flush();
  }
  // version 5: time record for the block about to be written (points [total_, total_ + cnt_))
  bool write_time_record() {
    if (total_ + cnt_ > cfg_.ntimes) { err_ = true; return false; }
    uint32_t nout = 0;
    while (wcur_ < cfg_.noutliers && cfg_.outliers[wcur_] < total_ + cnt_) {
      if (cfg_.outliers[wcur_] < total_ || (nout && cfg_.outliers[wcur_] <= total_ + outpos_[nout - 1])) { err_ = true; return false; }
      outpos_[nout++] = static_cast<uint32_t>(cfg_.outliers[wcur_++] - total_);
    }
    const size_t plen = build_time_plain(cfg_.times + total_, cnt_, outpos_, nout, tplain_);
    bool st;
    const size_t lt = pack(tplain_, plen, tout_, sizeof tout_, st);
    if (err_) return false;
    ExtHdr e; e.type = kExtTime; e.flags = st ? 1 : 0; e.seq = nblocks_; e.n = cnt_; e.n_out = nout;
    e.len = static_cast<uint32_t>(lt); e.crc = crc32c(0, tout_, lt);
    uint8_t eh[kExtHeader];
    put_ext_header(eh, e);
    return out(eh, kExtHeader) && out(tout_, lt);
  }
  // store as plaintext if compression does not make it smaller
  size_t pack(const uint8_t* src, size_t n, uint8_t* dst, size_t cap, bool& stored) {
    stored = true;
    if (n == 0) return 0;
    size_t z = ZSTD_compress2(cctx_, dst, cap, src, n);
    if (ZSTD_isError(z)) { err_ = true; return 0; }
    if (z < n) { stored = false; return z; }
    std::memcpy(dst, src, n);
    return n;
  }
  void flush() {
    if (err_) return;
    if (!hdr_written_ && !write_file_header()) return;
    shuffle4(resid_, na_, plain_);
    bool sa, sb;
    size_t la = pack(plain_, static_cast<size_t>(na_) * 4, outA_, kCapA, sa);
    std::memcpy(plain_, gaps_, ngap_);
    shuffle4(bval_, nb_, plain_ + ngap_);
    size_t lb = pack(plain_, ngap_ + static_cast<size_t>(nb_) * 4, outB_, kCapB, sb);
    if (err_) return;
    if (cfg_.times && !write_time_record()) return;
    uint8_t h[kBlockHeaderV6] = {};
    put_u32(h, cnt_); put_u32(h + 4, nb_);
    put_u32(h + 8, static_cast<uint32_t>(la)); put_u32(h + 12, static_cast<uint32_t>(lb));
    put_u32(h + 16, (sa ? 1u : 0u) | (sb ? 2u : 0u));
    const size_t hl = block_header_len(ver_);
    if (ver_ >= 2) {
      put_u32(h + 20, crc32c(0, outA_, la));
      put_u32(h + 24, crc32c(0, outB_, lb));
    }
    if (ver_ >= 3) {
      put_u32(h + 28, nblocks_);
      put_u32(h + 32, na_ ? from_dom(mind_, cfg_.sep.dtype) : 0u);
      put_u32(h + 36, na_ ? from_dom(maxd_, cfg_.sep.dtype) : 0u);
      double mean = na_ ? sum_ / na_ : std::nan("");
      std::memcpy(h + 40, &mean, 8);
      uint32_t ns = nstepb_ > 0xFFFF ? 0xFFFF : nstepb_;
      h[48] = static_cast<uint8_t>(ns); h[49] = static_cast<uint8_t>(ns >> 8);
      h[50] = static_cast<uint8_t>(steppos_); h[51] = static_cast<uint8_t>(steppos_ >> 8);
      float sd = static_cast<float>(stepdelta_);
      std::memcpy(h + 52, &sd, 4);
    }
    if (ver_ >= 6) std::memcpy(h + 60, hprev_, kLinkLen);
    if (ver_ >= 2) {
      put_u32(h + hl - 4, crc32c(0, h, hl - 4));
      chain_crc_ = crc32c(chain_crc_, h + hl - 4, 4);
    }
    out(h, hl) && out(outA_, la) && out(outB_, lb);
    if (ver_ >= 6) {                             // H_i = SHA-256(H_(i-1) || time record || block || crcH_i)
      chain_.update(h + hl - 4, 4);
      chain_.final(hprev_);
      chain_.reset(); chain_.update(hprev_, 32);
    }
    total_ += cnt_;
    ++nblocks_;
    reset_block();
  }

  EncConfig cfg_{};
  Writer w_{};
  bool err_ = false;
  ZSTD_CCtx* cctx_ = nullptr;
  ZSTD_parameters zp_{};
  Separator<BlockSink> sep_{};
  BlockSink sink_{nullptr};
  uint64_t total_ = 0, total_in_ = 0, nb_total_ = 0, bytes_ = 0;
  uint32_t nblocks_ = 0, chain_crc_ = 0;
  int ver_ = 3;
  bool hdr_written_ = false;
  uint32_t mind_ = 0xFFFFFFFFu, maxd_ = 0, nstepb_ = 0, steppos_ = 0xFFFF;   // version 3 block statistics
  double sum_ = 0, stepdelta_ = 0;
  uint32_t cnt_ = 0, na_ = 0, nb_ = 0, ngap_ = 0, prev_ = 0;
  int32_t lastb_ = -1;
  uint32_t resid_[kBlock]{};
  uint32_t bval_[kBlock]{};
  uint8_t gaps_[kBlock * 2]{};
  uint8_t plain_[kMaxB]{};
  uint8_t outA_[kCapA]{};
  uint8_t outB_[kCapB]{};
  // version 5
  uint8_t ext_ = 0;
  uint64_t wcur_ = 0;
  Sha256 sha_{}, fsha_{};
  bool hash_file_ = false, fsha_ready_ = false;
  uint8_t fsha_out_[32]{};
  // version 6
  Sha256 chain_{};
  bool chain_feed_ = false, seal_on_ = false;
  uint8_t hprev_[32]{}, seal_hash_[32]{};
  uint32_t outpos_[kBlock]{};
  uint8_t tplain_[kMaxTimePlain]{};
  uint8_t tout_[ZSTD_COMPRESSBOUND(kMaxTimePlain)]{};
};
constexpr size_t Encoder::object_size() { return sizeof(Encoder); }

// ------------------------------------------------------------------ decoder
// State after reading. Version 2 distinguishes these three:
//   Ok        ... everything up to the trailer is present and every CRC matches
//   Truncated ... cut off midway (power loss etc.). Complete blocks before the cut are returned correctly
//   Corrupt   ... CRC mismatch or inconsistency. That block and later ones are not returned
// A version 1 file has no check data, so it is Ok if the structure can be read.
enum class Status { Ok, Truncated, Corrupt, IoError };   // IoError only in the stream decoder (read failure, cannot seek)

class Decoder {
 public:
  static size_t zstd_workspace_size() { return ZSTD_estimateDCtxSize(); }

  bool init(void* zstd_ws, size_t ws_size) {
    dctx_ = ZSTD_initStaticDCtx(zstd_ws, ws_size);
    return dctx_ != nullptr && ws_size >= zstd_workspace_size();
  }
  // Opens a whole file in memory. Reads versions 1 and 2.
  bool open(const uint8_t* data, size_t len) {
    data_ = data; len_ = len; status_ = Status::Corrupt;
    if (len < kFileHeader) return false;
    uint32_t hl = file_header_len(data);
    if (!hl || len < hl || !parse_file_header(data, info_)) return false;
    ver_ = info_.version;
    dtype_ = info_.dtype;
    status_ = Status::Ok;
    return true;
  }
  DType dtype() const { return dtype_; }
  int version() const { return ver_; }
  const FileInfo& info() const { return info_; }
  Status status() const { return status_; }   // result of the last scan_anomalies / decode_all

  // Reads only stream B and returns the anomalies as f(global index, raw 4-byte value). A is not decompressed.
  // Version 2 checks the header and B CRCs (A is not read, so corruption in A is not detected here).
  // Returns true for Ok or Truncated (with Truncated, all anomalies before the cut have been returned).
  template <class F>
  bool scan_anomalies(F&& f) {
    size_t off = info_.header_len;
    uint64_t base = 0;
    Walk w;
    while (next(off, w)) {
      if (!read_b(w.b)) return fail();
      for (uint32_t t = 0; t < w.b.nb; ++t) f(base + bpos_[t], bval_[t]);
      base += w.b.n;
      off = w.b.next;
    }
    return status_ != Status::Corrupt;
  }
  // Decodes everything. Writes raw 4-byte values to out and returns the point count.
  // SIZE_MAX if Corrupt. If Truncated, returns the points of the complete blocks before the cut (check status()).
  size_t decode_all(uint32_t* out, size_t cap) {
    size_t off = info_.header_len, total = 0;
    Walk w;
    while (next(off, w)) {
      const Blk& b = w.b;
      if (total + b.n > cap) { fail(); return SIZE_MAX; }
      if (!read_b(b) || !read_a(b)) { fail(); return SIZE_MAX; }
      uint32_t ia = 0, ib = 0, prev = 0;
      for (uint32_t p = 0; p < b.n; ++p) {
        if (ib < b.nb && bpos_[ib] == p) {
          out[total + p] = bval_[ib++];
        } else {
          prev += unzigzag(resid_[ia++]);
          out[total + p] = from_dom(prev, dtype_);
        }
      }
      total += b.n;
      off = b.next;
    }
    return status_ == Status::Corrupt ? SIZE_MAX : total;
  }

 private:
  struct Blk { uint32_t n, nb, la, lb, flags, crcA, crcB; size_t a, b, next; };
  struct Walk { Blk b; uint32_t nblocks = 0; uint64_t total = 0; uint32_t chain = 0; bool started = false; };
  bool fail() { status_ = Status::Corrupt; return false; }

  // Reads the next block. Returns false at the end, a cut or corruption, and sets status_.
  bool next(size_t off, Walk& w) {
    if (!w.started) { w = Walk{}; w.started = true; status_ = Status::Ok; }
    else { ++w.nblocks; w.total += w.b.n; }
    const size_t rem = len_ - off;
    if (ver_ == 1) {
      if (rem == 0) { status_ = Status::Ok; return false; }
      if (!header_v1(off, w.b)) return fail();
      return true;
    }
    // versions 2-5
    if (ver_ >= 5) {                                                     // skip extension records (checking their CRCs)
      size_t r = rem;
      while (r >= 4 && get_u32(data_ + off) == kExtMagic) {
        if (r < kExtHeader) { status_ = Status::Truncated; return false; }
        ExtHdr e;
        if (!parse_ext_header(data_ + off, e)) return fail();
        if (e.len > r - kExtHeader) { status_ = Status::Truncated; return false; }
        if (crc32c(0, data_ + off + kExtHeader, e.len) != e.crc) return fail();
        off += kExtHeader + e.len; r -= kExtHeader + e.len;
      }
      return next_block(off, w, r);
    }
    return next_block(off, w, rem);
  }
  bool next_block(size_t off, Walk& w, size_t rem) {
    if (rem == 0) { status_ = Status::Truncated; return false; }          // no trailer
    if (rem >= 4 && get_u32(data_ + off) == kTrailerMagic) {
      const uint32_t tl = trailer_len(ver_);
      if (rem < tl) { status_ = Status::Truncated; return false; }
      const uint8_t* t = data_ + off;
      uint64_t tot; std::memcpy(&tot, t + 8, 8);
      bool ok = rem == tl && get_u32(t + tl - 4) == crc32c(0, t, tl - 4) && get_u32(t + 4) == w.nblocks &&
                tot == w.total && get_u32(t + 16) == w.chain;
      status_ = ok ? Status::Ok : Status::Corrupt;
      return false;
    }
    const uint32_t hl = block_header_len(ver_);
    if (rem < hl) { status_ = Status::Truncated; return false; }
    const uint8_t* h = data_ + off;
    BlockHdr bh;
    if (!parse_block_header(h, ver_, bh)) return fail();
    if (ver_ >= 3 && bh.seq != w.nblocks) return fail();                  // block numbers must be consecutive
    Blk& b = w.b;
    b.n = bh.n; b.nb = bh.nb; b.la = bh.la; b.lb = bh.lb; b.flags = bh.flags; b.crcA = bh.crcA; b.crcB = bh.crcB;
    if (b.la > Encoder::kCapA || b.lb > Encoder::kCapB) return fail();
    b.a = off + hl;
    if (static_cast<uint64_t>(b.la) + b.lb > len_ - b.a) { status_ = Status::Truncated; return false; }
    b.b = b.a + b.la;
    b.next = b.b + b.lb;
    w.chain = crc32c(w.chain, h + hl - 4, 4);
    return true;
  }
  bool header_v1(size_t off, Blk& b) const {
    if (len_ - off < kBlockHeaderV1) return false;
    const uint8_t* h = data_ + off;
    b.n = get_u32(h); b.nb = get_u32(h + 4); b.la = get_u32(h + 8); b.lb = get_u32(h + 12); b.flags = get_u32(h + 16);
    if (b.n == 0 || b.n > kBlock || b.nb > b.n) return false;
    b.a = off + kBlockHeaderV1;
    if (b.la > len_ - b.a) return false;
    b.b = b.a + b.la;
    if (b.lb > len_ - b.b) return false;
    b.next = b.b + b.lb;
    return true;
  }
  bool unpack(const uint8_t* src, size_t n, bool stored, uint8_t* dst, size_t want) {
    if (stored) {
      if (n != want) return false;
      if (n) std::memcpy(dst, src, n);
      return true;
    }
    size_t z = ZSTD_decompressDCtx(dctx_, dst, want, src, n);
    return !ZSTD_isError(z) && z == want;
  }
  bool read_a(const Blk& b) {
    if (ver_ >= 2 && crc32c(0, data_ + b.a, b.la) != b.crcA) return false;
    uint32_t na = b.n - b.nb;
    if (!unpack(data_ + b.a, b.la, b.flags & 1, plain_, static_cast<size_t>(na) * 4)) return false;
    unshuffle4(plain_, na, resid_);
    return true;
  }
  bool read_b(const Blk& b) {
    if (ver_ >= 2 && crc32c(0, data_ + b.b, b.lb) != b.crcB) return false;
    if (b.nb == 0) return b.lb == 0;
    // B plaintext length depends on the varint lengths, so decompress up to the limit and check the real length
    size_t got;
    if (b.flags & 2) {
      if (b.lb > sizeof(plain_)) return false;
      std::memcpy(plain_, data_ + b.b, b.lb);
      got = b.lb;
    } else {
      got = ZSTD_decompressDCtx(dctx_, plain_, sizeof(plain_), data_ + b.b, b.lb);
      if (ZSTD_isError(got)) return false;
    }
    size_t q = 0;
    int64_t pos = -1;
    for (uint32_t t = 0; t < b.nb; ++t) {
      uint32_t g = 0; int sh = 0;
      for (;;) {
        if (q >= got || sh > 14) return false;
        uint8_t c = plain_[q++];
        g |= static_cast<uint32_t>(c & 0x7F) << sh;
        sh += 7;
        if (!(c & 0x80)) break;
      }
      pos += static_cast<int64_t>(g) + 1;
      if (pos >= b.n) return false;
      bpos_[t] = static_cast<uint32_t>(pos);
    }
    if (got - q != static_cast<size_t>(b.nb) * 4) return false;
    unshuffle4(plain_ + q, b.nb, bval_);
    return true;
  }

  ZSTD_DCtx* dctx_ = nullptr;
  const uint8_t* data_ = nullptr;
  size_t len_ = 0;
  DType dtype_ = DType::I32;
  int ver_ = 2;
  FileInfo info_{};
  Status status_ = Status::Ok;
  uint32_t resid_[kBlock]{};
  uint32_t bpos_[kBlock]{};
  uint32_t bval_[kBlock]{};
  uint8_t plain_[Encoder::kMaxB]{};
};

// ================================================================== stream decoder
// Reads without holding the whole file in memory. Same format as versions 1 / 2 (unchanged).
//
// Reader:
//   read(user, dst, n) ... reads up to n bytes. Returns less than n only at end of file. SIZE_MAX means an I/O error.
//   seek(user, off)    ... moves to an absolute offset (optional). If null, moves forward by reading (scan and full decode work;
//                        decode_range and jumping via the index need seek).
// Block index (BlockIndex):
//   Stores "block number -> file offset" in a caller-supplied uint64_t array. When the array is full it keeps every
//   other entry and doubles the spacing, so any file fits in fixed memory.
//   After thinning, it reaches the target block from the nearest index point by walking headers only (seeking past payloads).
//   Every version 2 block except the last has exactly 4,096 points, so sample number -> block number is a division
//   (the walk checks n == 4096 and reports Corrupt otherwise).
//   scan_anomalies / decode_blocks / build_index all build the index as a side effect.
//   A Truncated file without a trailer still gets an index up to the cut.
struct Reader {
  size_t (*read)(void* user, void* dst, size_t n) = nullptr;
  bool (*seek)(void* user, uint64_t off) = nullptr;
  void* user = nullptr;
};

struct BlockIndex {
  uint64_t* off = nullptr;   // caller's array (8 B x cap)
  uint32_t cap = 0;          // at least 2
  uint32_t count = 0;        // number of filled entries (entry e is the offset of block e << shift)
  uint32_t shift = 0;        // thinning level (spacing = 2^shift blocks)
  uint64_t nblocks = 0;      // blocks confirmed
  uint64_t total = 0;        // points confirmed
  uint32_t last_n = 0;       // points in the last block
  bool complete = false;     // walked correctly to the trailer (v2) or end of file (v1)
  void reset(uint64_t* buf, uint32_t c) { off = buf; cap = c; count = 0; shift = 0; nblocks = 0; total = 0; last_n = 0; complete = false; }
  void add(uint64_t blk, uint64_t pos) {
    if (blk & ((uint64_t(1) << shift) - 1)) return;
    if (count == cap) {                          // full: keep every other entry and double the spacing
      const uint32_t keep = (cap + 1) / 2;       // keep the even entries (= blocks at multiples of the new spacing)
      for (uint32_t i = 0; i < keep; ++i) off[i] = off[2 * i];
      count = keep;
      ++shift;
      if (blk & ((uint64_t(1) << shift) - 1)) return;
    }
    off[count++] = pos;
  }
};

// Corruption reason (stream decoder). Used as-is for corrupt_blocks[].reason in the CLI.
enum class Fail : uint8_t {
  None, HeaderCrc, HeaderInvalid, Sequence, ShortBlockNotLast, CrcA, CrcB, DecodeA, DecodeB,
  TrailerCrc, TrailerMismatch, ExtraBytes, BlockHeaderShort, FileHeader, ExtHeader, ExtCrc, ExtDecode
};
inline const char* fail_name(Fail f) {
  switch (f) {
    case Fail::None: return "none";
    case Fail::HeaderCrc: return "crcH_mismatch";
    case Fail::HeaderInvalid: return "header_invalid";
    case Fail::Sequence: return "sequence_mismatch";
    case Fail::ShortBlockNotLast: return "short_block_not_last";
    case Fail::CrcA: return "crcA_mismatch";
    case Fail::CrcB: return "crcB_mismatch";
    case Fail::DecodeA: return "decodeA_failed";
    case Fail::DecodeB: return "decodeB_failed";
    case Fail::TrailerCrc: return "trailer_crc_mismatch";
    case Fail::TrailerMismatch: return "trailer_count_mismatch";
    case Fail::ExtraBytes: return "extra_bytes_after_trailer";
    case Fail::BlockHeaderShort: return "block_header_short";
    case Fail::FileHeader: return "file_header_invalid";
    case Fail::ExtHeader: return "ext_header_invalid";
    case Fail::ExtCrc: return "ext_crc_mismatch";
    case Fail::ExtDecode: return "ext_decode_failed";
  }
  return "unknown";
}
// Only the payload is damaged (the header passed its CRC, so the lengths can be trusted and the block can be skipped)
inline bool fail_is_payload(Fail f) { return f == Fail::CrcA || f == Fail::CrcB || f == Fail::DecodeA || f == Fail::DecodeB; }
// Called when skipping a corrupt block and continuing (block: block number, base: first index, n: point count)
using CorruptHandler = void (*)(void* user, uint64_t block, uint64_t base, uint32_t n, Fail reason);
// Version 5 extension record as delivered to an ExtHandler (pointers are valid only during the call).
//   type kExtTime: seq = block number, n points, times[n] (Unix ns), outpos[n_out] (in-block positions of the order outliers)
//   type kExtSeal: seal parsed; offset = file offset of the seal record (the seal's SHA-256 covers bytes [0, offset))
struct ExtRec {
  uint8_t type = 0;
  uint32_t seq = 0, n = 0, n_out = 0;
  uint64_t offset = 0;
  const int64_t* times = nullptr;
  const uint32_t* outpos = nullptr;
  Seal seal{};
};
using ExtHandler = void (*)(void* user, const ExtRec& rec);

class StreamDecoder {
 public:
  static size_t zstd_workspace_size() { return ZSTD_estimateDCtxSize(); }

  bool init(void* zstd_ws, size_t ws_size) {
    dctx_ = ZSTD_initStaticDCtx(zstd_ws, ws_size);
    return dctx_ != nullptr && ws_size >= zstd_workspace_size();
  }
  // The Reader must be at the start of the file. Reads and checks the file header.
  bool open(Reader r) {
    r_ = r; pos_ = 0; status_ = Status::Corrupt; fail_ = Fail::FileHeader; fail_blk_ = 0;
    uint8_t h[kFileHeaderMax];
    size_t g = rd(h, kFileHeader);
    if (g == SIZE_MAX) { status_ = Status::IoError; return false; }
    if (g < kFileHeader) return false;
    uint32_t hl = file_header_len(h);
    if (!hl) return false;
    if (hl > kFileHeader) {
      size_t g2 = rd(h + kFileHeader, hl - kFileHeader);
      if (g2 == SIZE_MAX) { status_ = Status::IoError; return false; }
      if (g2 < hl - kFileHeader) return false;
    }
    if (!parse_file_header(h, info_)) return false;
    ver_ = info_.version;
    dtype_ = info_.dtype;
    if (ver_ >= 6) { Sha256 c; c.update(h, hl); c.final(hhdr_); }   // H_-1
    status_ = Status::Ok; fail_ = Fail::None;
    return true;
  }
  DType dtype() const { return dtype_; }
  int version() const { return ver_; }
  const FileInfo& info() const { return info_; }
  Status status() const { return status_; }
  // Version 6 hash chain. With set_chain_check(true), decode_blocks recomputes H_i over every byte it reads and compares
  // it with the link in the next block header and with the trailer. In tolerant mode it reads (instead of skipping) the
  // payload of a damaged block so that the chain can go on past it.
  //   chain_checked() ... the chain was followed (version 6, decode_blocks, chain check on)
  //   chain_complete() ... it was followed to a valid trailer (the whole file is covered)
  //   chain_first_bad() ... -2: no mismatch found, -1: the file header changed, i: block i changed (first one)
  //   chain_head() ... the recomputed head (H of the last block read)
  void set_chain_check(bool on) { chain_on_ = on; }
  bool chain_checked() const { return chain_ran_; }
  bool chain_complete() const { return chain_done_; }
  int64_t chain_first_bad() const { return chain_bad_; }
  uint64_t chain_blocks() const { return chain_nb_; }
  const uint8_t* chain_head() const { return chain_h_; }
  const uint8_t* trailer_head() const { return trailer_ + 20; }   // version 6, after a walk that reached the trailer
  // Reason and block number of the last corruption (for trailer reasons, the block count = trailer position)
  Fail fail_reason() const { return fail_; }
  uint64_t fail_block() const { return fail_blk_; }
  // Tolerant mode: with a handler set, the walk functions (scan / scan_blocks / decode_blocks / build_index)
  // skip v2/v3 blocks whose payload alone is damaged and continue (needs seek). If anything was skipped, the final
  // status() is Corrupt; end_status() tells the state of the end itself (Ok / Truncated).
  void set_corrupt_handler(CorruptHandler h, void* user) { on_corrupt_ = h; on_corrupt_user_ = user; }
  // scan / scan_blocks also read A and check only crcA (no decompression; v2/v3; off by default = skip A)
  void set_verify_a(bool on) { verify_a_ = on; }
  // Version 5: called for every extension record met while reading (time records come just before their block).
  // Records are always read and their CRCs checked, with or without a handler.
  void set_ext_handler(ExtHandler h, void* user) { on_ext_ = h; on_ext_user_ = user; }
  Status end_status() const { return end_status_; }
  uint64_t skipped_blocks() const { return skipped_; }
  // whether a valid trailer was read, and its total point count
  bool trailer_ok() const { return trailer_ok_; }
  uint64_t trailer_total() const { return trailer_total_; }

  // Anomaly list. Reads only headers and B; A is skipped by seek (or read and discarded).
  // f(global index, raw 4-byte value). Passing idx also builds the block index.
  template <class F>
  bool scan_anomalies(F&& f, BlockIndex* idx = nullptr) {
    return scan(f, [](uint64_t, const BlockHdr&) {}, idx);
  }
  // Anomaly list and block headers (with mainline statistics and step info for v3) in one pass. A is not decompressed.
  //   on_anomaly(global index, raw value), on_block(first index of the block, BlockHdr)
  template <class F, class G>
  bool scan(F&& on_anomaly, G&& on_block, BlockIndex* idx = nullptr) {
    return walk(idx, /*want_a=*/false, /*want_b=*/true, [&](uint64_t base) {
      for (uint32_t t = 0; t < b_.nb; ++t) on_anomaly(base + bpos_[t], bval_[t]);
      on_block(base, b_);
    });
  }
  // Full decode, block by block. Calls f(first index, values, count <= 4096) per block.
  // The values passed have passed that block's CRC. Whole-file integrity (trailer) is known at the end from status().
  template <class F>
  bool decode_blocks(F&& f, BlockIndex* idx = nullptr) {
    return walk(idx, true, true, [&](uint64_t base) {
      merge();
      f(base, blk_, b_.n);
    });
  }
  // Builds the index by walking headers only (reads neither A nor B; checks only header CRCs).
  bool build_index(BlockIndex& idx) {
    return walk(&idx, false, false, [](uint64_t) {});
  }
  // Returns block headers (with statistics for v3) by walking headers only. Reads neither A nor B.
  template <class G>
  bool scan_blocks(G&& on_block, BlockIndex* idx = nullptr) {
    return walk(idx, false, false, [&](uint64_t base) { on_block(base, b_); });
  }

  // Decodes [start, start+count) into out and returns the points written (nothing past the end of the data).
  // Checks crcH / crcA / crcB of the blocks involved; SIZE_MAX on corruption (status() == Corrupt).
  // If the range reaches the end of the data: Ok if a trailer follows, Truncated if it is cut off.
  // idx is optional (without it, headers are walked from the start). Needs seek.
  size_t decode_range(uint64_t start, size_t count, uint32_t* out, const BlockIndex* idx = nullptr, uint8_t* is_b = nullptr) {
    if (!r_.seek) { status_ = Status::IoError; return SIZE_MAX; }
    status_ = Status::Ok; fail_ = Fail::None;
    if (count == 0) return 0;
    const uint64_t first = start / kBlock;
    // starting point: the nearest index point <= first if there is an index, otherwise the first block
    uint64_t blk = 0, at = info_.header_len;
    if (idx && idx->count) {
      uint64_t e = std::min<uint64_t>(first >> idx->shift, idx->count - 1);
      blk = e << idx->shift;
      at = idx->off[e];
    }
    if (!seek_to(at)) return SIZE_MAX;
    size_t done = 0;
    for (;;) {
      cur_blk_ = blk;
      int h = read_header();                    // 1: block, 0: end (status_ set), -1: corrupt/IO
      if (h < 0) return SIZE_MAX;
      if (h == 0) return done;
      if (ver_ >= 3 && b_.seq != blk) { fail(Fail::Sequence); return SIZE_MAX; }   // check that the index and the actual block agree
      const uint64_t base = blk * kBlock;
      if (base + b_.n <= start) {               // not there yet: skip the payload
        if (!skip(static_cast<uint64_t>(b_.la) + b_.lb)) return trunc_or_io(done);
      } else {
        int a = read_a(), bb = (a > 0) ? read_b() : a;
        if (a <= 0 || bb <= 0) return (a < 0 || bb < 0) ? SIZE_MAX : trunc_or_io(done);
        merge();
        uint64_t lo = std::max<uint64_t>(start, base), hi = std::min<uint64_t>(start + count, base + b_.n);
        std::memcpy(out + (lo - start), blk_ + (lo - base), static_cast<size_t>(hi - lo) * 4);
        if (is_b) {
          std::memset(is_b + (lo - start), 0, static_cast<size_t>(hi - lo));
          for (uint32_t t = 0; t < b_.nb; ++t) {
            uint64_t gi = base + bpos_[t];
            if (gi >= lo && gi < hi) is_b[gi - start] = 1;
          }
        }
        done = static_cast<size_t>(hi - start);
        if (hi == start + count) return done;
      }
      if (b_.n != kBlock) {                     // after the last block must come the end
        cur_blk_ = blk + 1;
        int t = read_header();
        if (t != 0) { if (t > 0) fail(Fail::ShortBlockNotLast); return t < 0 || t > 0 ? SIZE_MAX : done; }
        return done;
      }
      ++blk;
    }
  }

 private:

  // ---- I/O
  size_t rd(void* dst, size_t n) {              // less than n means end of file
    uint8_t* p = static_cast<uint8_t*>(dst);
    size_t got = 0;
    while (got < n) {
      size_t r = r_.read(r_.user, p + got, n - got);
      if (r == SIZE_MAX) return SIZE_MAX;
      if (r == 0) break;
      got += r;
    }
    pos_ += got;
    return got;
  }
  bool seek_to(uint64_t off) {
    if (!r_.seek || !r_.seek(r_.user, off)) { status_ = Status::IoError; return false; }
    pos_ = off;
    return true;
  }
  // Moves forward. Uses seek if available (seek succeeds even past the end, so a cut shows up at the next read).
  bool skip(uint64_t n) {
    if (n == 0) return true;
    if (r_.seek) return seek_to(pos_ + n);
    while (n) {
      size_t c = static_cast<size_t>(std::min<uint64_t>(n, sizeof comp_));
      size_t g = rd(comp_, c);
      if (g == SIZE_MAX) { status_ = Status::IoError; return false; }
      if (g < c) { status_ = Status::Truncated; return false; }
      n -= g;
    }
    return true;
  }
  bool fail(Fail r) { status_ = Status::Corrupt; fail_ = r; fail_blk_ = cur_blk_; return false; }
  size_t trunc_or_io(size_t done) { return status_ == Status::IoError || status_ == Status::Corrupt ? SIZE_MAX : (status_ = Status::Truncated, done); }

  // Reads a header. 1: block (in b_), 0: end (status_ = Ok/Truncated/Corrupt), -1: corrupt or IO
  int read_header() {
    if (ver_ >= 5) return read_header_v5();
    blk_pos_ = pos_;
    uint8_t h[kBlockHeaderV6];
    const size_t hl = block_header_len(ver_);
    size_t g = rd(h, hl);
    if (g == SIZE_MAX) { status_ = Status::IoError; return -1; }
    if (ver_ == 1) {
      if (g == 0) { status_ = Status::Ok; return 0; }
      if (g < hl) { fail(Fail::BlockHeaderShort); return -1; }
    } else {
      if (g == 0) { status_ = Status::Truncated; return 0; }
      if (g >= 4 && get_u32(h) == kTrailerMagic) {
        trailer_seen_ = true;
        if (g < kTrailer) { status_ = Status::Truncated; return 0; }
        if (g > kTrailer) { fail(Fail::ExtraBytes); return -1; }   // extra bytes after the trailer
        std::memcpy(trailer_, h, kTrailer);
        if (get_u32(h + 20) != crc32c(0, h, 20)) { fail(Fail::TrailerCrc); return -1; }
        status_ = Status::Ok;
        return 0;
      }
      if (g < hl) { status_ = Status::Truncated; return 0; }
    }
    if (ver_ >= 2 && get_u32(h + hl - 4) != crc32c(0, h, hl - 4)) { fail(Fail::HeaderCrc); return -1; }
    if (!parse_block_header(h, ver_, b_) || b_.la > Encoder::kCapA || b_.lb > Encoder::kCapB) { fail(Fail::HeaderInvalid); return -1; }
    last_crch_ = b_.crcH;
    return 1;
  }
  // Version 5: extension records may come before a block header or the trailer. Reads the magic first so that
  // nothing past a record is consumed.
  int read_header_v5() {
    uint8_t h[kBlockHeaderV6];
    const size_t hl = block_header_len(ver_);
    for (;;) {
      const uint64_t at = pos_;
      size_t g = rd(h, 4);
      if (g == SIZE_MAX) { status_ = Status::IoError; return -1; }
      if (g < 4) { status_ = Status::Truncated; return 0; }
      const uint32_t m = get_u32(h);
      if (m == kTrailerMagic) {
        trailer_seen_ = true;
        const uint32_t tl = trailer_len(ver_);
        std::memcpy(trailer_, h, 4);
        g = rd(trailer_ + 4, tl - 4);
        if (g == SIZE_MAX) { status_ = Status::IoError; return -1; }
        if (g < tl - 4) { status_ = Status::Truncated; return 0; }
        uint8_t extra;
        const size_t x = rd(&extra, 1);
        if (x == SIZE_MAX) { status_ = Status::IoError; return -1; }
        if (x == 1) { fail(Fail::ExtraBytes); return -1; }
        if (get_u32(trailer_ + tl - 4) != crc32c(0, trailer_, tl - 4)) { fail(Fail::TrailerCrc); return -1; }
        status_ = Status::Ok;
        return 0;
      }
      if (m == kExtMagic) {
        g = rd(h + 4, kExtHeader - 4);
        if (g == SIZE_MAX) { status_ = Status::IoError; return -1; }
        if (g < kExtHeader - 4) { status_ = Status::Truncated; return 0; }
        ExtHdr e;
        if (!parse_ext_header(h, e) || e.len > sizeof ext_comp_) { fail(Fail::ExtHeader); return -1; }
        g = rd(ext_comp_, e.len);
        if (g == SIZE_MAX) { status_ = Status::IoError; return -1; }
        if (g < e.len) { status_ = Status::Truncated; return 0; }
        if (chain_act_ && e.type == kExtTime) { chain_ctx_.update(h, kExtHeader); chain_ctx_.update(ext_comp_, e.len); }
        if (crc32c(0, ext_comp_, e.len) != e.crc) { fail(Fail::ExtCrc); return -1; }
        if (on_ext_ && !deliver_ext(e, at)) { fail(Fail::ExtDecode); return -1; }
        continue;
      }
      blk_pos_ = at;
      g = rd(h + 4, hl - 4);
      if (g == SIZE_MAX) { status_ = Status::IoError; return -1; }
      if (g < hl - 4) { status_ = Status::Truncated; return 0; }
      if (get_u32(h + hl - 4) != crc32c(0, h, hl - 4)) { fail(Fail::HeaderCrc); return -1; }
      if (!parse_block_header(h, ver_, b_) || b_.la > Encoder::kCapA || b_.lb > Encoder::kCapB) { fail(Fail::HeaderInvalid); return -1; }
      last_crch_ = b_.crcH;
      if (chain_act_) {
        // the link must be H of the previous block (H_-1 for block 0); otherwise the previous block (or the file header) changed
        if (std::memcmp(b_.link, chain_h_, kLinkLen) != 0 && chain_bad_ == -2) chain_bad_ = static_cast<int64_t>(cur_blk_) - 1;
        chain_ctx_.update(h, hl);
      }
      return 1;
    }
  }
  bool deliver_ext(const ExtHdr& e, uint64_t at) {
    ExtRec r;
    r.type = e.type; r.seq = e.seq; r.n = e.n; r.n_out = e.n_out; r.offset = at;
    if (e.type == kExtSeal) {
      if (!parse_seal(ext_comp_, e.len, r.seal)) return false;
    } else {
      size_t got;
      if (e.flags & 1) {
        if (e.len > sizeof ext_plain_) return false;
        std::memcpy(ext_plain_, ext_comp_, e.len);
        got = e.len;
      } else {
        got = ZSTD_decompressDCtx(dctx_, ext_plain_, sizeof ext_plain_, ext_comp_, e.len);
        if (ZSTD_isError(got)) return false;
      }
      if (!parse_time_plain(ext_plain_, got, e.n, e.n_out, ext_t_, ext_pos_)) return false;
      r.times = ext_t_; r.outpos = ext_pos_;
    }
    on_ext_(on_ext_user_, r);
    return true;
  }
  // Reads the payload into comp_. 1: ok, 0: cut (status_=Truncated), -1: IO
  int read_payload(uint32_t len) {
    size_t g = rd(comp_, len);
    if (g == SIZE_MAX) { status_ = Status::IoError; return -1; }
    if (g < len) { status_ = Status::Truncated; return 0; }
    return 1;
  }
  int read_a() {   // 1 / 0 (cut) / -1 (corrupt, IO)
    int r = read_payload(b_.la);
    if (r <= 0) return r;
    if (chain_act_) chain_ctx_.update(comp_, b_.la);
    if (ver_ >= 2 && crc32c(0, comp_, b_.la) != b_.crcA) { fail(Fail::CrcA); return -1; }
    const uint32_t na = b_.n - b_.nb;
    const size_t want = static_cast<size_t>(na) * 4;
    if (b_.flags & 1) {
      if (b_.la != want) { fail(Fail::DecodeA); return -1; }
      if (want) std::memcpy(plain_, comp_, want);
    } else {
      size_t z = ZSTD_decompressDCtx(dctx_, plain_, want, comp_, b_.la);
      if (ZSTD_isError(z) || z != want) { fail(Fail::DecodeA); return -1; }
    }
    unshuffle4(plain_, na, resid_);
    return 1;
  }
  int read_b() {
    int r = read_payload(b_.lb);
    if (r <= 0) return r;
    if (chain_act_) chain_ctx_.update(comp_, b_.lb);
    if (ver_ >= 2 && crc32c(0, comp_, b_.lb) != b_.crcB) { fail(Fail::CrcB); return -1; }
    if (b_.nb == 0) { if (b_.lb != 0) { fail(Fail::DecodeB); return -1; } return 1; }
    size_t got;
    if (b_.flags & 2) {
      if (b_.lb > sizeof(plain_)) { fail(Fail::DecodeB); return -1; }
      std::memcpy(plain_, comp_, b_.lb);
      got = b_.lb;
    } else {
      got = ZSTD_decompressDCtx(dctx_, plain_, sizeof(plain_), comp_, b_.lb);
      if (ZSTD_isError(got)) { fail(Fail::DecodeB); return -1; }
    }
    size_t q = 0;
    int64_t pos = -1;
    for (uint32_t t = 0; t < b_.nb; ++t) {
      uint32_t g = 0; int sh = 0;
      for (;;) {
        if (q >= got || sh > 14) { fail(Fail::DecodeB); return -1; }
        uint8_t c = plain_[q++];
        g |= static_cast<uint32_t>(c & 0x7F) << sh;
        sh += 7;
        if (!(c & 0x80)) break;
      }
      pos += static_cast<int64_t>(g) + 1;
      if (pos >= b_.n) { fail(Fail::DecodeB); return -1; }
      bpos_[t] = static_cast<uint32_t>(pos);
    }
    if (got - q != static_cast<size_t>(b_.nb) * 4) { fail(Fail::DecodeB); return -1; }
    unshuffle4(plain_ + q, b_.nb, bval_);
    return 1;
  }
  void merge() {
    uint32_t ia = 0, ib = 0, prev = 0;
    for (uint32_t p = 0; p < b_.n; ++p) {
      if (ib < b_.nb && bpos_[ib] == p) {
        blk_[p] = bval_[ib++];
      } else {
        prev += unzigzag(resid_[ia++]);
        blk_[p] = from_dom(prev, dtype_);
      }
    }
  }

  // Common walk over all blocks from the start. on_block(base) is called after each block is read.
  template <class G>
  bool walk(BlockIndex* idx, bool want_a, bool want_b, G&& on_block) {
    if (!seek_or_rewind()) return false;
    if (idx) idx->reset(idx->off, idx->cap);
    uint64_t nblocks = 0, total = 0;
    uint32_t chain = 0, prev_n = kBlock;
    uint64_t last_here = 0;
    bool last_skipped = false;   // the previous block's payload end was skipped by seek (not yet confirmed to exist)
    bool had_corrupt = false;
    trailer_seen_ = false; trailer_ok_ = false; trailer_total_ = 0;
    fail_ = Fail::None; skipped_ = 0; end_status_ = Status::Ok;
    // version 6 chain: followed only when every byte is read (full decode)
    chain_act_ = chain_on_ && ver_ >= 6 && want_a && want_b;
    chain_ran_ = chain_act_; chain_done_ = false; chain_bad_ = -2; chain_nb_ = 0;
    if (chain_act_) { std::memcpy(chain_h_, hhdr_, 32); chain_ctx_.reset(); chain_ctx_.update(chain_h_, 32); }
    // whether payload corruption can be skipped (tolerant mode, v2/v3, seek available, header CRC passed)
    // a_failed: payload A was damaged, so B has not been read yet (read it for the chain instead of seeking past it)
    auto tolerate = [&](uint64_t here, uint64_t nb, uint64_t tot, bool a_failed) -> bool {
      if (!on_corrupt_ || ver_ < 2 || !r_.seek || !fail_is_payload(fail_)) return false;
      on_corrupt_(on_corrupt_user_, nb, tot, b_.n, fail_);
      (void)here;
      if (chain_act_ && a_failed) {
        const int r = read_payload(b_.lb);
        if (r < 0) return false;
        if (r > 0) chain_ctx_.update(comp_, b_.lb);
        else if (!seek_to(blk_pos_ + block_header_len(ver_) + b_.la + b_.lb)) return false;
      } else if (!seek_to(blk_pos_ + block_header_len(ver_) + b_.la + b_.lb)) return false;
      status_ = Status::Ok;
      had_corrupt = true;
      ++skipped_;
      return true;
    };
    for (;;) {
      const uint64_t here = pos_;
      cur_blk_ = nblocks;
      int h = read_header();
      if (h < 0) return false;
      if (h == 0) {
        // seek succeeds even past the end, so when the file ends without a trailer, read 1 byte to confirm the previous
        // block's last byte really exists. If not, that block was cut off and is not counted.
        if (status_ == Status::Truncated && last_skipped && nblocks > 0 && pos_ > last_here) {
          uint8_t one;
          if (!seek_to(pos_ - 1)) return false;
          size_t g = rd(&one, 1);
          if (g == SIZE_MAX) { status_ = Status::IoError; return false; }
          status_ = Status::Truncated;
          if (g == 0) {
            --nblocks; total -= prev_n;
            if (idx) {
              if (idx->count && idx->off[idx->count - 1] == last_here) --idx->count;
              idx->nblocks = nblocks; idx->total = total; idx->last_n = kBlock;
            }
          }
        }
        break;
      }
      if (prev_n != kBlock) return fail(Fail::ShortBlockNotLast);    // a block with fewer than 4,096 points is followed by more data
      if (ver_ >= 3 && b_.seq != nblocks) return fail(Fail::Sequence);   // block numbers must be consecutive
      if (idx) idx->add(nblocks, here);
      if (ver_ >= 2) chain = crc32c(chain, &last_crch_, 4);
      bool skipped_tail = false, bad = false;
      if (want_a) {
        int a = read_a();
        if (a < 0) { if (!tolerate(here, nblocks, total, true)) return false; bad = true; skipped_tail = true; }
        else if (a == 0) break;
      } else if (verify_a_ && ver_ >= 2) {
        int a = read_payload(b_.la);
        if (a < 0) return false;
        if (a == 0) break;
        if (crc32c(0, comp_, b_.la) != b_.crcA) { fail(Fail::CrcA); if (!tolerate(here, nblocks, total, true)) return false; bad = true; skipped_tail = true; }
      } else { if (!skip(b_.la)) { if (status_ == Status::Truncated) break; return false; } skipped_tail = b_.la > 0 && r_.seek; }
      if (!bad) {
        if (want_b) {
          int b = read_b();
          if (b < 0) { if (!tolerate(here, nblocks, total, false)) return false; bad = true; skipped_tail = true; }
          else if (b == 0) break;
          else skipped_tail = skipped_tail && b_.lb == 0;
        } else { if (!skip(b_.lb)) { if (status_ == Status::Truncated) break; return false; } skipped_tail = skipped_tail || (b_.lb > 0 && r_.seek); }
      }
      last_here = here;
      last_skipped = skipped_tail;
      if (chain_act_) {                          // H_i = SHA-256(H_(i-1) || time record || block || crcH_i)
        uint8_t c4[4]; put_u32(c4, b_.crcH);
        chain_ctx_.update(c4, 4);
        chain_ctx_.final(chain_h_);
        chain_ctx_.reset(); chain_ctx_.update(chain_h_, 32);
        ++chain_nb_;
      }
      if (!bad) on_block(total);
      prev_n = b_.n;
      ++nblocks;
      total += b_.n;
      if (idx) { idx->nblocks = nblocks; idx->total = total; idx->last_n = b_.n; }
    }
    // end check (v2: compare the trailer contents)
    if (ver_ >= 2 && status_ == Status::Ok) {
      if (chain_act_) {                          // the trailer holds the head: H of the last block
        if (std::memcmp(trailer_ + 20, chain_h_, 32) != 0 && chain_bad_ == -2) chain_bad_ = static_cast<int64_t>(nblocks) - 1;
        chain_done_ = true;
      }
      uint64_t tot; std::memcpy(&tot, trailer_ + 8, 8);
      if (get_u32(trailer_ + 4) != nblocks || tot != total || get_u32(trailer_ + 16) != chain) return fail(Fail::TrailerMismatch);
      trailer_ok_ = true; trailer_total_ = tot;
    }
    end_status_ = status_;
    if (idx) idx->complete = status_ == Status::Ok && !had_corrupt;
    const bool ended = status_ == Status::Ok || status_ == Status::Truncated;
    if (had_corrupt && ended) status_ = Status::Corrupt;
    return ended;   // true if the walk reached the end, even when tolerant mode skipped blocks (status() is Corrupt)
  }
  bool seek_or_rewind() {
    if (pos_ == info_.header_len) return true;     // right after open
    return seek_to(info_.header_len);
  }

  ZSTD_DCtx* dctx_ = nullptr;
  Reader r_{};
  uint64_t pos_ = 0;
  DType dtype_ = DType::I32;
  int ver_ = 2;
  Status status_ = Status::Ok;
  FileInfo info_{};
  BlockHdr b_{};
  bool trailer_seen_ = false;
  bool trailer_ok_ = false;
  uint64_t trailer_total_ = 0;
  Status end_status_ = Status::Ok;
  Fail fail_ = Fail::None;
  uint64_t fail_blk_ = 0, cur_blk_ = 0, skipped_ = 0;
  CorruptHandler on_corrupt_ = nullptr;
  bool verify_a_ = false;
  void* on_corrupt_user_ = nullptr;
  uint32_t last_crch_ = 0;
  uint8_t trailer_[kTrailerV6]{};
  // version 6 chain
  bool chain_on_ = false, chain_act_ = false, chain_ran_ = false, chain_done_ = false;
  int64_t chain_bad_ = -2;
  uint64_t chain_nb_ = 0;
  uint8_t hhdr_[32]{}, chain_h_[32]{};
  Sha256 chain_ctx_{};
  uint64_t blk_pos_ = 0;
  ExtHandler on_ext_ = nullptr;
  void* on_ext_user_ = nullptr;
  uint8_t ext_comp_[ZSTD_COMPRESSBOUND(kMaxTimePlain)]{};
  uint8_t ext_plain_[kMaxTimePlain]{};
  int64_t ext_t_[kBlock]{};
  uint32_t ext_pos_[kBlock]{};
  uint32_t resid_[kBlock]{};
  uint32_t bpos_[kBlock]{};
  uint32_t bval_[kBlock]{};
  uint32_t blk_[kBlock]{};
  uint8_t comp_[Encoder::kCapB]{};
  uint8_t plain_[Encoder::kMaxB]{};
};

}  // namespace splog
