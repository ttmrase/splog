// splog_cli.cpp — splog ファイルの要約・比較・拡大表示（JSON スキーマ v1）
//
//   splog-cli summary <file> [--top-events N] [--top-blocks N] [--max-steps N] [--max-notable N] [--all-blocks] [--all-events] [--merge-gap n] [--no-verify-a] [--timing]
//   splog-cli compare <a> <b> [--strict] [--merge-gap n] [--timing]
//   splog-cli zoom <file> (--start i --count n | --center i --window w) [--json|--csv] [--timing]
//   splog-cli decode <file> [--start i --count n] [--format csv|raw|raw-src] [--out path]
//
// 約束（スキーマ v1）
//   - ルートに "schema_version": 1
//   - インデックスはすべて 0 始まりの半開区間 [start, end)。zoom の入力・出力も同じ
//   - float32 の値は {"value": 数値|"NaN"|"Inf"|"-Inf", "bits": "0x%08x"}。bits が正。-0.0 は bits で区別
//   - status は "ok" | "truncated" | "corrupt"、valid_samples は正しく読めた点数
//   - corrupt_blocks は [{"block", "start", "end", "reason"}]。end が null なら、その先は読めていない
//   - 異常は "detected_anomalies"（検出器が B に入れた点）。必ず "detector"（k, adaptive, sigma0, M, L, step_rule）と一緒に出す
//   - 版 4: "series" に元の型・小数の桁・単位・時間軸。値は実際の値（整数 × 10^scale_exp）で出す。
//     時間軸があれば、位置に "*_time"（ISO 8601、開始 + index × 周期）、長さに "duration_s" を添える
// CLI はゼロアロケーションの対象外（コアの StreamDecoder は確保なし）。
#include "splog.hpp"
#include "splog_io.hpp"
#include "splog_platform.hpp"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

using namespace splog;

// ------------------------------------------------------------------ 入出力
struct FileSrc {
  FILE* f = nullptr;
  static size_t read(void* u, void* dst, size_t n) {
    FILE* f = static_cast<FileSrc*>(u)->f;
    size_t r = std::fread(dst, 1, n, f);
    if (r == 0 && std::ferror(f)) return SIZE_MAX;
    return r;
  }
  static bool seek(void* u, uint64_t off) {
#if defined(_WIN32)
    return _fseeki64(static_cast<FileSrc*>(u)->f, static_cast<long long>(off), SEEK_SET) == 0;
#else
    return fseeko(static_cast<FileSrc*>(u)->f, static_cast<off_t>(off), SEEK_SET) == 0;
#endif
  }
  Reader reader() { return Reader{read, seek, this}; }
};
static char g_vbuf[2][1 << 20];

struct Out {   // 小さな JSON 書き出し
  std::string s;
  void raw(const char* t) { s += t; }
  void f(const char* fmt, ...) {
    char b[512];
    va_list ap; va_start(ap, fmt);
    int n = std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) s.append(b, std::min<size_t>(n, sizeof b - 1));
  }
  void str(const std::string& t) {
    s += '"';
    for (char c : t) {
      if (c == '"' || c == '\\') { s += '\\'; s += c; }
      else if (static_cast<unsigned char>(c) < 0x20) f("\\u%04x", c);
      else s += c;
    }
    s += '"';
  }
  void num(double v) {   // 派生量（平均・差など）。有限でなければ null
    if (!std::isfinite(v)) { raw("null"); return; }
    f("%.9g", v);
  }
};

static const char* status_name(Status s) {
  switch (s) { case Status::Ok: return "ok"; case Status::Truncated: return "truncated"; case Status::Corrupt: return "corrupt"; default: return "io_error"; }
}

// 値の書き方。版 4 で小数を整数として格納したファイルは、実際の値 = 整数 × 10^sc
struct VT { DType dt = DType::I32; int sc = 0; double mul = 1; };
static VT vt_of(const FileInfo& fi) {
  VT v; v.dt = fi.dtype;
  if (fi.has_meta && fi.dtype == DType::I32 && fi.meta.scale_exp) { v.sc = fi.meta.scale_exp; v.mul = std::pow(10.0, v.sc); }
  return v;
}
// 生の 4 バイト値を書く。int32 は整数（scale があれば正確な小数）、float32 は {"value", "bits"}
static void put_value(Out& o, uint32_t raw, const VT& vt) {
  const DType t = vt.dt;
  if (t == DType::I32) {
    if (vt.sc) o.raw(splog_io::scaled_int_str(static_cast<int32_t>(raw), vt.sc).c_str());
    else o.f("%" PRId32, static_cast<int32_t>(raw));
    return;
  }
  float x; std::memcpy(&x, &raw, 4);
  o.raw("{\"value\":");
  if (std::isnan(x)) o.raw("\"NaN\"");
  else if (std::isinf(x)) o.raw(x > 0 ? "\"Inf\"" : "\"-Inf\"");
  else o.f("%.9g", static_cast<double>(x));
  o.f(",\"bits\":\"0x%08x\"}", raw);
}
static bool finite_raw(uint32_t raw, DType t) {
  if (t == DType::I32) return true;
  float x; std::memcpy(&x, &raw, 4);
  return std::isfinite(x);
}
// σ0（順序保存写像の単位）を、本線平均付近の値の単位へ換算する（参考値）
static double ulp_near(double v, DType t) {
  if (t == DType::I32) return 1.0;
  float x = static_cast<float>(std::isfinite(v) ? std::fabs(v) : 1.0);
  return static_cast<double>(std::nextafter(x, INFINITY) - x);
}

// 時間軸（版 4）。i 番目の時刻 = 開始 + i × 周期
struct TimeAxis {
  bool start = false, period = false, naive = true;
  int64_t t0 = 0; double p = 0; int off = 0, frac = 0;
  uint32_t irregular = 0; uint64_t first_irregular = 0;
  int na = 0; uint64_t aidx[SeriesMeta::kAnchors] = {}; int64_t ans[SeriesMeta::kAnchors] = {};
  void init(const FileInfo& fi) {
    *this = TimeAxis{};
    if (!fi.has_meta) return;
    const SeriesMeta& m = fi.meta;
    start = m.has_start; period = m.has_period && m.period_s > 0; t0 = m.start_unix_ns; p = m.period_s;
    off = m.tz_offset_min; naive = m.tz_naive; irregular = m.irregular_count; first_irregular = m.first_irregular;
    na = m.n_anchors;
    for (int k = 0; k < na; ++k) { aidx[k] = m.anchor_index[k]; ans[k] = m.anchor_ns[k]; }
    frac = splog_io::frac_digits_for(period ? p : 1.0, t0);
  }
  bool has_time() const { return start && period; }
  // 時刻（ns）。直前の錨（時刻の飛びの後ろの点の実際の時刻）から周期で進める
  int64_t ns_at(uint64_t i, int upto = -1) const {
    uint64_t bi = 0; int64_t bt = t0;
    const int lim = upto < 0 ? na : upto;
    for (int k = 0; k < lim; ++k) if (aidx[k] <= i) { bi = aidx[k]; bt = ans[k]; }
    return bt + static_cast<int64_t>(std::llround(double(i - bi) * p * 1e9));
  }
  std::string at(uint64_t i) const { return splog_io::format_iso(ns_at(i), off, naive, frac); }
  bool approx_after(uint64_t end) const { return irregular > static_cast<uint32_t>(na) && first_irregular > 0 && end > first_irregular; }
  // ,"key":"時刻" を足す（時間軸が無ければ何もしない）
  void put(Out& o, const char* key, uint64_t i) const { if (has_time()) { o.f(",\"%s\":", key); o.str(at(i)); } }
  void put_dur(Out& o, const char* key, uint64_t n) const { if (period) { o.f(",\"%s\":", key); o.num(double(n) * p); } }
};

// ------------------------------------------------------------------ 解析（summary と compare の共通部分）
struct Opt {
  uint32_t merge_gap = 0;
  size_t top_events = 20, top_blocks = 10, outliers = 3, max_steps = 50, max_notable = 40;
  bool all_blocks = false, all_events = false, verify_a = true, strict = false, timing = false;
};

struct CorruptRec { uint64_t block, start; int64_t end; Fail reason; };
struct BlkRec {
  uint64_t base; uint32_t n, nb; bool stats;
  uint32_t min_raw, max_raw, nsteps, step_pos; double mean; float step_delta;
};
struct Event {   // 異常の塊（gap ≤ merge_gap で連結）
  uint64_t start, end, peak_idx; uint32_t peak_raw; double dev;   // dev = 頂点の値 − そのブロックの本線平均
};

struct StuckInfo { uint32_t raw; uint64_t count, first, last; uint64_t dec[10]; };

struct Analysis {
  std::string path;
  bool opened = false;
  FileInfo fi{};
  VT vt{};
  TimeAxis ta{};
  Status st = Status::Ok, end_st = Status::Ok;
  Fail stop_reason = Fail::None;
  bool stopped = false;               // 破損で途中から先を読めていない
  uint64_t valid = 0, seen = 0;       // seen = 位置が分かっている点数（破損ブロックの点数を含む）
  bool trailer_ok = false; uint64_t trailer_total = 0;
  std::vector<CorruptRec> corrupt;
  std::vector<BlkRec> blocks;
  // 異常
  uint64_t nB = 0, max_run = 0, nclusters = 0, nonfinite = 0, zero = 0;
  std::vector<Event> events;          // すべての事象
  std::vector<Event> top;             // 張り付き値以外の事象の |dev| 上位（--all-events なら全部）
  uint64_t stuck_events = 0;          // 頂点が張り付き候補の値だった事象（top から除外）
  std::vector<StuckInfo> stuck;       // 張り付き候補（位置つき）
  std::vector<float> absdev;          // 点ごとの |値 − ブロック平均|
  std::unordered_map<uint32_t, uint64_t> freq;
  uint64_t hist_sigma[5] = {0, 0, 0, 0, 0};   // |dev|/σ: <10, 10–100, 100–1000, ≥1000, 不明
  // 本線（版 3 のブロック統計から）
  bool stats = false;
  uint64_t nA = 0; double wsum = 0; uint32_t gmin = 0, gmax = 0; uint64_t gmin_blk = 0, gmax_blk = 0; bool have_minmax = false;
  int64_t gmin_idx = -1, gmax_idx = -1;   // 本線 min/max の正確な位置（そのブロックだけ展開して求める）
  uint64_t gmin_run[2] = {0, 0}, gmax_run[2] = {0, 0};   // その点を含み、同じ値が続く区間 [start, end)（ブロックをまたいでよい）
  double sigma_value = 0;             // σ0 を値の単位に換算したもの（参考）
  // notable_blocks（選択済み）と、そのブロックの本線 min/max の位置
  std::vector<std::vector<const char*>> why;
  std::vector<size_t> notable;
  size_t notable_total = 0;
  std::vector<int64_t> nmin_idx, nmax_idx;
  double ms = 0;
};
static void post_analyze(Analysis& a, const Opt& opt, StreamDecoder& sd, const BlockIndex& idx);
static void on_corrupt_noop(void*, uint64_t, uint64_t, uint32_t, Fail) {}

