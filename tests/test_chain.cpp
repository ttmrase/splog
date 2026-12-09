// test_chain.cpp - format v6 core tests (also run under ASan/UBSan)
//  1. no heap allocation after init while encoding a v6 file (chain + time records + seal v2 + signature + series)
//  2. round trip with both decoders; the chain is followed to the trailer and matches the encoder's head
//  3. a block edited with every CRC fixed: the chain names that block; an edited file header: the chain says so
//  4. a payload damaged without fixing CRCs (tolerant mode): the chain still names that block
//  5. Ed25519 (Monocypher) against RFC 8032 test vectors 1 and 2; seal hash signature round trip
//
// (日本語)
// test_chain.cpp — 形式 v6 のコアのテスト（ASan/UBSan でも回す）
//  1. init 後はヒープ確保なしで v6（連鎖・時刻・封印 v2・署名・連番）を書ける
//  2. 両デコーダで往復一致、連鎖はトレーラまでたどれて符号化側の先頭と一致
//  3. CRC を全部直したブロック改竄は連鎖がそのブロックを指す。ヘッダ改竄はヘッダと言う
//  4. CRC を直さないペイロード破損（寛容モード）でも連鎖がそのブロックを指す
//  5. Ed25519（Monocypher）を RFC 8032 のテストベクタ 1・2 で確認、封印ハッシュの署名往復
#include "splog.hpp"
#include "splog_io.hpp"
#include "splog_sign.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <random>
#include <string>
#include <vector>

