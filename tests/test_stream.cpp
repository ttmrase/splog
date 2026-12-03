// test_stream.cpp - tests for the stream decoder, block index and decode_range (also run under ASan/UBSan)
//
// (日本語)
// test_stream.cpp — ストリーム版デコーダ・ブロック索引・decode_range のテスト（ASan/UBSan でも回す）
#include "splog.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

using namespace splog;

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { ++g_fail; if (g_fail < 30) { std::printf("FAIL %s:%d ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } } while (0)

static bool vec_write(void* u, const void* p, size_t n) {
  auto* v = static_cast<std::vector<uint8_t>*>(u);
  v->insert(v->end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
  return true;
}

// Reader over bytes in memory. If maxchunk > 0, each read is cut short (checks partial reads).
struct MemSrc {
  const uint8_t* d; size_t len; size_t pos = 0; size_t maxchunk = 0; std::mt19937_64* rng = nullptr;
  uint64_t bytes = 0, reads = 0, seeks = 0;
  static size_t read(void* u, void* dst, size_t n) {
    auto* m = static_cast<MemSrc*>(u);
    ++m->reads;
    if (m->pos >= m->len) return 0;
    size_t c = std::min(n, m->len - m->pos);
    if (m->maxchunk && m->rng) c = std::min(c, 1 + static_cast<size_t>((*m->rng)() % m->maxchunk));
    std::memcpy(dst, m->d + m->pos, c);
    m->pos += c; m->bytes += c;
    return c;
  }
  static bool seek(void* u, uint64_t off) { auto* m = static_cast<MemSrc*>(u); ++m->seeks; m->pos = static_cast<size_t>(off); return true; }
  Reader reader(bool with_seek) { return Reader{read, with_seek ? seek : nullptr, this}; }
};

struct Ctx {
  std::vector<uint64_t> zc, zd, zs;
  Encoder* enc = new Encoder;
  Decoder* dec = new Decoder;
  StreamDecoder* sd = new StreamDecoder;
  Ctx() {
    zc.resize(Encoder::zstd_workspace_size(3) / 8 + 1);
    zd.resize(Decoder::zstd_workspace_size() / 8 + 1);
    zs.resize(StreamDecoder::zstd_workspace_size() / 8 + 1);
    if (!dec->init(zd.data(), zd.size() * 8) || !sd->init(zs.data(), zs.size() * 8)) { std::printf("init failed\n"); std::exit(1); }
  }
  ~Ctx() { delete enc; delete dec; delete sd; }
  std::vector<uint8_t> encode(const std::vector<uint32_t>& raw, EncConfig cfg) {
    std::vector<uint8_t> out;
    enc->init(cfg, zc.data(), zc.size() * 8, Writer{vec_write, &out});
    enc->push(raw.data(), raw.size());
    enc->finish();
    return out;
  }
};

struct Result {
  bool opened = false;
  Status st_scan = Status::Ok, st_dec = Status::Ok;
  std::vector<std::pair<uint64_t, uint32_t>> anoms;
  std::vector<uint32_t> vals;   // values decoded so far
  bool dec_ok = false;
};

static Result mem_read(Ctx& c, const std::vector<uint8_t>& f, size_t n) {
  Result r;
  r.opened = c.dec->open(f.data(), f.size());
  if (!r.opened) return r;
  c.dec->scan_anomalies([&](uint64_t i, uint32_t v) { r.anoms.emplace_back(i, v); });
  r.st_scan = c.dec->status();
  c.dec->open(f.data(), f.size());
  r.vals.assign(n + 8, 0);
  size_t got = c.dec->decode_all(r.vals.data(), r.vals.size());
  r.st_dec = c.dec->status();
  r.dec_ok = got != SIZE_MAX;
  r.vals.resize(r.dec_ok ? got : 0);
  return r;
}

static Result stream_read(Ctx& c, const std::vector<uint8_t>& f, bool seek, size_t chunk, std::mt19937_64& rng, BlockIndex* idx = nullptr) {
  Result r;
  MemSrc m{f.data(), f.size()}; m.maxchunk = chunk; m.rng = &rng;
  r.opened = c.sd->open(m.reader(seek));
  if (!r.opened) return r;
  c.sd->scan_anomalies([&](uint64_t i, uint32_t v) { r.anoms.emplace_back(i, v); }, idx);
  r.st_scan = c.sd->status();
  MemSrc m2{f.data(), f.size()}; m2.maxchunk = chunk; m2.rng = &rng;
  c.sd->open(m2.reader(seek));
  bool ok = c.sd->decode_blocks([&](uint64_t base, const uint32_t* v, uint32_t n) {
    if (base != r.vals.size()) { ++g_fail; std::printf("FAIL block base\n"); }
    r.vals.insert(r.vals.end(), v, v + n);
  });
  r.st_dec = c.sd->status();
  r.dec_ok = ok;
  if (!ok) r.vals.clear();
  return r;
}

static std::vector<uint32_t> load_raw(const std::string& p) {
  FILE* f = std::fopen(p.c_str(), "rb");
  std::vector<uint32_t> v;
  if (!f) return v;
  uint32_t buf[4096]; size_t r;
  while ((r = std::fread(buf, 4, 4096, f)) > 0) v.insert(v.end(), buf, buf + r);
  std::fclose(f);
  return v;
}

static const char* sname(Status s) {
  switch (s) { case Status::Ok: return "Ok"; case Status::Truncated: return "Truncated"; case Status::Corrupt: return "Corrupt"; default: return "IoError"; }
}

int main(int argc, char** argv) {
  std::string dir = argc > 1 ? argv[1] : "data";
  Ctx c;
  std::mt19937_64 rng(777);
  const char* names[] = {"sensor_i32_1pct", "sensor_i32_5pct", "sensor_f32_1pct", "sensor_f32_5pct",
                         "xrd_i32", "ftir_f32", "rail_i32_1pct", "rail_i32_5pct"};

  // ---- 1. memory and stream decoders agree (version 1 / version 2 x with seek / without / partial reads)
  std::printf("[1] memory and stream decoders agree\n");
  int n1 = 0;
  for (const char* nm : names) {
    bool f32 = std::string(nm).find("f32") != std::string::npos;
    auto raw = load_raw(dir + "/" + nm + (f32 ? ".f32" : ".i32"));
    for (int ver = 1; ver <= 4; ++ver) {
      EncConfig cfg; cfg.sep.dtype = f32 ? DType::F32 : DType::I32; cfg.checksum = ver >= 2; cfg.version = ver;
      auto f = c.encode(raw, cfg);
      Result m = mem_read(c, f, raw.size());
      CHECK(m.st_dec == Status::Ok && m.vals == raw, "%s mem", nm);
      for (int mode = 0; mode < 3; ++mode) {
        uint64_t ib[64]; BlockIndex idx; idx.reset(ib, 64);
        Result s = stream_read(c, f, mode != 1, mode == 2 ? 13 : 0, rng, &idx);
        CHECK(s.opened && s.anoms == m.anoms && s.vals == m.vals && s.st_scan == m.st_scan && s.st_dec == m.st_dec,
              "%s v%d mode%d", nm, ver, mode);
        CHECK(idx.complete && idx.total == raw.size() && idx.nblocks == (raw.size() + kBlock - 1) / kBlock, "%s idx", nm);
        ++n1;
      }
    }
  }
  std::printf("  %d combinations (anomaly list, decoded values and status all agree)\n", n1);

  // ---- 2. decode_range
  std::printf("[2] decode_range\n");
  auto raw = load_raw(dir + "/sensor_i32_5pct.i32");
  // longer data (250k points = 62 blocks) also exercises index thinning (cap=4, 3, 2)
  std::vector<uint32_t> big;
  for (int t = 0; t < 2; ++t) big.insert(big.end(), raw.begin(), raw.end());
  big.insert(big.end(), raw.begin(), raw.begin() + 50000);
  const size_t N = big.size();
  int ranges = 0;
  for (int ver = 1; ver <= 4; ++ver) {
    EncConfig cfg; cfg.checksum = ver >= 2; cfg.version = ver;
    auto f = c.encode(big, cfg);
    for (int icase = 0; icase < 5; ++icase) {   // 0: no index, 1: big enough index, 2..4: thinned with cap=4,3,2
      const uint32_t caps[] = {0, 128, 4, 3, 2};
      uint64_t ib[128]; BlockIndex idx; idx.reset(ib, caps[icase]);
      MemSrc m{f.data(), f.size()};
      CHECK(c.sd->open(m.reader(true)), "open");
      if (icase) {
        CHECK(c.sd->build_index(idx) && c.sd->status() == Status::Ok && idx.complete && idx.total == N, "build_index v%d cap%u", ver, caps[icase]);
        if (icase >= 2) CHECK(idx.shift > 0 && idx.count <= caps[icase], "thinning");
      }
      std::vector<std::pair<uint64_t, size_t>> qs = {{0, 1}, {0, N}, {N - 1, 1}, {N - 1, 5}, {N, 10}, {N + 1000, 5}, {4095, 2}, {4096, 4096},
                                                     {4096 * 3 - 10, 20}, {0, 0}, {N - 1696, 1696}, {4096 * 61, 100000}, {12345, 0}};
      for (int k = 0; k < 400; ++k) qs.emplace_back(rng() % (N + 3000), rng() % 9000);
      std::vector<uint32_t> out(N + 16);
      for (auto [st, cnt] : qs) {
        size_t want = st >= N ? 0 : std::min<size_t>(cnt, N - st);
        std::fill(out.begin(), out.end(), 0xDEADBEEFu);
        size_t got = c.sd->decode_range(st, cnt, out.data(), icase ? &idx : nullptr);
        bool ok = got == want && c.sd->status() == Status::Ok &&
                  (want == 0 || std::memcmp(out.data(), big.data() + st, want * 4) == 0) && out[want] == 0xDEADBEEFu;
        CHECK(ok, "range v%d idx%d st=%llu cnt=%zu got=%zu want=%zu %s", ver, icase, (unsigned long long)st, cnt, got, want, sname(c.sd->status()));
        ++ranges;
      }
    }
    // decode_range with a Reader without seek is IoError
    MemSrc m{f.data(), f.size()};
    c.sd->open(m.reader(false));
    uint32_t tmp[4];
    CHECK(c.sd->decode_range(0, 4, tmp) == SIZE_MAX && c.sd->status() == Status::IoError, "no-seek");
  }
  std::printf("  %d ranges (within a block, across boundaries, start/end, out of range, empty; no index/index/thinned; versions 1/2/3)\n", ranges);

  // ---- 3. truncated files (power loss)
  std::printf("[3] truncated files\n");
  {
    EncConfig cfg;
    auto f = c.encode(raw, cfg);
    int cuts = 0, rq = 0;
    std::vector<size_t> cutpos;
    for (int k = 0; k < 300; ++k) cutpos.push_back(rng() % f.size());
    // include block boundaries and the middle of the trailer
    { size_t off = kFileHeaderV4; while (off < f.size() && get_u32(&f[off]) != kTrailerMagic) { cutpos.push_back(off); off += kBlockHeaderV3 + get_u32(&f[off + 8]) + get_u32(&f[off + 12]); } cutpos.push_back(off); cutpos.push_back(off + 10); }
    for (size_t cp : cutpos) {
      std::vector<uint8_t> t(f.begin(), f.begin() + cp);
      Result m = mem_read(c, t, raw.size());
      for (int mode = 0; mode < 3; ++mode) {
        Result s = stream_read(c, t, mode != 1, mode == 2 ? 29 : 0, rng);
        CHECK(s.opened == m.opened, "cut open");
        if (!m.opened) continue;
        CHECK(s.anoms == m.anoms && s.vals == m.vals && s.st_scan == m.st_scan && s.st_dec == m.st_dec,
              "cut %zu mode%d: anoms %zu/%zu vals %zu/%zu st %s/%s %s/%s", cp, mode, s.anoms.size(), m.anoms.size(), s.vals.size(), m.vals.size(),
              sname(s.st_scan), sname(m.st_scan), sname(s.st_dec), sname(m.st_dec));
      }
      if (!m.opened) continue;
      ++cuts;
      // the index covers the complete blocks before the cut
      uint64_t ib[64]; BlockIndex idx; idx.reset(ib, 64);
      MemSrc ms{t.data(), t.size()};
      c.sd->open(ms.reader(true));
      bool bi = c.sd->build_index(idx);
      CHECK(bi && idx.total == m.vals.size() && c.sd->status() == m.st_dec, "cut idx %zu: total %llu want %zu", cp, (unsigned long long)idx.total, m.vals.size());
      // ranges: Ok for the complete part; a range touching the cut returns the partial data and Truncated
      for (int q = 0; q < 6; ++q) {
        uint64_t st = rng() % (raw.size() + 100); size_t cnt = 1 + rng() % 6000;
        std::vector<uint32_t> out(cnt + 1);
        size_t got = c.sd->decode_range(st, cnt, out.data(), &idx);
        size_t avail = m.vals.size();
        size_t want = st >= avail ? 0 : std::min<size_t>(cnt, avail - st);
        bool full = st + cnt <= avail;
        bool ok = got == want && (want == 0 || std::memcmp(out.data(), raw.data() + st, want * 4) == 0) &&
                  (full ? c.sd->status() == Status::Ok : c.sd->status() == m.st_dec);
        CHECK(ok, "cut range %zu st=%llu cnt=%zu got=%zu want=%zu %s", cp, (unsigned long long)st, cnt, got, want, sname(c.sd->status()));
        ++rq;
      }
    }
    std::printf("  %d cut positions x 3 readers agree, index up to the cut, %d ranges correct\n", cuts, rq);
  }

  // ---- 4. corruption
  std::printf("[4] corruption\n");
  {
    EncConfig cfg;
    auto f = c.encode(raw, cfg);
    std::vector<size_t> bo;
    { size_t off = kFileHeaderV4; while (get_u32(&f[off]) != kTrailerMagic) { bo.push_back(off); off += kBlockHeaderV3 + get_u32(&f[off + 8]) + get_u32(&f[off + 12]); } bo.push_back(off); }
    const size_t nblk = bo.size() - 1;
    int same = 0, trials = 1500, rq = 0;
    for (int k = 0; k < trials; ++k) {
      auto t = f;
      int kind = k % 3;
      size_t blk = rng() % nblk;
      if (kind == 0) t[rng() % t.size()] ^= static_cast<uint8_t>(1u << (rng() % 8));                    // 1 bit anywhere
      else if (kind == 1) { size_t a = bo[blk] + kBlockHeaderV3; size_t la = get_u32(&f[bo[blk] + 8]); t[a + rng() % la] ^= 1; }  // A
      else t[bo[blk] + rng() % kBlockHeaderV3] ^= static_cast<uint8_t>(1u << (rng() % 8));                // header
      Result m = mem_read(c, t, raw.size());
      Result s = stream_read(c, t, true, 0, rng);
      bool eq = s.opened == m.opened && (!m.opened || (s.anoms == m.anoms && s.st_scan == m.st_scan && s.st_dec == m.st_dec));
      CHECK(eq, "corrupt k=%d kind=%d: %s/%s %s/%s", k, kind, sname(s.st_scan), sname(m.st_scan), sname(s.st_dec), sname(m.st_dec));
      CHECK(!m.opened || m.st_dec != Status::Ok, "undetected");
      same += eq;
      if (kind == 1 && m.opened) {   // ranges touching the corrupt block are Corrupt; ranges that do not are returned correctly
        uint64_t ib[64]; BlockIndex idx; idx.reset(ib, 64);
        MemSrc ms{t.data(), t.size()};
        c.sd->open(ms.reader(true));
        c.sd->build_index(idx);      // the header is intact, so the index can be built (A corruption is invisible to a header walk)
        for (int q = 0; q < 4; ++q) {
          uint64_t st = rng() % raw.size(); size_t cnt = 1 + rng() % 9000;
          std::vector<uint32_t> out(cnt + 1);
          size_t got = c.sd->decode_range(st, cnt, out.data(), &idx);
          uint64_t b0 = st / kBlock, b1 = (std::min<uint64_t>(st + cnt, raw.size()) - 1) / kBlock;
          bool touches = blk >= b0 && blk <= b1;
          size_t want = std::min<size_t>(cnt, raw.size() - st);
          bool ok = touches ? (got == SIZE_MAX && c.sd->status() == Status::Corrupt)
                            : (got == want && c.sd->status() == Status::Ok && std::memcmp(out.data(), raw.data() + st, want * 4) == 0);
          CHECK(ok, "corrupt range blk=%zu st=%llu cnt=%zu got=%zu %s", blk, (unsigned long long)st, cnt, got, sname(c.sd->status()));
          ++rq;
        }
      }
    }
    std::printf("  %d files: status and output agree with the memory decoder (all detected as not Ok); %d ranges with/without the corrupt block correct\n", same, rq);
  }

  // ---- 4b. version 4: series info round trip, and version 3 files still read as before
  std::printf("[4b] version 4 series info\n");
  {
    auto r = load_raw(dir + "/sensor_i32_1pct.i32");
    EncConfig cfg;
    SeriesMeta& mt = cfg.meta;
    mt.src = SrcType::Text; mt.scale_exp = -3; mt.lossy = true; mt.has_start = true; mt.has_period = true; mt.tz_naive = true;
    mt.tz_offset_min = 540; mt.lossy_count = 12345; mt.irregular_count = 7; mt.first_irregular = 9876543210ULL; mt.n_anchors = 3; for (int k = 0; k < 4; ++k) { mt.anchor_index[k] = 1000u * (k + 1); mt.anchor_ns[k] = -5 - k; } mt.period_s = 1.0 / 360; mt.max_abs_error = 1.5e-7;
    mt.start_unix_ns = -1234567890123456789LL;
    std::snprintf(mt.unit, sizeof mt.unit, "%s", "°C");
    std::snprintf(mt.name, sizeof mt.name, "%s", "温度センサー 1（ライン A）");
    auto f = c.encode(r, cfg);
    MemSrc m{f.data(), f.size()};
    CHECK(c.sd->open(m.reader(true)), "open v4 meta");
    const SeriesMeta& g = c.sd->info().meta;
    CHECK(c.sd->info().has_meta && g.src == SrcType::Text && g.scale_exp == -3 && g.lossy && g.has_start && g.has_period && g.tz_naive &&
          g.tz_offset_min == 540 && g.lossy_count == 12345 && g.irregular_count == 7 && g.first_irregular == 9876543210ULL && g.n_anchors == 3 && g.anchor_index[3] == 4000 && g.anchor_ns[3] == -8 && g.anchor_ns[0] == -5 && g.period_s == 1.0 / 360 &&
          g.max_abs_error == 1.5e-7 && g.start_unix_ns == -1234567890123456789LL && std::strcmp(g.unit, "°C") == 0 &&
          std::strcmp(g.name, mt.name) == 0, "meta roundtrip");
    Result rs = mem_read(c, f, r.size());
    CHECK(rs.st_dec == Status::Ok && rs.vals == r, "v4 meta decode");
    for (int b = 48; b < 252; ++b) {   // whichever byte of the series info is damaged, it is detected as a corrupt file header
      auto t = f; t[b] ^= 0x01;
      MemSrc m2{t.data(), t.size()};
      CHECK(!c.sd->open(m2.reader(true)) && c.sd->fail_reason() == Fail::FileHeader, "meta byte %d", b);
    }
    EncConfig c3; c3.version = 3;
    auto f3 = c.encode(r, c3);
    MemSrc m3{f3.data(), f3.size()};
    CHECK(c.sd->open(m3.reader(true)) && c.sd->info().version == 3 && !c.sd->info().has_meta, "v3 still readable");
    CHECK(f.size() == f3.size() + (kFileHeaderV4 - kFileHeaderV3), "v4 = v3 + 208 B");
    std::printf("  round trip, corruption detection, version 3 compatibility ok\n");
  }

  // ---- 5. version 3: settings in the file header, block statistics, step info
  std::printf("[5] version 3 metadata (settings, block statistics, steps)\n");
  for (const char* nm : names) {
    bool f32 = std::string(nm).find("f32") != std::string::npos;
    auto r = load_raw(dir + "/" + nm + (f32 ? ".f32" : ".i32"));
    for (int mode = 0; mode < 2; ++mode) {
      EncConfig cfg; cfg.sep.dtype = f32 ? DType::F32 : DType::I32; cfg.sep.adaptive = mode == 1; cfg.sep.k = mode ? 6 : 8;
      auto f = c.encode(r, cfg);
      uint64_t sig = c.enc->significant_steps();
      double s0 = c.enc->sigma0();
      MemSrc m{f.data(), f.size()};
      CHECK(c.sd->open(m.reader(true)), "open v4");
      const FileInfo& fi = c.sd->info();
      CHECK(fi.version == 4 && fi.has_meta && fi.meta.src == SrcType::Unknown && !fi.meta.has_start && fi.has_config && fi.k == cfg.sep.k && fi.adaptive == cfg.sep.adaptive && fi.separate && !fi.sigma0_given &&
            fi.sigma0 == s0 && fi.M == kM && fi.L == kL && fi.level == 3 && fi.step_rule == kStepRule, "%s fileinfo", nm);
      std::vector<uint8_t> isb(r.size(), 0);
      std::vector<std::pair<uint64_t, BlockHdr>> blocks;
      c.sd->scan([&](uint64_t i, uint32_t) { isb[i] = 1; }, [&](uint64_t base, const BlockHdr& h) { blocks.emplace_back(base, h); });
      CHECK(c.sd->status() == Status::Ok, "%s scan", nm);
      uint64_t steps = 0;
      std::vector<uint64_t> steppos;
      bool statok = true;
      for (auto& [base, h] : blocks) {
        uint32_t mn = 0xFFFFFFFFu, mx = 0; double sum = 0; uint32_t na = 0;
        for (uint32_t p = 0; p < h.n; ++p) {
          if (isb[base + p]) continue;
          uint32_t d = to_dom(r[base + p], cfg.sep.dtype);
          mn = std::min(mn, d); mx = std::max(mx, d); sum += raw_value(r[base + p], cfg.sep.dtype); ++na;
        }
        double mean = na ? sum / na : std::nan("");
        bool same_mean = (std::isnan(mean) && std::isnan(h.mean)) || mean == h.mean;
        statok &= h.has_stats && h.seq == base / kBlock && h.min_raw == from_dom(mn, cfg.sep.dtype) && h.max_raw == from_dom(mx, cfg.sep.dtype) && same_mean;
        steps += h.nsteps;
        if (h.nsteps) steppos.push_back(base + h.step_pos);
      }
      CHECK(statok, "%s block stats", nm);
      CHECK(steps == sig, "%s steps %llu vs %llu", nm, (unsigned long long)steps, (unsigned long long)sig);
      // a header-only walk gives the same statistics
      std::vector<BlockHdr> hb;
      MemSrc m2{f.data(), f.size()};
      c.sd->open(m2.reader(true));
      c.sd->scan_blocks([&](uint64_t, const BlockHdr& h) { hb.push_back(h); });
      bool same = hb.size() == blocks.size();
      for (size_t i = 0; same && i < hb.size(); ++i) same = std::memcmp(&hb[i].crcH, &blocks[i].second.crcH, 4) == 0;
      CHECK(same, "%s scan_blocks", nm);
      std::printf("  %-16s %s sigma0=%.3f  blocks %zu  significant steps %llu  at:", nm, mode ? "adapt k=6" : "fixed k=8", s0, blocks.size(),
                  (unsigned long long)steps);
      for (size_t i = 0; i < steppos.size() && i < 8; ++i) std::printf(" %llu", (unsigned long long)steppos[i]);
      std::printf("%s\n", steppos.size() > 8 ? " ..." : "");
    }
  }

  // ---- 6. corruption reason and block number, tolerant mode (skip corrupt blocks and continue), anomaly flags of decode_range
  std::printf("[6] corruption reasons and tolerant mode\n");
  {
    EncConfig cfg;
    auto f = c.encode(raw, cfg);
    std::vector<size_t> bo;
    { size_t off = kFileHeaderV4; while (get_u32(&f[off]) != kTrailerMagic) { bo.push_back(off); off += kBlockHeaderV3 + get_u32(&f[off + 8]) + get_u32(&f[off + 12]); } bo.push_back(off); }
    const size_t nblk = bo.size() - 1;
    // intact reference
    std::vector<std::pair<uint64_t, uint32_t>> clean;
    { MemSrc m{f.data(), f.size()}; c.sd->open(m.reader(true)); c.sd->scan_anomalies([&](uint64_t i, uint32_t v) { clean.emplace_back(i, v); }); }
    struct Hit { uint64_t blk, base; uint32_t n; Fail r; };
    static std::vector<Hit> hits;
    auto handler = [](void*, uint64_t b, uint64_t base, uint32_t n, Fail r) { hits.push_back({b, base, n, r}); };
    int nreason = 0, ntol = 0;
    for (int k = 0; k < 300; ++k) {
      auto t = f;
      int kind = k % 6;
      size_t blk = rng() % nblk, blk2 = rng() % nblk;
      size_t la = get_u32(&f[bo[blk] + 8]), lb = get_u32(&f[bo[blk] + 12]);
      if (kind == 3 && lb == 0) kind = 0;
      Fail want = Fail::None; bool payload = false;
      if (kind == 0) { t[bo[blk] + kBlockHeaderV3 + rng() % la] ^= 1; want = Fail::CrcA; payload = true; }
      else if (kind == 1) { t[bo[blk] + rng() % (kBlockHeaderV3 - 4)] ^= static_cast<uint8_t>(1u << (rng() % 8)); want = Fail::HeaderCrc; }
      else if (kind == 2) {   // trailer. If the 4 magic bytes are damaged it is not recognized as a trailer: "cut inside a header" = Truncated (as before)
        size_t o = 4 + rng() % (kTrailer - 4);
        t[bo[nblk] + o] ^= static_cast<uint8_t>(1u << (rng() % 8)); want = Fail::TrailerCrc; blk = nblk;
      }
      else if (kind == 3) { t[bo[blk] + kBlockHeaderV3 + la + rng() % lb] ^= 1; want = Fail::CrcB; payload = true; }
      else if (kind == 4) { t[rng() % kFileHeaderV4] ^= static_cast<uint8_t>(1u << (rng() % 8)); want = Fail::FileHeader; }
      else {   // A damaged in 2 blocks (tolerant mode skips both)
        if (blk2 == blk) blk2 = (blk + 1) % nblk;
        t[bo[blk] + kBlockHeaderV3 + rng() % la] ^= 1;
        t[bo[blk2] + kBlockHeaderV3 + rng() % get_u32(&f[bo[blk2] + 8])] ^= 1;
        want = Fail::CrcA; payload = true; if (blk2 < blk) std::swap(blk, blk2);
      }
      MemSrc m{t.data(), t.size()};
      bool op = c.sd->open(m.reader(true));
      if (want == Fail::FileHeader) { CHECK(!op && c.sd->fail_reason() == Fail::FileHeader, "file header reason"); ++nreason; continue; }
      CHECK(op, "open k=%d", k);
      // strict mode (default): full decode stops, and the reason and block number are known
      c.sd->set_corrupt_handler(nullptr, nullptr);
      bool ok = c.sd->decode_blocks([](uint64_t, const uint32_t*, uint32_t) {});
      bool r_ok = !ok && c.sd->status() == Status::Corrupt && c.sd->fail_reason() == want && c.sd->fail_block() == blk;
      CHECK(r_ok, "reason k=%d kind=%d: %s blk %llu (want %s blk %zu)", k, kind, fail_name(c.sd->fail_reason()),
            (unsigned long long)c.sd->fail_block(), fail_name(want), blk);
      nreason += r_ok;
      // tolerant mode: skips payload corruption only and reaches the end. Values of the other blocks are correct
      hits.clear();
      c.sd->set_corrupt_handler(handler, nullptr);
      size_t wrong = 0, seen = 0;
      ok = c.sd->decode_blocks([&](uint64_t base, const uint32_t* v, uint32_t n) {
        seen += n; wrong += std::memcmp(v, raw.data() + base, n * 4) != 0;
      });
      if (payload) {
        size_t nh = kind == 5 ? 2 : 1;
        uint32_t lost = 0; for (auto& h : hits) lost += h.n;
        bool good = ok && c.sd->status() == Status::Corrupt && c.sd->end_status() == Status::Ok && c.sd->trailer_ok() &&
                    c.sd->trailer_total() == raw.size() && hits.size() == nh && hits[0].blk == blk && hits[0].base == blk * kBlock &&
                    hits[0].r == want && (nh == 1 || hits[1].blk == blk2) && wrong == 0 && seen + lost == raw.size() &&
                    c.sd->skipped_blocks() == nh;
        CHECK(good, "tolerant k=%d kind=%d ok=%d hits=%zu wrong=%zu seen=%zu end=%s", k, kind, ok, hits.size(), wrong, seen, sname(c.sd->end_status()));
        ntol += good;
        if (kind == 0) {   // A corruption: scan does not notice by default (does not read A). With set_verify_a it checks crcA only, detects and skips
          c.sd->set_corrupt_handler(nullptr, nullptr);
          c.sd->scan_anomalies([](uint64_t, uint32_t) {});
          CHECK(c.sd->status() == Status::Ok, "scan without verify_a k=%d", k);
          c.sd->set_verify_a(true);
          c.sd->scan_anomalies([](uint64_t, uint32_t) {});
          CHECK(c.sd->status() == Status::Corrupt && c.sd->fail_reason() == Fail::CrcA && c.sd->fail_block() == blk, "verify_a strict k=%d", k);
          hits.clear();
          c.sd->set_corrupt_handler(handler, nullptr);
          std::vector<std::pair<uint64_t, uint32_t>> got, exp;
          for (auto& a : clean) if (a.first / kBlock != blk) exp.push_back(a);
          bool ok2 = c.sd->scan_anomalies([&](uint64_t i, uint32_t v) { got.emplace_back(i, v); });
          CHECK(ok2 && got == exp && hits.size() == 1 && hits[0].r == Fail::CrcA && c.sd->status() == Status::Corrupt &&
                c.sd->end_status() == Status::Ok, "verify_a tolerant k=%d", k);
          c.sd->set_verify_a(false);
        }
        if (kind == 3) {   // B corruption can be skipped by scan too. The remaining anomalies are the reference minus that block
          hits.clear();
          std::vector<std::pair<uint64_t, uint32_t>> got, exp;
          for (auto& a : clean) if (a.first / kBlock != blk) exp.push_back(a);
          c.sd->scan_anomalies([&](uint64_t i, uint32_t v) { got.emplace_back(i, v); });
          CHECK(got == exp && hits.size() == 1 && hits[0].r == Fail::CrcB && c.sd->status() == Status::Corrupt, "tolerant scan B k=%d", k);
        }
      } else {
        CHECK(!ok || want == Fail::TrailerCrc, "tolerant must stop k=%d kind=%d", k, kind);
        CHECK(hits.empty() && c.sd->status() == Status::Corrupt && c.sd->fail_reason() == want, "tolerant non-payload k=%d", k);
      }
      c.sd->set_corrupt_handler(nullptr, nullptr);
    }
    // anomaly flags (is_b) of decode_range match the anomaly positions from scan
    {
      MemSrc m{f.data(), f.size()}; c.sd->open(m.reader(true));
      std::vector<uint8_t> isb(raw.size(), 0);
      for (auto& a : clean) isb[a.first] = 1;
      uint64_t ib[64]; BlockIndex idx; idx.reset(ib, 64); c.sd->build_index(idx);
      int bad = 0;
      for (int q = 0; q < 200; ++q) {
        uint64_t st = rng() % raw.size(); size_t cnt = 1 + rng() % 9000;
        std::vector<uint32_t> out(cnt); std::vector<uint8_t> fl(cnt, 7);
        size_t got = c.sd->decode_range(st, cnt, out.data(), &idx, fl.data());
        size_t want = std::min<size_t>(cnt, raw.size() - st);
        bad += got != want || std::memcmp(fl.data(), isb.data() + st, want) != 0;
      }
      CHECK(bad == 0, "is_b mismatch %d", bad);
    }
    std::printf("  reason and block number correct in %d, tolerant mode skips only the corrupt blocks with the rest correct in %d, decode_range anomaly flags match in 200 ranges\n", nreason, ntol);
  }

  std::printf(g_fail ? "result: %d FAILED\n" : "result: all passed\n", g_fail);
  return g_fail ? 1 : 0;
}