static void on_corrupt(void* u, uint64_t blk, uint64_t base, uint32_t n, Fail r) {
  auto* a = static_cast<Analysis*>(u);
  a->corrupt.push_back({blk, base, static_cast<int64_t>(base + n), r});
  a->seen = base + n;
}

static bool analyze(const std::string& path, const Opt& opt, Analysis& a, StreamDecoder& sd, int slot) {
  auto t0 = std::chrono::steady_clock::now();
  a.path = path;
  FileSrc src; src.f = splog_platform::u8fopen(path, "rb");
  if (!src.f) return false;
  std::setvbuf(src.f, g_vbuf[slot], _IOFBF, sizeof g_vbuf[slot]);
  a.opened = sd.open(src.reader());
  if (!a.opened) { a.st = sd.status(); a.stop_reason = sd.fail_reason(); std::fclose(src.f); return true; }
  a.fi = sd.info();
  a.vt = vt_of(a.fi); a.ta.init(a.fi);
  const DType dt = a.fi.dtype;
  sd.set_corrupt_handler(on_corrupt, &a);
  sd.set_verify_a(opt.verify_a);

  std::vector<std::pair<uint64_t, uint32_t>> pend;
  pend.reserve(kBlock);
  const uint64_t gap1 = static_cast<uint64_t>(opt.merge_gap) + 1;
  bool open_ev = false; Event cur{};
  uint64_t run = 0, last = UINT64_MAX;
  auto absd = [](double d) { return std::isfinite(d) ? std::fabs(d) : -1.0; };
  auto close_ev = [&] {
    if (!open_ev) return;
    ++a.nclusters;
    a.events.push_back(cur);
    open_ev = false;
  };
  static uint64_t ib[2][4096];
  BlockIndex idx; idx.reset(ib[slot], 4096);

  a.sigma_value = a.fi.sigma0;   // 確定は最後（平均が分かってから）
  const bool reached_end = sd.scan([&](uint64_t i, uint32_t raw) { pend.emplace_back(i, raw); },
          [&](uint64_t base, const BlockHdr& h) {
            const double mean = h.has_stats ? h.mean : NAN;
            const uint32_t na = h.n - h.nb;
            a.blocks.push_back({base, h.n, h.nb, h.has_stats, h.min_raw, h.max_raw, h.nsteps, h.step_pos, h.mean, h.step_delta});
            if (h.has_stats && na > 0) {
              a.stats = true;
              if (std::isfinite(h.mean)) { a.wsum += h.mean * na; a.nA += na; }
              uint32_t dmn = to_dom(h.min_raw, dt), dmx = to_dom(h.max_raw, dt);
              if (!a.have_minmax) { a.gmin = h.min_raw; a.gmax = h.max_raw; a.gmin_blk = a.gmax_blk = base / kBlock; a.have_minmax = true; }
              else {
                if (dmn < to_dom(a.gmin, dt)) { a.gmin = h.min_raw; a.gmin_blk = base / kBlock; }
                if (dmx > to_dom(a.gmax, dt)) { a.gmax = h.max_raw; a.gmax_blk = base / kBlock; }
              }
            }
            for (auto& p : pend) {
              const uint64_t i = p.first; const uint32_t raw = p.second;
              ++a.nB;
              ++a.freq[raw];
              if (raw == 0 || (dt == DType::F32 && raw == 0x80000000u)) ++a.zero;
              double v = raw_value(raw, dt);
              if (!finite_raw(raw, dt)) ++a.nonfinite;
              double dev = v - mean;
              a.absdev.push_back(std::isfinite(dev) ? static_cast<float>(std::fabs(dev)) : NAN);
              run = (last != UINT64_MAX && i == last + 1) ? run + 1 : 1;
              a.max_run = std::max(a.max_run, run);
              if (open_ev && i - cur.end < gap1) {
                cur.end = i + 1;
                if (absd(dev) > absd(cur.dev)) { cur.dev = dev; cur.peak_idx = i; cur.peak_raw = raw; }
              } else {
                close_ev();
                cur = Event{i, i + 1, i, raw, dev};
                open_ev = true;
              }
              last = i;
            }
            pend.clear();
            a.valid += h.n;
            a.seen = base + h.n;
          }, &idx);
  close_ev();
  a.st = sd.status();
  a.end_st = reached_end ? sd.end_status() : sd.status();
  a.trailer_ok = sd.trailer_ok();
  a.trailer_total = sd.trailer_total();
  if (a.end_st == Status::Corrupt || a.end_st == Status::IoError) {   // 飛ばせない破損で止まった
    a.stopped = true;
    a.stop_reason = sd.fail_reason();
    a.corrupt.push_back({sd.fail_block(), a.seen, -1, sd.fail_reason()});
  }
  // σ0 を値の単位へ（参考値）。int32 は 1 LSB = 1
  double gmean = a.nA ? a.wsum / a.nA : NAN;
  a.sigma_value = a.fi.sigma0 * ulp_near(gmean, dt);
  for (float d : a.absdev) {
    if (!std::isfinite(d) || a.sigma_value <= 0) { ++a.hist_sigma[4]; continue; }
    double z = d / a.sigma_value;
    ++a.hist_sigma[z < 10 ? 0 : z < 100 ? 1 : z < 1000 ? 2 : 3];
  }
  post_analyze(a, opt, sd, idx);   // 張り付き候補の位置、top_events、notable_blocks、min/max の位置（ファイルを開いたまま）
  std::fclose(src.f);
  a.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  return true;
}

// ---- 派生量
static double quantile(std::vector<float>& v, double q) {   // 有限値だけ（v は並べ替わる）
  if (v.empty()) return NAN;
  size_t k = static_cast<size_t>(q * (v.size() - 1) + 0.5);
  std::nth_element(v.begin(), v.begin() + k, v.end());
  return v[k];
}
struct Quant { double p50 = NAN, p90 = NAN, p99 = NAN, max = NAN; uint64_t n = 0; };
static Quant quantiles(const Analysis& a) {
  std::vector<float> v;
  v.reserve(a.absdev.size());
  for (float d : a.absdev) if (std::isfinite(d)) v.push_back(d);
  Quant q; q.n = v.size();
  if (v.empty()) return q;
  q.max = *std::max_element(v.begin(), v.end());
  q.p50 = quantile(v, 0.5); q.p90 = quantile(v, 0.9); q.p99 = quantile(v, 0.99);
  return q;
}
// 全体（位置が分かっている範囲 [0, seen)）を 10 等分し、各区間の異常件数と、正しく読めた点数を数える。
// ブロック内の分布は一様とみなして按分する（ブロック 4,096 点 ≪ 全体の 1/10 を想定）。
static void decile_counts(const Analysis& a, double cnt[10], double pts[10]) {
  for (int k = 0; k < 10; ++k) cnt[k] = pts[k] = 0;
  const uint64_t tot = a.seen;
  if (!tot) return;
  for (auto& b : a.blocks) {
    uint64_t lo = b.base, hi = b.base + b.n;
    for (int k = 0; k < 10; ++k) {
      uint64_t s = tot * k / 10, e = tot * (k + 1) / 10;
      uint64_t ov = std::min(hi, e) > std::max(lo, s) ? std::min(hi, e) - std::max(lo, s) : 0;
      cnt[k] += double(b.nb) * ov / b.n;
      pts[k] += double(ov);
    }
  }
}
static std::vector<double> deciles(const Analysis& a) {   // 全異常のうち各区間に入る割合（share）
  double c[10], p[10];
  decile_counts(a, c, p);
  std::vector<double> d(10, 0.0);
  if (a.nB) for (int k = 0; k < 10; ++k) d[k] = c[k] / double(a.nB);
  return d;
}
static std::vector<double> decile_rates(const Analysis& a) {   // 各区間の異常率（件数 ÷ 点数）
  double c[10], p[10];
  decile_counts(a, c, p);
  std::vector<double> d(10, 0.0);
  for (int k = 0; k < 10; ++k) d[k] = p[k] > 0 ? c[k] / p[k] : NAN;
  return d;
}
struct Stuck { uint32_t raw; uint64_t count; };
static std::vector<Stuck> stuck_values(const Analysis& a, size_t maxn = 5) {
  // 同じ値が何度も B に入っている = 張り付き値（0 落ち・上限レール）の候補
  std::vector<Stuck> v;
  const uint64_t thr = std::max<uint64_t>(5, a.nB / 100);
  // 量子化された実データ（12 bit の心電図など）では、基線付近のありふれた値も B に何度も現れる。
  // 張り付き値は「その値だけ」が突出するので、隣の値（生の 4 バイトで ±1）の件数の 4 倍以上あるものに限る。
  auto cnt = [&](uint32_t r) { auto it = a.freq.find(r); return it == a.freq.end() ? uint64_t(0) : it->second; };
  for (auto& kv : a.freq) {
    if (kv.second < thr) continue;
    const uint64_t nb = std::max(cnt(kv.first - 1u), cnt(kv.first + 1u));
    if (kv.second >= 4 * nb) v.push_back({kv.first, kv.second});
  }
  std::sort(v.begin(), v.end(), [](const Stuck& x, const Stuck& y) { return x.count != y.count ? x.count > y.count : x.raw < y.raw; });
  if (v.size() > maxn) v.resize(maxn);
  return v;
}
static double gmean(const Analysis& a) { return a.nA ? a.wsum / a.nA : NAN; }

