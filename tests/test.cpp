// test.cpp - correctness and safety tests (also run under ASan/UBSan)
//  1. the 8 synthetic data sets from the PoC: bit-exact decode, B index = detector decisions, match with the Python version
//  2. edge lengths and special values (NaN/+-0/+-Inf/subnormals/INT_MIN/INT_MAX/random bits) x type x mode x level x split push
//  3. decoding damaged data (bit flips, truncation) never crashes
//
// (日本語)
// test.cpp — 正しさ・安全性テスト（ASan/UBSan でも回す）
//  1. PoC と同じ模擬データ 8 種: ビット完全復元、B 索引＝分離器の判定、Python 版判定との一致
//  2. 端の長さ・特殊値（NaN/±0/±Inf/非正規化数/INT_MIN/INT_MAX/乱数ビット）× 型 × モード × レベル × 分割 push
//  3. 壊したデータ（ビット反転・切り詰め）をデコードしても落ちない
#include "splog.hpp"

#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

using namespace splog;

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { ++g_fail; std::printf("FAIL %s:%d ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

static bool vec_write(void* u, const void* p, size_t n) {
  auto* v = static_cast<std::vector<uint8_t>*>(u);
  const uint8_t* b = static_cast<const uint8_t*>(p);
  v->insert(v->end(), b, b + n);
  return true;
}

struct Ctx {
  std::vector<uint64_t> zc, zd;   // 8-byte aligned
  Encoder* enc = new Encoder;
  Decoder* dec = new Decoder;
  Ctx() {
    zc.resize(Encoder::zstd_workspace_size(19) / 8 + 1);
    zd.resize(Decoder::zstd_workspace_size() / 8 + 1);
    if (!dec->init(zd.data(), zd.size() * 8)) { std::printf("dec init failed\n"); std::exit(1); }
  }
  ~Ctx() { delete enc; delete dec; }
};

struct RecSink {
  std::vector<uint8_t>* isb; uint64_t next = 0; bool order_ok = true;
  void a(uint64_t i, uint32_t) { order_ok &= (i == next++); (*isb)[i] = 0; }
  void b(uint64_t i, uint32_t) { order_ok &= (i == next++); (*isb)[i] = 1; }
};

static std::vector<uint8_t> encode(Ctx& c, const std::vector<uint32_t>& raw, const EncConfig& cfg, std::mt19937_64* chunk_rng = nullptr) {
  std::vector<uint8_t> out;
  bool ok = c.enc->init(cfg, c.zc.data(), c.zc.size() * 8, Writer{vec_write, &out});
  CHECK(ok, "enc init");
  size_t i = 0;
  while (i < raw.size()) {
    size_t n = raw.size() - i;
    if (chunk_rng) n = std::min<size_t>(n, 1 + (*chunk_rng)() % 9000);
    CHECK(c.enc->push(raw.data() + i, n), "push");
    i += n;
  }
  CHECK(c.enc->finish(), "finish");
  return out;
}

// round trip + B index check. Returns is_b (the detector decisions)
static std::vector<uint8_t> roundtrip(Ctx& c, const std::vector<uint32_t>& raw, const EncConfig& cfg, const std::string& tag,
                                      std::mt19937_64* chunk_rng = nullptr, size_t* bytes = nullptr) {
  auto blob = encode(c, raw, cfg, chunk_rng);
  if (bytes) *bytes = blob.size();
  CHECK(c.dec->open(blob.data(), blob.size()), "%s open", tag.c_str());
  std::vector<uint32_t> back(raw.size() + 1);
  size_t n = c.dec->decode_all(back.data(), back.size());
  CHECK(n == raw.size(), "%s n=%zu want %zu", tag.c_str(), n, raw.size());
  CHECK(c.dec->status() == Status::Ok, "%s status", tag.c_str());
  CHECK(c.dec->version() == (cfg.checksum ? cfg.version : 1), "%s version", tag.c_str());
  size_t mism = 0;
  for (size_t i = 0; i < raw.size() && i < n; ++i) mism += back[i] != raw[i];
  CHECK(mism == 0, "%s mismatch=%zu", tag.c_str(), mism);
  // whether the detector run on its own agrees with the B index in the file
  std::vector<uint8_t> isb(raw.size(), 2);
  if (cfg.separate) {
    Separator<RecSink> sep; RecSink rs{&isb};
    sep.init(cfg.sep);
    for (uint32_t v : raw) sep.push(v, rs);
    sep.finish(rs);
    CHECK(rs.order_ok && rs.next == raw.size(), "%s sink order", tag.c_str());
  } else {
    std::fill(isb.begin(), isb.end(), 0);
  }
  std::vector<uint8_t> fromfile(raw.size(), 0);
  bool okidx = true; uint64_t cnt = 0;
  CHECK(c.dec->scan_anomalies([&](uint64_t i, uint32_t v) {
    if (i >= raw.size() || raw[i] != v) okidx = false; else fromfile[i] = 1;
    ++cnt;
  }), "%s scan", tag.c_str());
  CHECK(okidx, "%s B index value", tag.c_str());
  CHECK(fromfile == isb, "%s B index != separator", tag.c_str());
  CHECK(cnt == c.enc->anomalies(), "%s count", tag.c_str());
  return isb;
}

static std::vector<uint8_t> load(const std::string& p) {
  FILE* f = std::fopen(p.c_str(), "rb");
  if (!f) return {};
  std::vector<uint8_t> v;
  uint8_t buf[65536]; size_t r;
  while ((r = std::fread(buf, 1, sizeof buf, f)) > 0) v.insert(v.end(), buf, buf + r);
  std::fclose(f);
  return v;
}

int main(int argc, char** argv) {
  std::string dir = argc > 1 ? argv[1] : "data";
  Ctx c;
  std::mt19937_64 rng(12345);

  // ---- 1. synthetic data
  const char* names[] = {"sensor_i32_1pct", "sensor_i32_5pct", "sensor_f32_1pct", "sensor_f32_5pct",
                         "xrd_i32", "ftir_f32", "rail_i32_1pct", "rail_i32_5pct"};
  std::printf("[1] synthetic data (bit-exact / B index / match with the Python decisions)\n");
  for (const char* nm : names) {
    std::string base = dir + "/" + nm;
    bool f32 = std::string(nm).find("f32") != std::string::npos;
    auto bytes = load(base + (f32 ? ".f32" : ".i32"));
    CHECK(!bytes.empty(), "load %s", nm);
    std::vector<uint32_t> raw(bytes.size() / 4);
    std::memcpy(raw.data(), bytes.data(), raw.size() * 4);
    for (int mode = 0; mode < 2; ++mode) {
      EncConfig cfg;
      cfg.sep.dtype = f32 ? DType::F32 : DType::I32;
      cfg.sep.adaptive = mode == 1;
      cfg.sep.k = mode == 1 ? 6 : 8;
      cfg.sep.det_ver = 1;   // the Python reference implements the v0.1 rules (float32 as order-preserving integers)
      cfg.level = 3;
      size_t sz = 0;
      auto isb = roundtrip(c, raw, cfg, std::string(nm) + (mode ? "/adapt6" : "/fixed8"), &rng, &sz);
      auto py = load(base + (mode ? ".isb_adapt6" : ".isb_fixed8"));
      size_t diff = 0, nb = 0;
      for (size_t i = 0; i < raw.size(); ++i) { diff += isb[i] != py[i]; nb += isb[i]; }
      CHECK(diff == 0, "%s python mismatch %zu", nm, diff);
      std::printf("  %-16s %s  B=%5zu  diff_vs_python=%zu  size=%zu  mismatch=0%s\n", nm, mode ? "adapt k=6 " : "fixed k=8 ",
                  nb, diff, sz, g_fail ? " (FAILURES)" : "");
    }
  }

  // ---- 1b. the same data with the v0.2 rules: bit-exact, and int32 decisions identical to the v0.1 rules
  std::printf("[1b] detector rules v0.2 (det_ver 2)\n");
  for (const char* nm : names) {
    std::string base = dir + "/" + nm;
    bool f32 = std::string(nm).find("f32") != std::string::npos;
    auto bytes = load(base + (f32 ? ".f32" : ".i32"));
    std::vector<uint32_t> raw(bytes.size() / 4);
    std::memcpy(raw.data(), bytes.data(), raw.size() * 4);
    for (int mode = 0; mode < 2; ++mode) {
      EncConfig cfg;
      cfg.sep.dtype = f32 ? DType::F32 : DType::I32;
      cfg.sep.adaptive = mode == 1;
      cfg.sep.k = mode == 1 ? 6 : 8;
      cfg.level = 3;
      size_t sz = 0;
      auto isb = roundtrip(c, raw, cfg, std::string(nm) + (mode ? "/adapt6/v2" : "/fixed8/v2"), &rng, &sz);
      size_t nb = 0, diff = 0;
      auto py = load(base + (mode ? ".isb_adapt6" : ".isb_fixed8"));
      for (size_t i = 0; i < raw.size(); ++i) { nb += isb[i]; diff += isb[i] != py[i]; }
      if (!f32) CHECK(diff == 0, "%s v2 int32 differs from v0.1 rules %zu", nm, diff);
      std::printf("  %-16s %s  B=%5zu  diff_vs_v0.1=%zu  size=%zu\n", nm, mode ? "adapt k=6 " : "fixed k=8 ", nb, diff, sz);
    }
  }

  // ---- 2. edge lengths and special values
  std::printf("[2] edge lengths and special values\n");
  const size_t lens[] = {0, 1, 2, 3, 5, 6, 7, 8, 63, 64, 65, 66, 4095, 4096, 4097, 8191, 8192, 8195, 20001};
  const uint32_t fspecial[] = {0x00000000u, 0x80000000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0xFFC00001u, 0x7F800001u,
                               0x00000001u, 0x807FFFFFu, 0x7F7FFFFFu, 0xFF7FFFFFu, 0x3F800000u, 0xBF800000u};
  const uint32_t ispecial[] = {0x80000000u, 0x7FFFFFFFu, 0u, 0xFFFFFFFFu, 1u};
  int cases = 0;
  for (size_t n : lens) {
    for (int pat = 0; pat < 7; ++pat) {
      for (int t = 0; t < 2; ++t) {
        std::vector<uint32_t> raw(n);
        for (size_t i = 0; i < n; ++i) {
          switch (pat) {
            case 0: raw[i] = static_cast<uint32_t>(rng()); break;                         // random bits (NaN included)
            case 1: raw[i] = t ? 0x42480000u : 50000u; break;                              // constant
            case 2: raw[i] = t ? fspecial[rng() % 13] : ispecial[rng() % 5]; break;         // mixed special values
            case 3: raw[i] = (i & 1) ? (t ? 0xFF7FFFFFu : 0x80000000u) : (t ? 0x7F7FFFFFu : 0x7FFFFFFFu); break;  // alternating extremes
            case 4: {                                                                       // smooth + spikes + steps
              double v = 100 + 10 * std::sin(i * 0.01) + (i > n / 2 ? 30 : 0) + (rng() % 1000) * 0.001;
              if (rng() % 50 == 0) v += (rng() % 2 ? 1 : -1) * 500.0;
              if (t) { float f = static_cast<float>(v); std::memcpy(&raw[i], &f, 4); }
              else raw[i] = static_cast<uint32_t>(static_cast<int32_t>(v * 1000) - 200000);  // negative values too
              break;
            }
            case 5: {                                                                       // crossing zero
              double v = 3 * std::sin(i * 0.003) + ((rng() % 100) == 0 ? 50 : 0);
              if (t) { float f = static_cast<float>(v); std::memcpy(&raw[i], &f, 4); }
              else raw[i] = static_cast<uint32_t>(static_cast<int32_t>(v * 100));
              break;
            }
            case 6: raw[i] = (rng() % 3 == 0) ? static_cast<uint32_t>(rng()) : (t ? 0x3F800000u : 7u); break;  // full of anomalies
          }
        }
        for (int v = 0; v < 4; ++v) {
          EncConfig cfg;
          cfg.sep.dtype = t ? DType::F32 : DType::I32;
          cfg.sep.adaptive = v & 1;
          cfg.separate = v != 3;
          cfg.sep.k = (v & 1) ? 6 : 8;
          if (v == 2) cfg.sep.sigma0 = 5.0;
          cfg.checksum = ((n + pat + v) % 4) != 0;   // mix in version 1 (no checksums) 1/4 of the time to check compatibility
          cfg.version = 1 + ((n + pat + v) % 4);          // mix in versions 2, 3 and 4 1/4 each as well
          cfg.level = (v == 1) ? 19 : (v == 2 ? 1 : 3);
          roundtrip(c, raw, cfg, "len" + std::to_string(n) + "/pat" + std::to_string(pat) + "/t" + std::to_string(t) + "/v" + std::to_string(v),
                    (v & 1) ? &rng : nullptr);
          ++cases;
        }
      }
    }
  }
  std::printf("  %d cases\n", cases);

  // ---- 3. corruption detection
  std::printf("[3] corruption detection (version 1 = no checksums / version 2 = CRC32C, %s)\n", crc32c_impl());
  {
    const char* v = "123456789";
    CHECK(crc32c(0, v, 9) == 0xE3069283u, "crc32c known vector");
    CHECK(crc32c_sw(0, reinterpret_cast<const uint8_t*>(v), 9) == 0xE3069283u, "crc32c sw known vector");
    std::vector<uint8_t> big(100003);
    for (auto& x : big) x = static_cast<uint8_t>(rng());
    CHECK(crc32c(0, big.data(), big.size()) == crc32c_sw(0, big.data(), big.size()), "crc32c hw==sw");
    CHECK(crc32c(crc32c(0, big.data(), 777), big.data() + 777, big.size() - 777) == crc32c(0, big.data(), big.size()), "crc32c incremental");
  }
  {
    auto bytes = load(dir + "/sensor_i32_5pct.i32");
    std::vector<uint32_t> raw(bytes.size() / 4);
    std::memcpy(raw.data(), bytes.data(), raw.size() * 4);
    std::vector<uint32_t> back(raw.size() + 10);
    const char* kinds[] = {"flip 1-4 bits", "overwrite 1 byte", "overwrite 16 bytes", "cut at a random byte",
                           "cut at a block boundary", "delete a middle block", "swap 2 same-size blocks", "flip 1 bit in A only"};
    const int K = 8, trials = 2000;
    for (int ver = 1; ver <= 4; ++ver) {
      EncConfig cfg; cfg.checksum = ver >= 2; cfg.version = ver;
      auto blob = encode(c, raw, cfg);
      // find the block positions
      std::vector<size_t> bo, ao, al;   // block start, A start, A length
      {
        size_t off = ver == 4 ? kFileHeaderV4 : ver == 3 ? kFileHeaderV3 : kFileHeader, hl = block_header_len(ver);
        while (off < blob.size() && get_u32(&blob[off]) != kTrailerMagic) {
          uint32_t la = get_u32(&blob[off + 8]), lb = get_u32(&blob[off + 12]);
          bo.push_back(off); ao.push_back(off + hl); al.push_back(la);
          off += hl + la + lb;
        }
        bo.push_back(off);   // trailer position for v2, end of file for v1
      }
      const size_t nblk = bo.size() - 1;
      std::printf("  version %d (%zu B, %zu blocks)\n", ver, blob.size(), nblk);
      for (int k = 0; k < K; ++k) {
        int det_dec = 0, det_scan = 0, silent = 0, trunc_ok = 0, ntr = 0, rel = 0, det_scan_rel = 0;
        for (int tr = 0; tr < trials; ++tr) {
          std::vector<uint8_t> bad = blob;
          switch (k) {
            case 0: { int f = 1 + rng() % 4; for (int i = 0; i < f; ++i) bad[rng() % bad.size()] ^= static_cast<uint8_t>(1u << (rng() % 8)); break; }
            case 1: { size_t i = rng() % bad.size(); uint8_t old = bad[i]; do bad[i] = static_cast<uint8_t>(rng()); while (bad[i] == old); break; }
            case 2: { size_t i = rng() % (bad.size() - 16); for (int t = 0; t < 16; ++t) bad[i + t] = static_cast<uint8_t>(rng()); break; }
            case 3: bad.resize(rng() % bad.size()); break;
            case 4: bad.resize(bo[rng() % nblk + 1]); break;   // keep at least 1 block, drop the tail
            case 5: { size_t j = 1 + rng() % (nblk - 2); bad.erase(bad.begin() + bo[j], bad.begin() + bo[j + 1]); break; }
            case 6: { size_t i = rng() % (nblk - 1), j; do j = rng() % (nblk - 1); while (j == i);   // every block except the last has the same size (4096 points)
                      if (i > j) std::swap(i, j);
                      std::vector<uint8_t> bi(blob.begin() + bo[i], blob.begin() + bo[i + 1]), bj(blob.begin() + bo[j], blob.begin() + bo[j + 1]);
                      std::vector<uint8_t> nb(blob.begin(), blob.begin() + bo[i]);
                      nb.insert(nb.end(), bj.begin(), bj.end());
                      nb.insert(nb.end(), blob.begin() + bo[i + 1], blob.begin() + bo[j]);
                      nb.insert(nb.end(), bi.begin(), bi.end());
                      nb.insert(nb.end(), blob.begin() + bo[j + 1], blob.end());
                      bad.swap(nb); break; }
            case 7: { size_t j = rng() % nblk; bad[ao[j] + rng() % al[j]] ^= static_cast<uint8_t>(1u << (rng() % 8)); break; }
          }
          if (bad == blob) { --tr; continue; }
          bool opened = c.dec->open(bad.data(), bad.size());
          size_t n = opened ? c.dec->decode_all(back.data(), back.size()) : SIZE_MAX;
          Status st = opened ? c.dec->status() : Status::Corrupt;
          bool okdata = n == raw.size() && std::memcmp(back.data(), raw.data(), raw.size() * 4) == 0;
          if (st != Status::Ok) ++det_dec;
          else if (!okdata) ++silent;   // claimed "ok" but returned wrong values
          if (st == Status::Truncated) {   // blocks before the cut must be correct
            ++ntr;
            bool pre = n != SIZE_MAX && n <= raw.size() && std::memcmp(back.data(), raw.data(), n * 4) == 0;
            trunc_ok += pre;
            CHECK(pre, "truncated prefix wrong");
          }
          bool sopened = c.dec->open(bad.data(), bad.size());
          bool sok = sopened && c.dec->scan_anomalies([](uint64_t, uint32_t) {});
          bool sdet = !sok || c.dec->status() != Status::Ok;
          if (sdet) ++det_scan;
          // whether the damage reached the bytes the B-only path reads (everything but A)
          bool relevant = true;
          if (bad.size() == blob.size()) {
            relevant = false;
            for (size_t i = 0; i < bad.size() && !relevant; ++i) {
              if (bad[i] == blob[i]) continue;
              bool inA = false;
              for (size_t j = 0; j < nblk; ++j) if (i >= ao[j] && i < ao[j] + al[j]) { inA = true; break; }
              if (!inA) relevant = true;
            }
          }
          if (relevant) { ++rel; det_scan_rel += sdet; }
        }
        std::printf("    %-34s full decode detected %4d/%d (%.1f%%)  wrong values reported as ok %4d   B-only path: of %4d that hit non-A bytes, detected %4d",
                    kinds[k], det_dec, trials, 100.0 * det_dec / trials, silent, rel, det_scan_rel);
        if (ntr) std::printf("   judged truncated %d (the part before the cut is correct in all %d)", ntr, trunc_ok);
        std::printf("\n");
        if (ver >= 2) { CHECK(silent == 0, "v2 silent corruption kind %d: %d", k, silent); CHECK(det_scan_rel == rel, "v2 scan miss kind %d", k); }
      }
    }
  }

  std::printf(g_fail ? "result: %d FAILED\n" : "result: all passed\n", g_fail);
  return g_fail ? 1 : 0;
}