using namespace splog;

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"   // the replaced operator new uses malloc
#endif
static std::atomic<long> g_allocs{0};
void* operator new(size_t n) { ++g_allocs; if (void* p = std::malloc(n ? n : 1)) return p; throw std::bad_alloc(); }
void* operator new[](size_t n) { ++g_allocs; if (void* p = std::malloc(n ? n : 1)) return p; throw std::bad_alloc(); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { ++g_fail; std::printf("FAIL %s:%d ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

// fixed output buffer (no allocation while writing)
static uint8_t g_out[8 << 20];
static size_t g_len = 0;
static bool buf_write(void*, const void* p, size_t n) {
  if (g_len + n > sizeof g_out) return false;
  std::memcpy(g_out + g_len, p, n); g_len += n;
  return true;
}
struct MemSrc {
  const uint8_t* p; size_t n, pos = 0;
  static size_t read(void* u, void* dst, size_t k) { auto* m = static_cast<MemSrc*>(u); size_t r = std::min(k, m->n - std::min(m->pos, m->n)); std::memcpy(dst, m->p + m->pos, r); m->pos += r; return r; }
  static bool seek(void* u, uint64_t off) { static_cast<MemSrc*>(u)->pos = static_cast<size_t>(off); return true; }
  Reader reader() { return Reader{read, seek, this}; }
};
static bool unhex(const char* s, uint8_t* out, size_t n) { return splog_sign::unhex(s, out, n); }

static uint64_t g_ws[(1 << 20) / 8];
static uint64_t g_dws[(256 << 10) / 8];
static Encoder g_enc;
static StreamDecoder g_sd;
static Decoder g_dec;

struct Layout { std::vector<size_t> blk, trec; size_t trailer = 0; size_t seal = 0; };
static Layout walk(const uint8_t* b, size_t n) {   // v6 file: offsets of block headers, the seal record and the trailer
  Layout L; size_t off = kFileHeaderV6;
  while (off + 4 <= n) {
    const uint32_t m = get_u32(b + off);
    if (m == kTrailerMagic) { L.trailer = off; break; }
    if (m == kExtMagic) { if (b[off + 4] == kExtSeal) L.seal = off; else L.trec.push_back(off); off += kExtHeader + get_u32(b + off + 20); continue; }
    L.blk.push_back(off);
    off += kBlockHeaderV6 + get_u32(b + off + 8) + get_u32(b + off + 12);
  }
  return L;
}
// re-computes every CRC an editor would fix: crcA/crcB/crcH of block bi and the trailer's chained CRC and own CRC
static void fix_crcs(std::vector<uint8_t>& f, const Layout& L, size_t bi) {
  uint8_t* h = &f[L.blk[bi]];
  const uint32_t la = get_u32(h + 8), lb = get_u32(h + 12);
  put_u32(h + 20, crc32c(0, h + kBlockHeaderV6, la));
  put_u32(h + 24, crc32c(0, h + kBlockHeaderV6 + la, lb));
  put_u32(h + kBlockHeaderV6 - 4, crc32c(0, h, kBlockHeaderV6 - 4));
  uint32_t chain = 0;
  for (size_t o : L.blk) chain = crc32c(chain, &f[o + kBlockHeaderV6 - 4], 4);
  put_u32(&f[L.trailer + 16], chain);
  put_u32(&f[L.trailer + 52], crc32c(0, &f[L.trailer], 52));
}
static void chain_of(std::vector<uint8_t>& f, bool tolerant, Status& st, int64_t& bad, bool& complete) {
  MemSrc m{f.data(), f.size()};
  struct C { static void cb(void*, uint64_t, uint64_t, uint32_t, Fail) {} };
  CHECK(g_sd.open(m.reader()), "open");
  g_sd.set_chain_check(true);
  g_sd.set_corrupt_handler(tolerant ? C::cb : nullptr, nullptr);
  g_sd.decode_blocks([](uint64_t, const uint32_t*, uint32_t) {});
  st = g_sd.status(); bad = g_sd.chain_first_bad(); complete = g_sd.chain_complete();
  g_sd.set_corrupt_handler(nullptr, nullptr);
  g_sd.set_chain_check(false);
}

static bool fake_sign(void* u, const uint8_t msg[32], uint8_t sig[64]) {
  ++*static_cast<int*>(u);
  for (int i = 0; i < 64; ++i) sig[i] = static_cast<uint8_t>(msg[i % 32] ^ i);
  return true;
}

int main() {
  std::mt19937_64 rng(7);
  const size_t n = 4096 * 5 + 777;
  std::vector<uint32_t> raw(n);
  std::vector<int64_t> t(n);
  for (size_t i = 0; i < n; ++i) {
    raw[i] = static_cast<uint32_t>(1000 + static_cast<int>(i % 37) + (i % 1500 == 3 ? 900 : 0));
    t[i] = 1796000000000000000LL + static_cast<int64_t>(i) * 1000000 - (i % 991 == 4 ? 5000000 : 0);
  }
  const splog_io::OrderStats OS = splog_io::order_witness(t);
  CHECK(g_dec.init(g_dws, sizeof g_dws) && g_sd.init(g_dws, sizeof g_dws), "decoder init");

  std::printf("[1] no heap allocation after init (v6: chain, times, seal v2, signature, series)\n");
  int signs = 0;
  EncConfig c;
  c.times = t.data(); c.ntimes = n; c.outliers = OS.outliers.data(); c.noutliers = OS.outliers.size();
  c.seal = true; c.seal_stats.flags = 3; c.seal_stats.k = OS.outliers.size(); c.seal_stats.k_early = OS.k_early;
  c.seal_stats.max_late_ns = OS.max_late_ns; c.seal_stats.backward = OS.backward; c.seal_stats.max_back_ns = OS.max_back_ns;
  c.seal_stats.t_min = OS.t_min; c.seal_stats.t_max = OS.t_max;
  c.identity = true; std::memset(c.sealer_pk, 0xAB, 32);
  c.sign = fake_sign; c.sign_user = &signs;
  c.series = true; c.seq = 42; std::snprintf(c.series_id, sizeof c.series_id, "LAB-A");
  CHECK(Encoder::zstd_workspace_size(c.level) <= sizeof g_ws, "workspace");
  CHECK(g_enc.init(c, g_ws, sizeof g_ws, Writer{buf_write, nullptr}), "init");
  const long a0 = g_allocs.load();
  for (size_t i = 0; i < n; i += 1000) g_enc.push(raw.data() + i, std::min<size_t>(1000, n - i));
  CHECK(g_enc.finish(), "finish");
  const long a1 = g_allocs.load();
  CHECK(a1 == a0, "heap allocations during push/finish: %ld", a1 - a0);
  CHECK(signs == 1, "sign called %d times", signs);
  std::vector<uint8_t> f(g_out, g_out + g_len);
  std::printf("    %zu points -> %zu bytes, allocations during push/finish: %ld\n", n, f.size(), a1 - a0);

  std::printf("[2] round trip, chain followed to the trailer\n");
  CHECK(g_dec.open(f.data(), f.size()) && g_dec.version() == 6, "Decoder open v6");
  std::vector<uint32_t> back(n + 1);
  CHECK(g_dec.decode_all(back.data(), back.size()) == n && g_dec.status() == Status::Ok, "Decoder decode_all");
  CHECK(std::memcmp(back.data(), raw.data(), n * 4) == 0, "Decoder values");
  const FileInfo& fi = g_dec.info();
  CHECK(fi.chain == kChainSha256 && fi.is_signed() && fi.has_series && fi.seq == 42 && std::strcmp(fi.series_id, "LAB-A") == 0, "v6 header fields");
  CHECK(fi.has_identity() && fi.fp_ok && fi.sealer_pk[0] == 0xAB, "sealer identity");
  {
    MemSrc m{f.data(), f.size()};
    CHECK(g_sd.open(m.reader()), "StreamDecoder open");
    std::vector<uint32_t> sb; sb.reserve(n);
    Seal seal; bool got = false;
    struct X { Seal* s; bool* g; static void cb(void* u, const ExtRec& r) { auto* x = static_cast<X*>(u); if (r.type == kExtSeal) { *x->s = r.seal; *x->g = true; } } } x{&seal, &got};
    g_sd.set_ext_handler(X::cb, &x);
    g_sd.set_chain_check(true);
    g_sd.decode_blocks([&](uint64_t, const uint32_t* v, uint32_t k) { sb.insert(sb.end(), v, v + k); });
    CHECK(g_sd.status() == Status::Ok && sb == raw, "StreamDecoder values");
    CHECK(g_sd.chain_checked() && g_sd.chain_complete() && g_sd.chain_first_bad() == -2, "chain ok (bad=%lld)", static_cast<long long>(g_sd.chain_first_bad()));
    CHECK(Sha256::hex(g_sd.chain_head()) == g_enc.chain_head_hex(), "chain head = encoder's");
    CHECK(std::memcmp(g_sd.trailer_head(), g_sd.chain_head(), 32) == 0, "trailer head");
    CHECK(got && seal.version == 2 && seal.seal_hash_ok && std::memcmp(seal.chain, g_sd.chain_head(), 32) == 0, "seal v2 chain head");
    CHECK(seal.file_len == f.size() && seal.nblocks == g_sd.chain_blocks() && seal.total == n, "seal length / blocks / total");
    CHECK(Sha256::hex(seal.seal_hash) == g_enc.seal_hash_hex(), "seal hash");
    uint8_t want[64]; fake_sign(&signs, seal.seal_hash, want);
    CHECK(std::memcmp(want, seal.sig, 64) == 0, "signature bytes = sign(seal hash)");
    g_sd.set_ext_handler(nullptr, nullptr);
    g_sd.set_chain_check(false);
    // summary-style scans still work on v6 (no chain check without full reads)
    uint64_t cnt = 0;
    CHECK(g_sd.scan_anomalies([&](uint64_t, uint32_t) { ++cnt; }) && g_sd.status() == Status::Ok && cnt == g_enc.anomalies(), "scan v6");
  }

  std::printf("[3] edits with every CRC fixed: the chain names the block\n");
  const Layout L = walk(f.data(), f.size());
  CHECK(L.blk.size() == 6 && L.trailer && L.seal, "layout %zu blocks", L.blk.size());
  for (size_t bi = 0; bi < L.blk.size(); ++bi) {
    std::vector<uint8_t> g = f;
    g[L.blk[bi] + kBlockHeaderV6 + 3] ^= 0x01;   // a byte of payload A
    fix_crcs(g, L, bi);
    Status st; int64_t bad; bool comp;
    chain_of(g, true, st, bad, comp);   // CRCs pass; zstd may still refuse the frame, so go on past it as verify does
    CHECK(comp && bad == static_cast<int64_t>(bi), "block %zu edited: first bad %lld", bi, static_cast<long long>(bad));
  }
  {   // block statistics edited (decodes fine): status ok, chain broken
    std::vector<uint8_t> g = f;
    double m = 123.0; std::memcpy(&g[L.blk[2] + 40], &m, 8);
    fix_crcs(g, L, 2);
    Status st; int64_t bad; bool comp;
    chain_of(g, false, st, bad, comp);
    CHECK(st == Status::Ok && comp && bad == 2, "statistics edit: status %d bad %lld", static_cast<int>(st), static_cast<long long>(bad));
  }
  {   // file header edited (series number) with its CRC fixed
    std::vector<uint8_t> g = f;
    g[264] = 41; put_u32(&g[508], crc32c(0, &g[256], 252));
    Status st; int64_t bad; bool comp;
    chain_of(g, false, st, bad, comp);
    CHECK(st == Status::Ok && bad == -1, "header edit: bad %lld", static_cast<long long>(bad));
  }
  {   // two blocks swapped, block numbers and every CRC fixed
    std::vector<uint8_t> g;
    auto piece = [&](size_t i) {   // time record + block i
      const size_t s = (i == 0 ? kFileHeaderV6 : L.blk[i - 1] + kBlockHeaderV6 + get_u32(&f[L.blk[i - 1] + 8]) + get_u32(&f[L.blk[i - 1] + 12]));
      const size_t e = L.blk[i] + kBlockHeaderV6 + get_u32(&f[L.blk[i] + 8]) + get_u32(&f[L.blk[i] + 12]);
      return std::vector<uint8_t>(f.begin() + static_cast<long>(s), f.begin() + static_cast<long>(e));
    };
    g.assign(f.begin(), f.begin() + kFileHeaderV6);
    const size_t order[] = {0, 2, 1, 3, 4, 5};
    for (size_t i : order) { auto p = piece(i); g.insert(g.end(), p.begin(), p.end()); }
    g.insert(g.end(), f.begin() + static_cast<long>(L.seal), f.end());
    Layout L2 = walk(g.data(), g.size());
    for (size_t i = 0; i < L2.blk.size(); ++i) {
      put_u32(&g[L2.blk[i] + 28], static_cast<uint32_t>(i));          // block number
      const size_t tr = L2.trec[i];   // its time record
      put_u32(&g[tr + 8], static_cast<uint32_t>(i)); put_u32(&g[tr + 28], crc32c(0, &g[tr], 28));
      fix_crcs(g, L2, i);
    }
    Status st; int64_t bad; bool comp;
    chain_of(g, false, st, bad, comp);
    CHECK(st == Status::Ok && bad == 0, "swapped blocks 1/2: status %d bad %lld", static_cast<int>(st), static_cast<long long>(bad));
  }

  {   // sealer identity swapped (another public key and its fingerprint), header CRC fixed: test 7
    std::vector<uint8_t> g = f;
    for (int i = 0; i < 32; ++i) g[368 + i] = static_cast<uint8_t>(0x11 + i);
    Sha256 hc; hc.update(&g[368], 32); hc.final(&g[272]);
    put_u32(&g[508], crc32c(0, &g[256], 252));
    FileInfo fi2; CHECK(parse_file_header(g.data(), fi2) && fi2.fp_ok, "swapped identity parses (consistent)");
    Status st; int64_t bad; bool comp;
    chain_of(g, false, st, bad, comp);
    CHECK(st == Status::Ok && bad == -1, "identity swap: bad %lld", static_cast<long long>(bad));
  }

  std::printf("[4] damage without fixing CRCs (tolerant mode): the chain still names the block\n");
  for (size_t bi = 0; bi < L.blk.size(); ++bi) {
    std::vector<uint8_t> g = f;
    g[L.blk[bi] + kBlockHeaderV6 + 1] ^= 0x10;
    Status st; int64_t bad; bool comp;
    chain_of(g, true, st, bad, comp);
    CHECK(st == Status::Corrupt && comp && bad == static_cast<int64_t>(bi), "block %zu damaged: status %d bad %lld", bi, static_cast<int>(st), static_cast<long long>(bad));
  }
  {   // truncated: no trailer, chain incomplete
    std::vector<uint8_t> g(f.begin(), f.begin() + static_cast<long>(L.blk[3] + 10));
    Status st; int64_t bad; bool comp;
    chain_of(g, false, st, bad, comp);
    CHECK(st == Status::Truncated && !comp && bad == -2, "truncated: status %d complete %d", static_cast<int>(st), comp);
  }

  std::printf("[5] Ed25519 (RFC 8032 test vectors 1 and 2)\n");
  struct TV { const char *seed, *pk, *msg, *sig; } tv[] = {
      {"9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", "",
       "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
      {"4ccd089b28ff96da9db6c346ec114e0f5b8a319f35aba624da8cf6ed4fb8a6fb", "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c", "72",
       "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"}};
  for (const TV& v : tv) {
    uint8_t seed[32], pk[32], wantpk[32], sk[64], sig[64], want[64], msg[1];
    const size_t ml = std::strlen(v.msg) / 2;
    CHECK(unhex(v.seed, seed, 32) && unhex(v.pk, wantpk, 32) && unhex(v.sig, want, 64) && (ml == 0 || unhex(v.msg, msg, ml)), "hex");
    crypto_ed25519_key_pair(sk, pk, seed);
    CHECK(std::memcmp(pk, wantpk, 32) == 0, "public key");
    crypto_ed25519_sign(sig, sk, msg, ml);
    CHECK(std::memcmp(sig, want, 64) == 0, "signature");
    CHECK(crypto_ed25519_check(sig, pk, msg, ml) == 0, "check");
    sig[5] ^= 1;
    CHECK(crypto_ed25519_check(sig, pk, msg, ml) != 0, "a changed signature fails");
  }
  {
    splog_sign::SigningKey k;
    uint8_t seed[32]; unhex(tv[0].seed, seed, 32);
    crypto_ed25519_key_pair(k.sk, k.pk, seed);
    uint8_t h[32], sig[64];
    for (int i = 0; i < 32; ++i) h[i] = static_cast<uint8_t>(i * 7);
    splog_sign::SigningKey::sign_cb(&k, h, sig);
    CHECK(splog_sign::check(sig, k.pk, h), "seal hash signature");
    h[0] ^= 1;
    CHECK(!splog_sign::check(sig, k.pk, h), "other hash fails");
  }

  std::printf(g_fail ? "result: %d FAILED\n" : "result: all passed\n", g_fail);
  return g_fail ? 1 : 0;
}