// ---- 共通の JSON 部品
static void put_detector(Out& o, const Analysis& a) {
  const FileInfo& fi = a.fi;
  if (!fi.has_config) {   // 版 1/2: 設定はファイルに無い
    o.raw("{\"known\":false,\"note\":\"format v1/v2 does not record detector config\"}");
    return;
  }
  o.f("{\"known\":true,\"separate\":%s,\"k\":", fi.separate ? "true" : "false"); o.num(fi.k);
  o.f(",\"adaptive\":%s,\"sigma0_raw\":", fi.adaptive ? "true" : "false"); o.num(fi.sigma0);
  o.raw(",\"sigma0_approx\":"); o.num(a.sigma_value * a.vt.mul);
  o.f(",\"sigma0_given\":%s,\"M\":%u,\"L\":%u,\"step_rule\":", fi.sigma0_given ? "true" : "false", fi.M, fi.L); o.num(fi.step_rule);
  o.raw(",\"zstd_level\":"); o.f("%d", fi.level);
  o.raw("}");
}
static void put_corrupt(Out& o, const Analysis& a) {
  o.raw("[");
  for (size_t i = 0; i < a.corrupt.size(); ++i) {
    const auto& c = a.corrupt[i];
    if (i) o.raw(",");
    bool trailer = c.reason == Fail::TrailerCrc || c.reason == Fail::TrailerMismatch || c.reason == Fail::ExtraBytes;
    if (trailer) o.raw("{\"block\":null"); else o.f("{\"block\":%" PRIu64, c.block);
    o.f(",\"start\":%" PRIu64 ",\"end\":", c.start);
    if (c.end < 0) o.raw("null"); else o.f("%" PRId64, c.end);
    o.raw(",\"reason\":"); o.str(fail_name(c.reason));
    if (c.end < 0 && !trailer) o.raw(",\"rest_unreadable\":true");
    o.raw("}");
  }
  o.raw("]");
}
static void put_health(Out& o, const Analysis& a) {
  o.f("\"status\":\"%s\",\"valid_samples\":%" PRIu64 ",\"expected_samples\":", status_name(a.st), a.valid);
  if (a.trailer_ok) o.f("%" PRIu64, a.trailer_total); else o.raw("null");
  o.f(",\"a_crc_verified\":%s,\"corrupt_blocks\":", a.fi.version >= 2 ? "true" : "false");
  put_corrupt(o, a);
}
static void put_event(Out& o, const Event& e, const Analysis& a) {
  o.f("{\"start\":%" PRIu64 ",\"duration\":%" PRIu64 ",\"peak_index\":%" PRIu64, e.start, e.end - e.start, e.peak_idx);
  a.ta.put(o, "start_time", e.start);
  a.ta.put_dur(o, "duration_s", e.end - e.start);
  o.raw(",\"peak\":");
  put_value(o, e.peak_raw, a.vt);
  o.raw(",\"diff_from_block_mean\":"); o.num(e.dev * a.vt.mul);
  o.raw("}");
}
static void put_quant(Out& o, const Quant& q, double mul) {
  o.raw("{\"p50\":"); o.num(q.p50 * mul); o.raw(",\"p90\":"); o.num(q.p90 * mul); o.raw(",\"p99\":"); o.num(q.p99 * mul); o.raw(",\"max\":"); o.num(q.max * mul); o.raw("}");
}
static void put_block(Out& o, const BlkRec& b, const Analysis& a, const std::vector<const char*>* reasons) {
  const DType dt = a.vt.dt;
  o.f("{\"block\":%" PRIu64 ",\"start\":%" PRIu64 ",\"end\":%" PRIu64, b.base / kBlock, b.base, b.base + b.n);
  a.ta.put(o, "start_time", b.base);
  o.f(",\"anomalies\":%u", b.nb);
  if (b.stats && b.n > b.nb) {
    o.raw(",\"mean\":"); o.num(b.mean * a.vt.mul);
    o.raw(",\"min\":"); put_value(o, b.min_raw, a.vt);
    o.raw(",\"max\":"); put_value(o, b.max_raw, a.vt);
    o.raw(",\"range\":"); o.num((raw_value(b.max_raw, dt) - raw_value(b.min_raw, dt)) * a.vt.mul);
    o.f(",\"step_count\":%u", b.nsteps);
  }
  if (reasons) {
    o.raw(",\"reasons\":[");
    for (size_t i = 0; i < reasons->size(); ++i) { if (i) o.raw(","); o.str((*reasons)[i]); }
    o.raw("]");
  }
  o.raw("}");
}

struct StepC { uint64_t index, blk; double jump, shift; bool persistent; uint32_t n; };
static std::vector<StepC> step_list(const Analysis& a) {
  std::vector<StepC> v;
  const auto& B = a.blocks;
  auto mean_ok = [&](size_t i) { return B[i].stats && B[i].n > B[i].nb && std::isfinite(B[i].mean); };
  for (size_t i = 0; i < B.size(); ++i) {
    if (!B[i].stats || !B[i].nsteps) continue;
    double sh = NAN;
    // 前後のブロックが連続している（間に破損ブロックがない）ときだけ
    if (i > 0 && i + 1 < B.size() && mean_ok(i - 1) && mean_ok(i + 1) && B[i - 1].base + B[i - 1].n == B[i].base && B[i].base + B[i].n == B[i + 1].base)
      sh = B[i + 1].mean - B[i - 1].mean;
    bool pers = std::isfinite(sh) && std::fabs(sh) >= 0.5 * std::fabs(B[i].step_delta) && (sh > 0) == (B[i].step_delta > 0);
    v.push_back({B[i].base + B[i].step_pos, i, B[i].step_delta, sh, pers, B[i].nsteps});
  }
  return v;
}

// ---- 解析の後処理（ファイルを開いたまま呼ぶ）
static int64_t locate_in_block(Analysis& a, StreamDecoder& sd, const BlockIndex& idx, uint64_t blk, uint32_t raw) {
  // ブロック blk を展開し、本線（B でない点）で値が raw の最初の点の index を返す。見つからなければ -1
  static uint32_t buf[kBlock];
  static uint8_t isb[kBlock];
  const uint64_t base = blk * kBlock;
  auto it = std::lower_bound(a.blocks.begin(), a.blocks.end(), base, [](const BlkRec& b, uint64_t x) { return b.base < x; });
  if (it == a.blocks.end() || it->base != base) return -1;
  size_t got = sd.decode_range(base, it->n, buf, &idx, isb);
  if (got == SIZE_MAX) return -1;
  for (size_t i = 0; i < got; ++i) if (!isb[i] && buf[i] == raw) return static_cast<int64_t>(base + i);
  return -1;
}
// i0 を含み、値が raw の点が連続する区間 [start, end) を求める（B の点も含める。読めないブロックや末尾で止める）。
// ブロック単位で展開し、前後に最大 max_blocks ブロックまで。
static void run_extent(Analysis& a, StreamDecoder& sd, const BlockIndex& idx, uint64_t i0, uint32_t raw, uint64_t out[2], uint64_t max_blocks = 4096) {
  static uint32_t buf[kBlock];
  out[0] = i0; out[1] = i0 + 1;
  auto block_of = [&](uint64_t blk) -> const BlkRec* {
    auto it = std::lower_bound(a.blocks.begin(), a.blocks.end(), blk * kBlock, [](const BlkRec& b, uint64_t x) { return b.base < x; });
    return (it == a.blocks.end() || it->base != blk * kBlock) ? nullptr : &*it;
  };
  // 前へ
  for (uint64_t blk = i0 / kBlock, k = 0; k < max_blocks; ++blk, ++k) {
    const BlkRec* b = block_of(blk);
    if (!b) break;
    size_t got = sd.decode_range(b->base, b->n, buf, &idx);
    if (got == SIZE_MAX || got < b->n) break;
    size_t j = out[1] > b->base ? out[1] - b->base : 0;
    while (j < b->n && buf[j] == raw) ++j;
    out[1] = b->base + j;
    if (j < b->n) break;
  }
  // 後ろへ
  for (uint64_t blk = i0 / kBlock, k = 0; k < max_blocks; --blk, ++k) {
    const BlkRec* b = block_of(blk);
    if (!b) break;
    size_t got = sd.decode_range(b->base, b->n, buf, &idx);
    if (got == SIZE_MAX || got < b->n) break;
    size_t j = out[0] - b->base;   // [b->base, out[0]) を後ろから見る
    while (j > 0 && buf[j - 1] == raw) --j;
    out[0] = b->base + j;
    if (j > 0 || blk == 0) break;
  }
}
static void select_notable(Analysis& a, const Opt& opt);

static void post_analyze(Analysis& a, const Opt& opt, StreamDecoder& sd, const BlockIndex& idx) {
  const DType dt = a.fi.dtype;
  // 1. 張り付き候補と、その位置（B だけをもう一度走査。1,000 万点で数 ms）
  auto sv = stuck_values(a, 5);
  for (auto& x : sv) { StuckInfo si{}; si.raw = x.raw; si.count = x.count; si.first = UINT64_MAX; a.stuck.push_back(si); }
  if (!a.stuck.empty() && a.seen) {
    sd.set_corrupt_handler(on_corrupt_noop, nullptr);
    sd.set_verify_a(false);
    const uint64_t tot = a.seen;
    sd.scan([&](uint64_t i, uint32_t raw) {
      for (auto& si : a.stuck) if (si.raw == raw) {
        si.first = std::min(si.first, i); si.last = std::max(si.last, i);
        ++si.dec[std::min<uint64_t>(9, i * 10 / tot)];
      }
    }, [](uint64_t, const BlockHdr&) {});
  }
  // 2. top_events（頂点が張り付き候補の値の事象は除き、件数だけ数える）
  auto absd = [](double d) { return std::isfinite(d) ? std::fabs(d) : -1.0; };
  auto is_stuck = [&](uint32_t raw) { for (auto& si : a.stuck) if (si.raw == raw) return true; return false; };
  for (auto& e : a.events) { if (is_stuck(e.peak_raw)) ++a.stuck_events; else a.top.push_back(e); }
  auto cmp = [&](const Event& x, const Event& y) { double ax = absd(x.dev), ay = absd(y.dev); return ax != ay ? ax > ay : x.start < y.start; };
  const size_t K = opt.all_events ? a.top.size() : std::min(a.top.size(), opt.top_events);
  std::partial_sort(a.top.begin(), a.top.begin() + K, a.top.end(), cmp);
  a.top.resize(K);
  // 3. 本線 min/max の正確な位置
  if (a.have_minmax) {
    a.gmin_idx = locate_in_block(a, sd, idx, a.gmin_blk, a.gmin);
    a.gmax_idx = locate_in_block(a, sd, idx, a.gmax_blk, a.gmax);
    if (a.gmin_idx >= 0) run_extent(a, sd, idx, static_cast<uint64_t>(a.gmin_idx), a.gmin, a.gmin_run);
    if (a.gmax_idx >= 0) run_extent(a, sd, idx, static_cast<uint64_t>(a.gmax_idx), a.gmax, a.gmax_run);
  }
  // 4. notable_blocks の選択と、外れ値ブロックの本線 min/max の位置
  select_notable(a, opt);
  for (size_t r = 0; r < a.notable.size(); ++r) {
    const BlkRec& b = a.blocks[a.notable[r]];
    bool outlier = false;
    for (auto w : a.why[a.notable[r]]) if (std::strncmp(w, "range_", 6) == 0 || std::strncmp(w, "mean_", 5) == 0) outlier = true;
    a.nmin_idx.push_back(outlier && b.stats && b.n > b.nb ? locate_in_block(a, sd, idx, b.base / kBlock, b.min_raw) : -1);
    a.nmax_idx.push_back(outlier && b.stats && b.n > b.nb ? locate_in_block(a, sd, idx, b.base / kBlock, b.max_raw) : -1);
  }
  (void)dt;
}

