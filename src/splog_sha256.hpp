// splog_sha256.hpp - SHA-256 (FIPS 180-4), streaming, no allocation, no dependencies.
// Used by format v5 seals: the seal record holds the SHA-256 of every file byte before it.
//
// (日本語)
// splog_sha256.hpp — SHA-256（FIPS 180-4）。逐次入力、確保なし、依存なし。
// 形式 v5 の封印で使う（封印レコードには、それより前のファイルの全バイトの SHA-256 を入れる）。
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

// x86-64: the SHA extensions (Intel since Goldmont / Ice Lake, AMD since Zen) are used when the CPU has them,
// checked once at run time; otherwise the portable code below. Both give the same digest.
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(SPLOG_NO_SHANI)
#define SPLOG_SHANI 1
#include <immintrin.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define SPLOG_SHANI_TARGET
#else
#include <cpuid.h>
#define SPLOG_SHANI_TARGET __attribute__((target("sha,sse4.1,ssse3")))
#endif
#endif

namespace splog {

namespace sha256_detail {
alignas(16) static const uint32_t K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
#ifdef SPLOG_SHANI
inline bool cpu_has_shani() {
#if defined(_MSC_VER) && !defined(__clang__)
  int r[4];
  __cpuid(r, 0); if (r[0] < 7) return false;
  __cpuid(r, 1); const bool ok1 = (r[2] & (1 << 9)) && (r[2] & (1 << 19));   // SSSE3, SSE4.1
  __cpuidex(r, 7, 0); return ok1 && (r[1] & (1 << 29));                        // SHA
#else
  unsigned a, b, c, d;
  if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & (1u << 9)) || !(c & (1u << 19))) return false;
  if (__get_cpuid_max(0, nullptr) < 7) return false;
  __cpuid_count(7, 0, a, b, c, d);
  return (b & (1u << 29)) != 0;
#endif
}
inline bool use_shani() {
  static const bool v = cpu_has_shani();
  return v;
}
// n 64-byte blocks with the SHA extensions. state is h0..h7.
SPLOG_SHANI_TARGET inline void blocks_shani(uint32_t state[8], const uint8_t* p, size_t n) {
  const __m128i MASK = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
  __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state));
  __m128i s1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state + 4));
  tmp = _mm_shuffle_epi32(tmp, 0xB1);                 // CDAB
  s1 = _mm_shuffle_epi32(s1, 0x1B);                   // EFGH
  __m128i s0 = _mm_alignr_epi8(tmp, s1, 8);           // ABEF
  s1 = _mm_blend_epi16(s1, tmp, 0xF0);                // CDGH
  for (; n; --n, p += 64) {
    const __m128i abef = s0, cdgh = s1;
    __m128i w[4];
    for (int i = 0; i < 4; ++i) w[i] = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16 * i)), MASK);
    for (int i = 0; i < 16; ++i) {                     // rounds 4i .. 4i+3
      __m128i m = _mm_add_epi32(w[i & 3], _mm_load_si128(reinterpret_cast<const __m128i*>(K + 4 * i)));
      s1 = _mm_sha256rnds2_epu32(s1, s0, m);
      m = _mm_shuffle_epi32(m, 0x0E);
      s0 = _mm_sha256rnds2_epu32(s0, s1, m);
      if (i < 12) {                                    // message words 4(i+4) .. 4(i+4)+3
        __m128i t = _mm_sha256msg1_epu32(w[i & 3], w[(i + 1) & 3]);
        t = _mm_add_epi32(t, _mm_alignr_epi8(w[(i + 3) & 3], w[(i + 2) & 3], 4));
        w[i & 3] = _mm_sha256msg2_epu32(t, w[(i + 3) & 3]);
      }
    }
    s0 = _mm_add_epi32(s0, abef);
    s1 = _mm_add_epi32(s1, cdgh);
  }
  tmp = _mm_shuffle_epi32(s0, 0x1B);                  // FEBA
  s1 = _mm_shuffle_epi32(s1, 0xB1);                   // DCHG
  s0 = _mm_blend_epi16(tmp, s1, 0xF0);                // DCBA
  s1 = _mm_alignr_epi8(s1, tmp, 8);                   // HGFE
  _mm_storeu_si128(reinterpret_cast<__m128i*>(state), s0);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(state + 4), s1);
}
#endif
}  // namespace sha256_detail

class Sha256 {
 public:
  Sha256() { reset(); }
  void reset() {
    static const uint32_t iv[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    std::memcpy(h_, iv, sizeof h_);
    len_ = 0; nbuf_ = 0;
  }
  void update(const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    len_ += n;
    if (nbuf_) {
      size_t k = 64 - nbuf_ < n ? 64 - nbuf_ : n;
      std::memcpy(buf_ + nbuf_, p, k);
      nbuf_ += k; p += k; n -= k;
      if (nbuf_ == 64) { blocks(buf_, 1); nbuf_ = 0; }
    }
    if (n >= 64) { blocks(p, n / 64); p += n & ~size_t(63); n &= 63; }
    if (n) { std::memcpy(buf_, p, n); nbuf_ = n; }
  }
  void final(uint8_t out[32]) {
    const uint64_t bits = len_ * 8;
    const uint8_t one = 0x80, zero = 0;
    update(&one, 1);
    while (nbuf_ != 56) update(&zero, 1);
    uint8_t L[8];
    for (int i = 0; i < 8; ++i) L[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
    update(L, 8);
    for (int i = 0; i < 8; ++i)
      for (int j = 0; j < 4; ++j) out[4 * i + j] = static_cast<uint8_t>(h_[i] >> (24 - 8 * j));
  }
  static std::string hex(const uint8_t d[32]) {
    static const char* x = "0123456789abcdef";
    std::string s(64, '0');
    for (int i = 0; i < 32; ++i) { s[2 * i] = x[d[i] >> 4]; s[2 * i + 1] = x[d[i] & 15]; }
    return s;
  }

 private:
  static uint32_t rotr(uint32_t v, int s) { return (v >> s) | (v << (32 - s)); }
  void blocks(const uint8_t* p, size_t n) {
#ifdef SPLOG_SHANI
    if (sha256_detail::use_shani()) { sha256_detail::blocks_shani(h_, p, n); return; }
#endif
    for (; n; --n, p += 64) block(p);
  }
  void block(const uint8_t* p) {
    const uint32_t* K = sha256_detail::K;
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t(p[4 * i]) << 24) | (uint32_t(p[4 * i + 1]) << 16) | (uint32_t(p[4 * i + 2]) << 8) | uint32_t(p[4 * i + 3]);
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ (~e & g);
      uint32_t t1 = h + S1 + ch + K[i] + w[i];
      uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = S0 + mj;
      h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
  }
  uint32_t h_[8];
  uint64_t len_;
  uint8_t buf_[64];
  size_t nbuf_;
};

}  // namespace splog