static void select_notable(Analysis& a, const Opt& opt) {
  const size_t nb = a.blocks.size();
  auto& why = a.why;
  why.assign(nb, {});
  if (a.stats) {
    for (auto& st : step_list(a)) if (st.persistent) why[st.blk].push_back("step");
    // B 件数の上位
    std::vector<size_t> ord;
    for (size_t i = 0; i < nb; ++i) if (a.blocks[i].nb) ord.push_back(i);
    std::sort(ord.begin(), ord.end(), [&](size_t x, size_t y) { return a.blocks[x].nb != a.blocks[y].nb ? a.blocks[x].nb > a.blocks[y].nb : x < y; });
    for (size_t r = 0; r < ord.size() && r < opt.top_blocks; ++r) why[ord[r]].push_back("top_anomaly_count");
    // 平均・幅の外れ: 近傍 ±5 ブロックの中央値からのずれを、全体の MAD で割った z
    auto outl = [&](auto val, const char* hi, const char* lo) {
      std::vector<double> v(nb, NAN), res(nb, NAN);
      for (size_t i = 0; i < nb; ++i) if (a.blocks[i].stats && a.blocks[i].n > a.blocks[i].nb) v[i] = val(a.blocks[i]);
      std::vector<double> w, absr;
      for (size_t i = 0; i < nb; ++i) {
        if (!std::isfinite(v[i])) continue;
        w.clear();
        for (size_t j = i >= 5 ? i - 5 : 0; j < std::min(nb, i + 6); ++j) if (j != i && std::isfinite(v[j])) w.push_back(v[j]);
        if (w.size() < 2) continue;
        std::nth_element(w.begin(), w.begin() + w.size() / 2, w.end());
        res[i] = v[i] - w[w.size() / 2];
        absr.push_back(std::fabs(res[i]));
      }
      if (absr.size() < 4) return;
      std::nth_element(absr.begin(), absr.begin() + absr.size() / 2, absr.end());
      double sc = 1.4826 * absr[absr.size() / 2];
      if (!(sc > 0)) return;
      std::vector<std::pair<double, size_t>> z;
      for (size_t i = 0; i < nb; ++i) if (std::isfinite(res[i])) z.push_back({res[i] / sc, i});
      std::sort(z.begin(), z.end());
      for (size_t r = 0; r < opt.outliers && r < z.size(); ++r) if (z[z.size() - 1 - r].first >= 4) why[z[z.size() - 1 - r].second].push_back(hi);
      for (size_t r = 0; r < opt.outliers && r < z.size(); ++r) if (z[r].first <= -4) why[z[r].second].push_back(lo);
    };
    outl([](const BlkRec& b) { return b.mean; }, "mean_high", "mean_low");
    outl([&](const BlkRec& b) { return raw_value(b.max_raw, a.fi.dtype) - raw_value(b.min_raw, a.fi.dtype); }, "range_wide", "range_narrow");
  }
  // 「step だけ」のブロックは step_candidates と重複するので出さない
  auto other = [&](size_t i) { for (auto r : why[i]) if (std::strcmp(r, "step") != 0) return true; return false; };
  std::vector<size_t> sel;
  for (size_t i = 0; i < nb; ++i) if (other(i)) sel.push_back(i);
  a.notable_total = sel.size();
  if (sel.size() > opt.max_notable) {
    std::stable_sort(sel.begin(), sel.end(), [&](size_t x, size_t y) {
      return why[x].size() != why[y].size() ? why[x].size() > why[y].size() : a.blocks[x].nb > a.blocks[y].nb;
    });
    sel.resize(opt.max_notable);
    std::sort(sel.begin(), sel.end());
  }
  a.notable = sel;
}

// 系列の情報（版 4）。版 1〜3 は {"known": false}
static void put_series(Out& o, const Analysis& a) {
  const FileInfo& fi = a.fi;
  if (!fi.has_meta) { o.raw("{\"known\":false,\"note\":\"format v1-v3 does not record source type, unit or time axis\"}"); return; }
  const SeriesMeta& m = fi.meta;
  static const char* srcn[] = {"unknown", "i32", "f32", "i16", "u16", "f64", "text"};
  o.f("{\"known\":true,\"source_type\":\"%s\",\"stored_as\":\"%s\",\"scale_exp\":%d", srcn[static_cast<int>(m.src)],
      fi.dtype == DType::F32 ? "f32" : "i32", a.vt.sc);
  if (a.vt.sc) o.f(",\"value_rule\":\"value = stored integer * 10^%d (values below are already scaled and exact)\"", a.vt.sc);
  o.f(",\"lossless\":%s", m.lossy ? "false" : "true");
  if (m.lossy) { o.f(",\"lossy_count\":%" PRIu32 ",\"max_abs_error\":", m.lossy_count); o.num(m.max_abs_error); }
  o.raw(",\"name\":"); o.str(m.name);
  o.raw(",\"unit\":"); o.str(m.unit);
  o.raw(",\"time_axis\":");
  const TimeAxis& t = a.ta;
  if (!t.start && !t.period) { o.raw("null}"); return; }
  o.raw("{\"start\":"); if (t.start) o.str(t.at(0)); else o.raw("null");
  o.raw(",\"period_s\":"); if (t.period) o.f("%.15g", t.p); else o.raw("null");
  if (t.period) { o.raw(",\"period\":"); o.str(splog_io::describe_period(t.p)); }
  if (t.has_time() && a.seen) { o.raw(",\"end\":"); o.str(t.at(a.seen)); }
  if (t.period && a.seen) { o.raw(",\"total_duration_s\":"); o.num(double(a.seen) * t.p); }
  o.f(",\"irregular_intervals\":%" PRIu32, t.irregular);
  if (t.has_time() && t.na) {   // 時刻の飛び: その点の実際の時刻と、周期どおりなら来るはずの時刻との差
    o.raw(",\"time_jumps\":[");
    for (int k = 0; k < t.na; ++k) {
      if (k) o.raw(",");
      const int64_t expect = t.ns_at(t.aidx[k], k);
      o.f("{\"index\":%" PRIu64 ",\"time\":", t.aidx[k]); o.str(t.at(t.aidx[k]));
      o.raw(",\"jump_s\":"); o.num(double(t.ans[k] - expect) / 1e9);
      o.raw("}");
    }
    o.raw("]");
  }
  if (t.approx_after(UINT64_MAX)) o.f(",\"times_approximate_from_index\":%" PRIu64, t.first_irregular);
  o.raw(",\"rule\":\"time of index i = start + i * period_s");
  if (t.na) o.raw(", restarting at each time_jumps entry (its recorded time); jump_s = recorded time - time expected from the period");
  if (t.approx_after(UINT64_MAX)) o.raw("; more irregular intervals than recorded jumps, so times from times_approximate_from_index on may be off");
  o.raw("\"}}");
}

// ------------------------------------------------------------------ summary
static void summary_json(Out& o, Analysis& a, const Opt& opt) {
  const DType dt = a.fi.dtype;
  o.raw("{\"schema_version\":1,\"command\":\"summary\",\"file\":"); o.str(a.path);
  if (!a.opened) {
    o.f(",\"status\":\"corrupt\",\"valid_samples\":0,\"corrupt_blocks\":[{\"block\":null,\"start\":0,\"end\":null,\"reason\":\"%s\",\"rest_unreadable\":true}]}", fail_name(a.stop_reason));
    return;
  }
  o.f(",\"format_version\":%d,\"dtype\":\"%s\",\"series\":", a.fi.version, dt == DType::F32 ? "f32" : "i32");
  put_series(o, a);
  o.raw(",");
  put_health(o, a);
  o.raw(",\"detector\":"); put_detector(o, a);
  // global
  o.f(",\"global\":{\"blocks\":%zu,\"samples\":%" PRIu64 ",\"stats_available\":%s", a.blocks.size(), a.valid, a.stats ? "true" : "false");
  if (a.stats) {
    o.f(",\"mainline_samples\":%" PRIu64 ",\"mainline_min\":", a.nA); put_value(o, a.gmin, a.vt);
    o.raw(",\"mainline_max\":"); put_value(o, a.gmax, a.vt);
    // どのブロックにあるか（最初に現れたブロック）。zoom の手がかり
    o.f(",\"mainline_min_block\":%" PRIu64 ",\"mainline_max_block\":%" PRIu64, a.gmin_blk, a.gmax_blk);
    // 正確な位置（そのブロックの本線で最初に現れる点）。zoom --center にそのまま渡せる
    o.raw(",\"mainline_min_index\":"); if (a.gmin_idx >= 0) o.f("%" PRId64, a.gmin_idx); else o.raw("null");
    if (a.gmin_idx >= 0) a.ta.put(o, "mainline_min_time", static_cast<uint64_t>(a.gmin_idx));
    o.raw(",\"mainline_max_index\":"); if (a.gmax_idx >= 0) o.f("%" PRId64, a.gmax_idx); else o.raw("null");
    if (a.gmax_idx >= 0) a.ta.put(o, "mainline_max_time", static_cast<uint64_t>(a.gmax_idx));
    // その点を含み、同じ値がそのまま続く区間 [start, end)。length > 1 ならドロップアウト・張り付きの区間そのもの
    auto put_run = [&](const char* k, int64_t at, const uint64_t r[2]) {
      o.f(",\"%s\":", k);
      if (at < 0) { o.raw("null"); return; }
      o.f("{\"start\":%" PRIu64 ",\"end\":%" PRIu64 ",\"length\":%" PRIu64, r[0], r[1], r[1] - r[0]);
      a.ta.put(o, "start_time", r[0]); a.ta.put_dur(o, "duration_s", r[1] - r[0]);
      o.raw("}");
    };
    put_run("mainline_min_run", a.gmin_idx, a.gmin_run);
    put_run("mainline_max_run", a.gmax_idx, a.gmax_run);
    o.raw(",\"mainline_mean\":"); o.num(gmean(a) * a.vt.mul);
  }
  o.raw("}");
  // detected_anomalies
  Quant q = quantiles(a);
  auto dec = deciles(a);
  o.f(",\"detected_anomalies\":{\"note\":\"points the detector put in stream B under the config in 'detector'; 0 does not mean no anomalies\""
      ",\"count\":%" PRIu64 ",\"rate\":", a.nB);
  o.num(a.valid ? double(a.nB) / a.valid : NAN);
  o.f(",\"max_run\":%" PRIu64 ",\"events\":%" PRIu64 ",\"merge_gap\":%u,\"nonfinite\":%" PRIu64 ",\"zero_valued\":%" PRIu64, a.max_run, a.nclusters, opt.merge_gap,
      a.nonfinite, a.zero);
  o.raw(",\"abs_diff_from_block_mean\":"); put_quant(o, q, a.vt.mul);
  o.f(",\"amplitude_sigma_hist\":{\"lt10\":%" PRIu64 ",\"10_100\":%" PRIu64 ",\"100_1000\":%" PRIu64 ",\"ge1000\":%" PRIu64 ",\"unknown\":%" PRIu64 "}",
      a.hist_sigma[0], a.hist_sigma[1], a.hist_sigma[2], a.hist_sigma[3], a.hist_sigma[4]);
  // 10 分位: share = 全異常のうちその区間に入る割合（合計 1）、rate = その区間の異常率（件数 ÷ 点数）
  auto rate = decile_rates(a);
  o.raw(",\"anomaly_rate_by_decile\":[");
  for (int k = 0; k < 10; ++k) { if (k) o.raw(","); if (std::isfinite(rate[k])) o.f("%.5f", rate[k]); else o.raw("null"); }
  // 張り付き候補の値を除いた異常率（スパイクなど、張り付き以外の異常がどこで増えたかを見る）。候補が無ければ上と同じ
  {
    double c10[10], p10[10];
    decile_counts(a, c10, p10);
    o.raw("],\"anomaly_rate_by_decile_excluding_stuck\":[");
    for (int k = 0; k < 10; ++k) {
      if (k) o.raw(",");
      if (!(p10[k] > 0)) { o.raw("null"); continue; }
      double c = c10[k];
      for (auto& si : a.stuck) c -= double(si.dec[k]);
      o.f("%.5f", std::max(0.0, c) / p10[k]);
    }
  }
  o.raw("],\"anomaly_share_by_decile\":[");
  for (int k = 0; k < 10; ++k) { if (k) o.raw(","); o.f("%.3f", dec[k]); }
  o.raw("],\"stuck_value_candidates\":[");
  for (size_t i = 0; i < a.stuck.size(); ++i) {
    const auto& si = a.stuck[i];
    if (i) o.raw(",");
    o.raw("{\"value\":"); put_value(o, si.raw, a.vt);
    o.f(",\"count\":%" PRIu64 ",\"share\":%.4f", si.count, double(si.count) / a.nB);
    if (si.first != UINT64_MAX) {
      o.f(",\"first_index\":%" PRIu64 ",\"last_index\":%" PRIu64, si.first, si.last);
      a.ta.put(o, "first_time", si.first); a.ta.put(o, "last_time", si.last);
    }
    o.raw(",\"count_by_decile\":[");
    for (int k = 0; k < 10; ++k) { if (k) o.raw(","); o.f("%" PRIu64, si.dec[k]); }
    o.f("],\"also_mainline_min_or_max\":%s}", a.stats && (si.raw == a.gmin || si.raw == a.gmax) ? "true" : "false");
  }
  o.f("],\"top_events_order\":\"abs_diff_desc\",\"top_events_excluded_stuck_events\":%" PRIu64, a.stuck_events);
  o.f(",\"top_events_shown\":%zu,\"top_events\":[", a.top.size());
  for (size_t i = 0; i < a.top.size(); ++i) { if (i) o.raw(","); put_event(o, a.top[i], a); }
  o.raw("]}");
  // step_candidates（版 3: ブロックごとに最大の 1 つと件数）。
  // level_shift = 次のブロックの本線平均 − 前のブロックの本線平均。|level_shift| ≥ |jump|/2 なら persistent
  // （M 点より長いスパイクもステップと判定されるが、戻るので水準は変わらない）
  const auto steps = step_list(a);
  {
    std::vector<size_t> pick(steps.size());
    for (size_t i = 0; i < pick.size(); ++i) pick[i] = i;
    std::sort(pick.begin(), pick.end(), [&](size_t x, size_t y) {
      if (steps[x].persistent != steps[y].persistent) return steps[x].persistent > steps[y].persistent;
      double ax = std::fabs(steps[x].jump), ay = std::fabs(steps[y].jump);
      return ax != ay ? ax > ay : x < y;
    });
    if (pick.size() > opt.max_steps) pick.resize(opt.max_steps);
    std::sort(pick.begin(), pick.end());
    size_t np = 0; uint64_t nst = 0;
    for (auto& st : steps) { np += st.persistent; nst += st.n; }
    o.f(",\"step_candidates_blocks\":%zu,\"step_candidates_persistent\":%zu,\"step_count_total\":%" PRIu64 ",\"step_candidates_shown\":%zu,\"step_candidates\":[",
        steps.size(), np, nst, pick.size());
    for (size_t r = 0; r < pick.size(); ++r) {
      const auto& st = steps[pick[r]];
      if (r) o.raw(",");
      o.f("{\"index\":%" PRIu64, st.index);
      a.ta.put(o, "time", st.index);
      o.raw(",\"jump\":"); o.num(st.jump * a.vt.mul);
      o.raw(",\"level_shift\":"); o.num(st.shift * a.vt.mul);
      o.f(",\"persistent\":%s,\"steps_in_block\":%u}", st.persistent ? "true" : "false", st.n);
    }
    o.raw("]");
  }
  // notable_blocks / blocks
  if (opt.all_blocks) {
    o.raw(",\"blocks\":[");
    for (size_t i = 0; i < a.blocks.size(); ++i) { if (i) o.raw(","); put_block(o, a.blocks[i], a, nullptr); }
    o.raw("]}");
    return;
  }
  o.f(",\"notable_blocks_rule\":\"top %zu by anomalies | mean/range |z|>=4 vs +-5 block median (top/bottom %zu); 'step' is added when the block also has a persistent step; step-only blocks are omitted (see step_candidates); min_index/max_index = first mainline point with that value\""
      ",\"notable_blocks_total\":%zu,\"notable_blocks\":[", opt.top_blocks, opt.outliers, a.notable_total);
  for (size_t r = 0; r < a.notable.size(); ++r) {
    if (r) o.raw(",");
    put_block(o, a.blocks[a.notable[r]], a, &a.why[a.notable[r]]);
    if (a.nmin_idx[r] >= 0 || a.nmax_idx[r] >= 0) {   // 末尾の } の前に位置を足す
      o.s.pop_back();
      o.raw(",\"min_index\":"); if (a.nmin_idx[r] >= 0) o.f("%" PRId64, a.nmin_idx[r]); else o.raw("null");
      if (a.nmin_idx[r] >= 0) a.ta.put(o, "min_time", static_cast<uint64_t>(a.nmin_idx[r]));
      o.raw(",\"max_index\":"); if (a.nmax_idx[r] >= 0) o.f("%" PRId64, a.nmax_idx[r]); else o.raw("null");
      if (a.nmax_idx[r] >= 0) a.ta.put(o, "max_time", static_cast<uint64_t>(a.nmax_idx[r]));
      o.raw("}");
    }
  }
  o.raw("]}");
}

// ------------------------------------------------------------------ compare
static void pair_num(Out& o, double x, double y) { o.raw("["); o.num(x); o.raw(","); o.num(y); o.raw("]"); }
static void pair_u(Out& o, uint64_t x, uint64_t y) { o.f("[%" PRIu64 ",%" PRIu64 "]", x, y); }

static int compare_json(Out& o, Analysis& A, Analysis& B, const Opt& opt) {
  o.raw("{\"schema_version\":1,\"command\":\"compare\",\"files\":["); o.str(A.path); o.raw(","); o.str(B.path); o.raw("]");
  Analysis* ab[2] = {&A, &B};
  o.raw(",\"health\":[");
  for (int i = 0; i < 2; ++i) {
    if (i) o.raw(",");
    o.raw("{");
    if (!ab[i]->opened) o.f("\"status\":\"corrupt\",\"valid_samples\":0,\"reason\":\"%s\"", fail_name(ab[i]->stop_reason));
    else { o.f("\"format_version\":%d,", ab[i]->fi.version); put_health(o, *ab[i]); }
    o.raw("}");
  }
  o.raw("]");
  if (!A.opened || !B.opened) { o.raw(",\"error\":\"cannot_open\"}"); return 2; }
  o.raw(",\"series\":["); put_series(o, A); o.raw(","); put_series(o, B); o.raw("]");
  // 設定の違い（sigma0 は除外。両方の値を並べるだけ）
  const FileInfo &fa = A.fi, &fb = B.fi;
  std::string diff;
  Out d;
  auto add = [&](const char* k, double x, double y) { if (x != y) { if (!d.s.empty()) d.raw(","); d.f("\"%s\":", k); pair_num(d, x, y); } };
  auto addb = [&](const char* k, bool x, bool y) { if (x != y) { if (!d.s.empty()) d.raw(","); d.f("\"%s\":[%s,%s]", k, x ? "true" : "false", y ? "true" : "false"); } };
  bool known = fa.has_config && fb.has_config;
  if (known) {
    add("k", fa.k, fb.k); addb("adaptive", fa.adaptive, fb.adaptive); add("M", fa.M, fb.M); add("L", fa.L, fb.L); add("step_rule", fa.step_rule, fb.step_rule);
    addb("separate", fa.separate, fb.separate);
  }
  if (fa.dtype != fb.dtype) { if (!d.s.empty()) d.raw(","); d.f("\"dtype\":[\"%s\",\"%s\"]", fa.dtype == DType::F32 ? "f32" : "i32", fb.dtype == DType::F32 ? "f32" : "i32"); }
  if (A.vt.sc != B.vt.sc) { if (!d.s.empty()) d.raw(","); d.f("\"scale_exp\":[%d,%d]", A.vt.sc, B.vt.sc); }
  const bool mism = !d.s.empty();
  o.f(",\"config_known\":%s,\"config_mismatch\":%s,\"config_diff\":{%s}", known ? "true" : "false", mism ? "true" : "false", d.s.c_str());
  o.raw(",\"detectors\":["); put_detector(o, A); o.raw(","); put_detector(o, B); o.raw("]");
  o.raw(",\"sigma0_raw\":"); pair_num(o, fa.sigma0, fb.sigma0);
  o.raw(",\"sigma0_approx\":"); pair_num(o, A.sigma_value * A.vt.mul, B.sigma_value * B.vt.mul);
  if (mism && opt.strict) { o.raw(",\"error\":\"config_mismatch\",\"note\":\"--strict: comparison not performed\"}"); return 3; }
  if (mism) o.raw(",\"warning\":\"detector config differs; anomaly counts are not directly comparable\"");
  // 異常
  Quant qa = quantiles(A), qb = quantiles(B);
  o.raw(",\"detected_anomalies\":{\"count\":"); pair_u(o, A.nB, B.nB);
  o.f(",\"delta\":%" PRId64 ",\"rate\":", static_cast<int64_t>(B.nB) - static_cast<int64_t>(A.nB));
  double ra = A.valid ? double(A.nB) / A.valid : NAN, rb = B.valid ? double(B.nB) / B.valid : NAN;
  pair_num(o, ra, rb);
  o.raw(",\"rate_ratio\":"); o.num(ra > 0 ? rb / ra : NAN);
  o.raw(",\"max_run\":"); pair_u(o, A.max_run, B.max_run);
  o.raw(",\"events\":"); pair_u(o, A.nclusters, B.nclusters);
  o.raw(",\"abs_diff_from_block_mean\":{");
  const double ma = A.vt.mul, mb = B.vt.mul;
  o.raw("\"p50\":"); pair_num(o, qa.p50 * ma, qb.p50 * mb); o.raw(",\"p90\":"); pair_num(o, qa.p90 * ma, qb.p90 * mb);
  o.raw(",\"p99\":"); pair_num(o, qa.p99 * ma, qb.p99 * mb); o.raw(",\"max\":"); pair_num(o, qa.max * ma, qb.max * mb); o.raw("}");
  o.raw(",\"amplitude_sigma_hist\":{");
  const char* hn[5] = {"lt10", "10_100", "100_1000", "ge1000", "unknown"};
  for (int k = 0; k < 5; ++k) { if (k) o.raw(","); o.f("\"%s\":", hn[k]); pair_u(o, A.hist_sigma[k], B.hist_sigma[k]); }
  o.raw("}}");
  // 張り付き値（0 落ち・レール）
  int64_t stuck_delta = 0;
  o.raw(",\"stuck_values\":{\"zero_valued\":"); pair_u(o, A.zero, B.zero);
  {
    auto sa = stuck_values(A, 5), sb = stuck_values(B, 5);
    std::vector<uint32_t> keys;
    for (auto& s : sa) keys.push_back(s.raw);
    for (auto& s : sb) if (std::find(keys.begin(), keys.end(), s.raw) == keys.end()) keys.push_back(s.raw);
    o.raw(",\"candidates\":[");
    for (size_t i = 0; i < keys.size(); ++i) {
      if (i) o.raw(",");
      auto ca = A.freq.find(keys[i]), cb = B.freq.find(keys[i]);
      uint64_t na = ca == A.freq.end() ? 0 : ca->second, nb2 = cb == B.freq.end() ? 0 : cb->second;
      o.raw("{\"value\":"); put_value(o, keys[i], A.vt);
      o.raw(",\"count\":"); pair_u(o, na, nb2);
      o.f(",\"delta\":%" PRId64 "}", static_cast<int64_t>(nb2) - static_cast<int64_t>(na));
      stuck_delta += static_cast<int64_t>(nb2) - static_cast<int64_t>(na);
    }
    o.raw("]}");
  }
  // 異常件数の差の内訳: 張り付き候補の値（両ファイルの候補の和集合）と、それ以外（スパイク・ステップ・ドロップアウト等）
  {
    const int64_t tot = static_cast<int64_t>(B.nB) - static_cast<int64_t>(A.nB);
    o.f(",\"delta_breakdown\":{\"total\":%" PRId64 ",\"stuck_values\":%" PRId64 ",\"other\":%" PRId64
        ",\"note\":\"delta = B - A; stuck_values = sum of deltas over stuck_values.candidates; other = the rest (spikes, steps, dropouts...)\"}",
        tot, stuck_delta, tot - stuck_delta);
  }
  // 位置の偏り（全体を 10 等分）。rate = 区間の異常率（件数 ÷ 点数）、share = 全異常のうちその区間に入る割合
  {
    auto put10 = [&](const std::vector<double>& v, const char* fmt) {
      o.raw("[");
      for (int k = 0; k < 10; ++k) { if (k) o.raw(","); if (std::isfinite(v[k])) o.f(fmt, v[k]); else o.raw("null"); }
      o.raw("]");
    };
    auto ra10 = decile_rates(A), rb10 = decile_rates(B), da = deciles(A), db = deciles(B);
    double mx = 0; int at = 0;
    for (int k = 0; k < 10; ++k) if (std::isfinite(ra10[k]) && std::isfinite(rb10[k]) && std::fabs(rb10[k] - ra10[k]) > mx) { mx = std::fabs(rb10[k] - ra10[k]); at = k; }
    o.raw(",\"position_bias\":{\"anomaly_rate_by_decile\":["); put10(ra10, "%.5f"); o.raw(","); put10(rb10, "%.5f");
    o.raw("],\"anomaly_share_by_decile\":["); put10(da, "%.3f"); o.raw(","); put10(db, "%.3f");
    o.f("],\"max_rate_shift\":%.5f,\"at_decile\":%d}", mx, at);
  }
  // 差が出ている範囲: 8 ブロックの窓ごとに B 件数の差を見て、|差| > 4·sqrt(合計+1) の窓を連結（間 1 窓まで）。|差| の大きい順に 5 件、開始順に並べる
  {
    const size_t W = 8;
    size_t nbk = 0;
    for (auto* x : ab) if (!x->blocks.empty()) nbk = std::max<size_t>(nbk, x->blocks.back().base / kBlock + 1);
    std::vector<uint64_t> ca(nbk, 0), cb(nbk, 0), pa(nbk, 0), pb(nbk, 0);
    for (auto& b : A.blocks) { ca[b.base / kBlock] = b.nb; pa[b.base / kBlock] = b.n; }
    for (auto& b : B.blocks) { cb[b.base / kBlock] = b.nb; pb[b.base / kBlock] = b.n; }
    struct Rg { size_t w0, w1; int64_t d; uint64_t na, nb, ptsa, ptsb; };
    std::vector<Rg> rg;
    const size_t nw = (nbk + W - 1) / W;
    size_t last_flag = SIZE_MAX;
    for (size_t w = 0; w < nw; ++w) {
      uint64_t sa2 = 0, sb2 = 0, qa2 = 0, qb2 = 0;
      for (size_t i = w * W; i < std::min(nbk, (w + 1) * W); ++i) { sa2 += ca[i]; sb2 += cb[i]; qa2 += pa[i]; qb2 += pb[i]; }
      if (!qa2 || !qb2) continue;   // どちらかが読めない窓は比べない
      int64_t dd = static_cast<int64_t>(sb2) - static_cast<int64_t>(sa2);
      if (std::fabs(double(dd)) <= 4.0 * std::sqrt(double(sa2 + sb2) + 1.0)) continue;
      if (!rg.empty() && last_flag != SIZE_MAX && w - last_flag <= 2 && (rg.back().d > 0) == (dd > 0)) {
        auto& r = rg.back(); r.w1 = w; r.d += dd; r.na += sa2; r.nb += sb2; r.ptsa += qa2; r.ptsb += qb2;
      } else rg.push_back({w, w, dd, sa2, sb2, qa2, qb2});
      last_flag = w;
    }
    const size_t nrg = rg.size();
    std::stable_sort(rg.begin(), rg.end(), [](const Rg& x, const Rg& y) { return std::llabs(x.d) > std::llabs(y.d); });
    if (rg.size() > 5) rg.resize(5);
    std::sort(rg.begin(), rg.end(), [](const Rg& x, const Rg& y) { return x.w0 < y.w0; });
    o.f(",\"changed_ranges_rule\":\"windows of %zu blocks where |count_b - count_a| > 4*sqrt(count_a + count_b + 1), merged across gaps of <= 1 window with the same sign; top 5 by |delta|, sorted by start\""
        ",\"changed_ranges_total\":%zu,\"changed_ranges\":[", W, nrg);
    for (size_t r = 0; r < rg.size(); ++r) {
      const auto& x = rg[r];
      if (r) o.raw(",");
      uint64_t st = x.w0 * W * kBlock, en = std::min<uint64_t>((x.w1 + 1) * W * kBlock, std::max(A.seen, B.seen));
      o.f("{\"start\":%" PRIu64 ",\"end\":%" PRIu64, st, en);
      A.ta.put(o, "start_time", st); A.ta.put_dur(o, "duration_s", en - st);
      o.raw(",\"anomalies\":"); pair_u(o, x.na, x.nb);
      o.f(",\"delta\":%" PRId64 ",\"rate\":", x.d); pair_num(o, double(x.na) / x.ptsa, double(x.nb) / x.ptsb);
      o.raw("}");
    }
    o.raw("]");
  }
  // 本線とステップ
  o.raw(",\"mainline\":{\"stats_available\":");
  o.f("[%s,%s]", A.stats ? "true" : "false", B.stats ? "true" : "false");
  o.raw(",\"mean\":"); pair_num(o, gmean(A) * ma, gmean(B) * mb);
  if (A.stats && B.stats) {
    o.raw(",\"min\":["); put_value(o, A.gmin, A.vt); o.raw(","); put_value(o, B.gmin, B.vt);
    o.raw("],\"max\":["); put_value(o, A.gmax, A.vt); o.raw(","); put_value(o, B.gmax, B.vt); o.raw("]");
    auto idxv = [&](int64_t v) { if (v >= 0) o.f("%" PRId64, v); else o.raw("null"); };
    o.raw(",\"min_index\":["); idxv(A.gmin_idx); o.raw(","); idxv(B.gmin_idx);
    o.raw("],\"max_index\":["); idxv(A.gmax_idx); o.raw(","); idxv(B.gmax_idx); o.raw("]");
  }
  uint64_t sa = 0, sb = 0, pa = 0, pb = 0;
  for (auto& st : step_list(A)) { sa += st.n; pa += st.persistent; }
  for (auto& st : step_list(B)) { sb += st.n; pb += st.persistent; }
  o.raw("},\"step_count\":"); pair_u(o, sa, sb);
  o.raw(",\"persistent_step_blocks\":"); pair_u(o, pa, pb);
  o.raw("}");
  return 0;
}

// ------------------------------------------------------------------ zoom
static int zoom(const std::string& path, uint64_t start, uint64_t count, bool csv, StreamDecoder& sd, Out& o, double& ms) {
  auto t0 = std::chrono::steady_clock::now();
  FileSrc src; src.f = splog_platform::u8fopen(path, "rb");
  if (!src.f) { std::fprintf(stderr, "cannot open %s\n", path.c_str()); return 2; }
  std::setvbuf(src.f, g_vbuf[0], _IOFBF, 1 << 16);   // 範囲読みなのでバッファは小さく
  Analysis a; a.path = path;
  if (!sd.open(src.reader())) {
    o.f("{\"schema_version\":1,\"command\":\"zoom\",\"status\":\"corrupt\",\"reason\":\"%s\"}", fail_name(sd.fail_reason()));
    std::fclose(src.f); return 1;
  }
  a.fi = sd.info();
  a.vt = vt_of(a.fi); a.ta.init(a.fi);
  const DType dt = a.fi.dtype;
  // 索引（ヘッダだけ辿る、1,000 万点で約 1 ms）。破損ヘッダで止まっても、そこまでの索引は使える
  static uint64_t ib[4096];
  BlockIndex idx; idx.reset(ib, 4096);
  sd.build_index(idx);
  Status ist = sd.status();
  const uint64_t avail = idx.total;   // ヘッダで確認できた点数
  std::vector<uint32_t> val(count);
  std::vector<uint8_t> flag(count, 0), have(count, 0);
  struct Bad { uint64_t block, s, e; Fail r; };
  std::vector<Bad> bad;
  Status st = Status::Ok;
  uint64_t end = start + count;
  // ブロックごとに復元。壊れたブロックは理由を記録して次へ
  for (uint64_t b = start / kBlock; b * kBlock < end; ++b) {
    uint64_t s = std::max<uint64_t>(start, b * kBlock), e = std::min<uint64_t>(end, (b + 1) * kBlock);
    if (ist != Status::Ok && s >= avail) {   // 索引の先（切れ・破損ヘッダ）
      if (ist == Status::Corrupt) { bad.push_back({b, s, end, sd.fail_reason() == Fail::None ? Fail::HeaderCrc : sd.fail_reason()}); st = Status::Corrupt; }
      else st = Status::Truncated;
      break;
    }
    size_t got = sd.decode_range(s, e - s, val.data() + (s - start), &idx, flag.data() + (s - start));
    if (got == SIZE_MAX) {
      bad.push_back({b, s, e, sd.fail_reason()});
      st = Status::Corrupt;
      if (!fail_is_payload(sd.fail_reason())) break;
      continue;
    }
    std::memset(have.data() + (s - start), 1, got);
    if (got < e - s) { if (st == Status::Ok) st = sd.status() == Status::Ok ? Status::Ok : sd.status(); break; }   // データ末尾
  }
  if (ist == Status::Corrupt && st == Status::Ok && end > avail) st = Status::Corrupt;
  uint64_t nret = 0;
  for (uint64_t i = 0; i < count; ++i) nret += have[i];
  // 実際のデータ末尾（範囲がはみ出した場合）
  uint64_t data_end = avail;
  std::fclose(src.f);
  ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  if (csv) {
    o.f("# schema_version=1 command=zoom start=%" PRIu64 " end=%" PRIu64 " status=%s returned=%" PRIu64 "\n", start, end, status_name(st), nret);
    if (a.fi.has_config) o.f("# detector k=%g adaptive=%d sigma0_raw=%.9g M=%u L=%u step_rule=%g\n", a.fi.k, a.fi.adaptive, a.fi.sigma0, a.fi.M, a.fi.L, a.fi.step_rule);
    if (a.vt.sc) o.f("# value = stored integer * 10^%d (values below are already scaled)\n", a.vt.sc);
    if (a.ta.has_time()) o.f("# time start=%s period_s=%.15g (time of index i = file start + i * period_s)\n", a.ta.at(start).c_str(), a.ta.p);
    for (auto& x : bad) o.f("# corrupt block=%" PRIu64 " start=%" PRIu64 " end=%" PRIu64 " reason=%s\n", x.block, x.s, x.e, fail_name(x.r));
    o.raw(dt == DType::F32 ? "index,value,bits,is_anomaly\n" : "index,value,is_anomaly\n");
    for (uint64_t i = 0; i < count; ++i) {
      if (!have[i]) continue;
      uint32_t r = val[i];
      if (dt == DType::F32) {
        float x; std::memcpy(&x, &r, 4);
        if (std::isnan(x)) o.f("%" PRIu64 ",NaN,0x%08x,%d\n", start + i, r, flag[i]);
        else if (std::isinf(x)) o.f("%" PRIu64 ",%s,0x%08x,%d\n", start + i, x > 0 ? "Inf" : "-Inf", r, flag[i]);
        else o.f("%" PRIu64 ",%.9g,0x%08x,%d\n", start + i, static_cast<double>(x), r, flag[i]);
      } else {
        if (a.vt.sc) o.f("%" PRIu64 ",%s,%d\n", start + i, splog_io::scaled_int_str(static_cast<int32_t>(r), a.vt.sc).c_str(), flag[i]);
        else o.f("%" PRIu64 ",%" PRId32 ",%d\n", start + i, static_cast<int32_t>(r), flag[i]);
      }
    }
    return st == Status::Ok ? 0 : 1;
  }
  o.f("{\"schema_version\":1,\"command\":\"zoom\",\"file\":"); o.str(path);
  o.f(",\"dtype\":\"%s\",\"start\":%" PRIu64 ",\"end\":%" PRIu64 ",\"status\":\"%s\",\"returned\":%" PRIu64, dt == DType::F32 ? "f32" : "i32", start, end,
      status_name(st), nret);
  if (end > data_end && ist == Status::Ok) o.f(",\"data_end\":%" PRIu64, data_end);
  if (a.vt.sc) o.f(",\"scale_exp\":%d", a.vt.sc);
  if (a.fi.has_meta && a.fi.meta.unit[0]) { o.raw(",\"unit\":"); o.str(a.fi.meta.unit); }
  if (a.ta.has_time()) {   // 行ごとの時刻は start_time + (index − start) × period_s
    o.raw(",\"start_time\":"); o.str(a.ta.at(start));
    o.f(",\"period_s\":%.15g", a.ta.p);
    o.raw(",\"time_rule\":\"time of row = start_time + (index - start) * period_s (restart at time_jump_in_range if present)\"");
    if (a.ta.approx_after(end)) o.f(",\"times_approximate_from_index\":%" PRIu64, a.ta.first_irregular);
    for (int k = 0; k < a.ta.na; ++k)   // 範囲の途中に時刻の飛びがあれば、行の時刻は単純な start_time + Δ·period にならない
      if (a.ta.aidx[k] > start && a.ta.aidx[k] < end) {
        o.f(",\"time_jump_in_range\":{\"index\":%" PRIu64 ",\"time\":", a.ta.aidx[k]); o.str(a.ta.at(a.ta.aidx[k])); o.raw("}");
        break;
      }
  }
  a.sigma_value = a.fi.sigma0 * ulp_near(NAN, dt);
  o.raw(",\"detector\":");
  if (a.fi.has_config) {   // zoom では全体平均を読まないので sigma0_approx は出さない
    o.f("{\"known\":true,\"k\":"); o.num(a.fi.k);
    o.f(",\"adaptive\":%s,\"sigma0_raw\":", a.fi.adaptive ? "true" : "false"); o.num(a.fi.sigma0);
    o.f(",\"M\":%u,\"L\":%u,\"step_rule\":", a.fi.M, a.fi.L); o.num(a.fi.step_rule); o.raw("}");
  } else o.raw("{\"known\":false}");
  o.raw(",\"corrupt_blocks\":[");
  for (size_t i = 0; i < bad.size(); ++i) {
    if (i) o.raw(",");
    o.f("{\"block\":%" PRIu64 ",\"start\":%" PRIu64 ",\"end\":%" PRIu64 ",\"reason\":\"%s\"}", bad[i].block, bad[i].s, bad[i].e, fail_name(bad[i].r));
  }
  o.raw(dt == DType::F32 ? "],\"columns\":[\"index\",\"value\",\"bits\",\"is_anomaly\"],\"rows\":[" : "],\"columns\":[\"index\",\"value\",\"is_anomaly\"],\"rows\":[");
  bool first = true;
  for (uint64_t i = 0; i < count; ++i) {
    if (!have[i]) continue;
    if (!first) o.raw(",");
    first = false;
    uint32_t r = val[i];
    if (dt == DType::F32) {
      float x; std::memcpy(&x, &r, 4);
      o.f("[%" PRIu64 ",", start + i);
      if (std::isnan(x)) o.raw("\"NaN\"");
      else if (std::isinf(x)) o.raw(x > 0 ? "\"Inf\"" : "\"-Inf\"");
      else o.f("%.9g", static_cast<double>(x));
      o.f(",\"0x%08x\",%d]", r, flag[i]);
    } else {
      if (a.vt.sc) o.f("[%" PRIu64 ",%s,%d]", start + i, splog_io::scaled_int_str(static_cast<int32_t>(r), a.vt.sc).c_str(), flag[i]);
      else o.f("[%" PRIu64 ",%" PRId32 ",%d]", start + i, static_cast<int32_t>(r), flag[i]);
    }
  }
  o.raw("]}");
  return st == Status::Ok ? 0 : 1;
}

// ------------------------------------------------------------------ decode
// 値をそのまま書き出す。csv: index[,time],value（値は正確: 小数は格納した桁、float は最短の往復表現）
// raw: 格納した 4 バイト（i32/f32）。raw-src: 元の型（i16/u16 は 2 バイト、f64 は 8 バイト。元がテキストなら不可）
// 壊れたブロックは、csv では飛ばして続け（標準エラーに報告）、raw/raw-src ではそこで止める。
static int decode_cmd(const std::string& path, uint64_t start, uint64_t count, bool has_range, const std::string& fmt,
                      const std::string& outp, StreamDecoder& sd) {
  FileSrc src; src.f = splog_platform::u8fopen(path, "rb");
  if (!src.f) { std::fprintf(stderr, "cannot open %s\n", path.c_str()); return 2; }
  std::setvbuf(src.f, g_vbuf[0], _IOFBF, sizeof g_vbuf[0]);
  if (!sd.open(src.reader())) { std::fprintf(stderr, "corrupt file header (%s)\n", fail_name(sd.fail_reason())); std::fclose(src.f); return 1; }
  const FileInfo fi = sd.info();
  const VT vt = vt_of(fi);
  TimeAxis ta; ta.init(fi);
  const SrcType srct = fi.has_meta ? fi.meta.src : SrcType::Unknown;
  if (fmt == "raw-src" && (srct == SrcType::Text || srct == SrcType::Unknown)) {
    std::fprintf(stderr, "raw-src: the source type is %s; use --format csv or raw\n", srct == SrcType::Text ? "text (CSV)" : "unknown (format v1-v3)");
    std::fclose(src.f); return 2;
  }
  static uint64_t ib[4096];
  BlockIndex idx; idx.reset(ib, 4096);
  sd.build_index(idx);
  const Status ist = sd.status();
  const uint64_t avail = idx.total;
  if (!has_range) { start = 0; count = avail; }
  const uint64_t end = start + count;
  FILE* out = stdout;
  if (!outp.empty() && outp != "-") { out = splog_platform::u8fopen(outp, "wb"); if (!out) { std::fprintf(stderr, "cannot create %s\n", outp.c_str()); std::fclose(src.f); return 2; } }
  const bool csv = fmt == "csv";
  std::string line;
  if (csv) {
    line = ta.has_time() ? "index,time,value\n" : "index,value\n";
    std::fwrite(line.data(), 1, line.size(), out);
  }
  static uint32_t val[kBlock];
  int rc = 0;
  uint64_t written = 0;
  std::string buf;
  buf.reserve(1 << 20);
  auto flush = [&] { if (!buf.empty()) { std::fwrite(buf.data(), 1, buf.size(), out); buf.clear(); } };
  for (uint64_t b = start / kBlock; b * kBlock < end; ++b) {
    const uint64_t s = std::max<uint64_t>(start, b * kBlock), e = std::min<uint64_t>(end, (b + 1) * kBlock);
    if (s >= avail) {
      if (ist != Status::Ok) { std::fprintf(stderr, "%s from index %" PRIu64 " (block %" PRIu64 "); the rest is unreadable\n", ist == Status::Truncated ? "truncated" : "corrupt", s, b); rc = 1; }
      break;
    }
    const size_t got = sd.decode_range(s, e - s, val, &idx, nullptr);
    if (got == SIZE_MAX) {
      std::fprintf(stderr, "corrupt block %" PRIu64 " [%" PRIu64 ", %" PRIu64 ") reason=%s%s\n", b, s, e, fail_name(sd.fail_reason()),
                   csv && fail_is_payload(sd.fail_reason()) ? " (skipped)" : "");
      rc = 1;
      if (csv && fail_is_payload(sd.fail_reason())) continue;
      break;
    }
    for (size_t k = 0; k < got; ++k) {
      const uint64_t i = s + k;
      const uint32_t r = val[k];
      if (csv) {
        char nb[32];
        int n = std::snprintf(nb, sizeof nb, "%" PRIu64 ",", i);
        buf.append(nb, static_cast<size_t>(n));
        if (ta.has_time()) { buf += ta.at(i); buf += ','; }
        if (vt.dt == DType::I32) {
          if (vt.sc) buf += splog_io::scaled_int_str(static_cast<int32_t>(r), vt.sc);
          else { n = std::snprintf(nb, sizeof nb, "%" PRId32, static_cast<int32_t>(r)); buf.append(nb, static_cast<size_t>(n)); }
        } else {
          float x; std::memcpy(&x, &r, 4);
          if (std::isnan(x)) buf += "NaN";
          else if (std::isinf(x)) buf += x > 0 ? "Inf" : "-Inf";
          else buf += splog_io::shortest_float(x);
        }
        buf += '\n';
      } else if (fmt == "raw" || srct == SrcType::I32 || srct == SrcType::F32) {
        buf.append(reinterpret_cast<const char*>(&r), 4);
      } else if (srct == SrcType::I16 || srct == SrcType::U16) {
        const int32_t v = static_cast<int32_t>(r);
        const bool fits = srct == SrcType::I16 ? (v >= -32768 && v <= 32767) : (v >= 0 && v <= 65535);
        if (!fits) { std::fprintf(stderr, "value %d at index %" PRIu64 " does not fit the source type\n", v, i); rc = 1; break; }
        const uint16_t u = static_cast<uint16_t>(v);
        const char two[2] = {static_cast<char>(u & 0xFF), static_cast<char>(u >> 8)};
        buf.append(two, 2);
      } else {   // f64
        float x; std::memcpy(&x, &r, 4);
        const double d = static_cast<double>(x);
        buf.append(reinterpret_cast<const char*>(&d), 8);
      }
      ++written;
    }
    if (buf.size() > (1u << 20) - 65536) flush();
    if (got < e - s) { if (sd.status() != Status::Ok) rc = 1; break; }
  }
  flush();
  std::fclose(src.f);
  if (out != stdout && std::fclose(out) != 0) { std::fprintf(stderr, "write failed\n"); return 2; }
  if (out == stdout) std::fflush(stdout);
  std::fprintf(stderr, "decoded %" PRIu64 " points\n", written);
  return rc;
}

// ------------------------------------------------------------------ main
static void usage() {
  std::fprintf(stderr,
               "usage:\n"
               "  splog-cli summary <file> [--top-events N] [--top-blocks N] [--max-steps N] [--max-notable N] [--all-blocks] [--all-events] [--merge-gap n] [--no-verify-a] [--timing]\n"
               "  splog-cli compare <a> <b> [--strict] [--merge-gap n] [--no-verify-a] [--timing]\n"
               "  splog-cli zoom <file> (--start i --count n | --center i --window w) [--json|--csv] [--timing]\n"
               "  splog-cli decode <file> [--start i --count n] [--format csv|raw|raw-src] [--out path]\n"
               "exit: 0 ok, 1 file truncated/corrupt (output still written), 2 usage/IO error, 3 compare --strict config mismatch\n");
}

#ifdef SPLOG_EMBED
int splog_cli_main(int argc, char** argv) {   // 単体ツール splog の summary / compare / zoom / decode
#else
int main(int argc0, char** argv0) {
  splog_platform::Args ua; splog_platform::utf8_args(argc0, argv0, ua);   // Windows でも引数を UTF-8 で
  int argc = ua.argc; char** argv = ua.argv;
#endif
  // 標準出力はバイナリにする。テキストのままだと Windows では改行が CRLF に変わり、
  // 他の OS と出力が揃わない（decode の csv、zoom --csv、JSON）。raw の書き出しも壊さない
  splog_platform::set_binary_stdout();
  if (argc < 3) { usage(); return 2; }
  std::string cmd = argv[1];
  std::vector<std::string> pos;
  Opt opt;
  bool csv = false, has_start = false, has_center = false;
  std::string dfmt = "csv", outp;
  uint64_t start = 0, count = 0, center = 0, window = 0;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> uint64_t {
      if (i + 1 >= argc) { usage(); std::exit(2); }
      char* e; unsigned long long v = std::strtoull(argv[++i], &e, 10);
      if (*e) { std::fprintf(stderr, "bad number: %s\n", argv[i]); std::exit(2); }
      return v;
    };
    if (a == "--merge-gap") opt.merge_gap = static_cast<uint32_t>(next());
    else if (a == "--top-events") opt.top_events = next();
    else if (a == "--top-blocks") opt.top_blocks = next();
    else if (a == "--max-steps") opt.max_steps = next();
    else if (a == "--max-notable") opt.max_notable = next();
    else if (a == "--all-blocks") opt.all_blocks = true;
    else if (a == "--all-events") opt.all_events = true;
    else if (a == "--no-verify-a") opt.verify_a = false;
    else if (a == "--strict") opt.strict = true;
    else if (a == "--timing") opt.timing = true;
    else if (a == "--start") { start = next(); has_start = true; }
    else if (a == "--count") count = next();
    else if (a == "--center") { center = next(); has_center = true; }
    else if (a == "--window") window = next();
    else if (a == "--csv") csv = true;
    else if (a == "--json") csv = false;
    else if (a == "--format") { if (i + 1 >= argc) { usage(); return 2; } dfmt = argv[++i]; }
    else if (a == "--out") { if (i + 1 >= argc) { usage(); return 2; } outp = argv[++i]; }
    else if (a.size() > 1 && a[0] == '-' && a[1] == '-') { std::fprintf(stderr, "unknown option %s\n", a.c_str()); usage(); return 2; }
    else pos.push_back(a);
  }
  static uint64_t ws[(256 << 10) / 8];
  if (StreamDecoder::zstd_workspace_size() > sizeof ws) { std::fprintf(stderr, "workspace\n"); return 2; }
  static StreamDecoder sd;
  if (!sd.init(ws, sizeof ws)) { std::fprintf(stderr, "init\n"); return 2; }
  Out o;
  int rc = 0;
  auto t0 = std::chrono::steady_clock::now();
  if (cmd == "summary" && pos.size() == 1) {
    Analysis a;
    if (!analyze(pos[0], opt, a, sd, 0)) { std::fprintf(stderr, "cannot open %s\n", pos[0].c_str()); return 2; }
    summary_json(o, a, opt);
    rc = a.opened && a.st == Status::Ok ? 0 : 1;
  } else if (cmd == "compare" && pos.size() == 2) {
    Analysis A, B;
    if (!analyze(pos[0], opt, A, sd, 0) || !analyze(pos[1], opt, B, sd, 1)) { std::fprintf(stderr, "cannot open\n"); return 2; }
    rc = compare_json(o, A, B, opt);
    if (rc == 0 && (A.st != Status::Ok || B.st != Status::Ok)) rc = 1;
  } else if (cmd == "zoom" && pos.size() == 1) {
    if (has_center) { start = center >= window ? center - window : 0; count = center + window + 1 - start; }   // [c−w, c+w+1)
    else if (!has_start) { usage(); return 2; }
    if (count == 0 || count > (uint64_t(1) << 26)) { std::fprintf(stderr, "count must be 1..67108864\n"); return 2; }
    double ms = 0;
    rc = zoom(pos[0], start, count, csv, sd, o, ms);
  } else if (cmd == "decode" && pos.size() == 1) {
    if (dfmt != "csv" && dfmt != "raw" && dfmt != "raw-src") { usage(); return 2; }
    if (has_start && count == 0) { std::fprintf(stderr, "--count must be >= 1\n"); return 2; }
    return decode_cmd(pos[0], start, count, has_start, dfmt, outp, sd);
  } else { usage(); return 2; }
  double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  if (!csv) o.raw("\n");
  std::fwrite(o.s.data(), 1, o.s.size(), stdout);
  if (opt.timing) std::fprintf(stderr, "elapsed_ms=%.3f output_bytes=%zu\n", ms, o.s.size());
  return rc;
}
