// splog_cli.cpp - summary, comparison and zoom of splog files (JSON schema v1)
//   (also available as "splog summary / compare / zoom / decode"; usage lines below)
//
// Contract (schema v1)
//   - "schema_version": 1 at the root
//   - every index is 0-based; ranges are half-open [start, end). Same for zoom input and output
//   - float32 values are {"value": number|"NaN"|"Inf"|"-Inf", "bits": "0x%08x"}. bits is authoritative; -0.0 is told apart by bits
//   - status is "ok" | "truncated" | "corrupt"; valid_samples is the number of points read correctly
//   - corrupt_blocks is [{"block", "start", "end", "reason"}]. end == null means nothing after it could be read
//   - anomalies are "detected_anomalies" (points the detector put in B), always output together with "detector"
//     (k, adaptive, sigma0, M, L, step_rule)
//   - version 4: "series" holds the source type, decimal digits, unit and time axis. Values are real values
//     (integer x 10^scale_exp). With a time axis, positions get "*_time" (ISO 8601, start + index x period) and
//     lengths get "duration_s"
// The CLI is outside the zero-allocation guarantee (the core StreamDecoder allocates nothing).
//
// (日本語)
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
#include "splog_sha256.hpp"
#include "splog_sign.hpp"
#include "splog_trend.hpp"

#include <algorithm>
#include <thread>
#include <cctype>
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

// ------------------------------------------------------------------ I/O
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

struct Out {   // small JSON writer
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
  void num(double v) {   // derived quantities (means, differences, ...). null if not finite
    if (!std::isfinite(v)) { raw("null"); return; }
    f("%.9g", v);
  }
};

static const char* status_name(Status s) {
  switch (s) { case Status::Ok: return "ok"; case Status::Truncated: return "truncated"; case Status::Corrupt: return "corrupt"; default: return "io_error"; }
}

// How values are written. In version 4 files that store decimals as integers, real value = integer x 10^sc
struct VT { DType dt = DType::I32; int sc = 0; double mul = 1; };
static VT vt_of(const FileInfo& fi) {
  VT v; v.dt = fi.dtype;
  if (fi.has_meta && fi.dtype == DType::I32 && fi.meta.scale_exp) { v.sc = fi.meta.scale_exp; v.mul = std::pow(10.0, v.sc); }
  return v;
}
// Writes a raw 4-byte value. int32 as an integer (an exact decimal if scaled), float32 as {"value", "bits"}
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
  else o.raw(splog_io::shortest_float(x).c_str());   // shortest form that reads back to the same float32 (same as decode)
  o.f(",\"bits\":\"0x%08x\"}", raw);
}
static bool finite_raw(uint32_t raw, DType t) {
  if (t == DType::I32) return true;
  float x; std::memcpy(&x, &raw, 4);
  return std::isfinite(x);
}
// Converts sigma0 (in units of the order-preserving map) to value units near the mainline mean (for reference)
static double ulp_near(double v, DType t) {
  if (t == DType::I32) return 1.0;
  float x = static_cast<float>(std::isfinite(v) ? std::fabs(v) : 1.0);
  return static_cast<double>(std::nextafter(x, INFINITY) - x);
}

// sigma0 is in value units for float32 files with the v0.2 rules (det_ver 2), and in units of the order-preserving map otherwise
static double sigma_unit(const FileInfo& fi, double v) {
  if (fi.dtype == DType::F32 && fi.det_ver >= 2) return 1.0;
  return ulp_near(v, fi.dtype);
}

// Version 5: the stored time of every point, kept compactly for summary / compare (*_time fields).
// A block whose times step by exactly the period keeps only its first time; other blocks keep all their times.
// If the irregular blocks would need more than kMaxPool times, the cache gives up (times fall back to the axis rule).
struct ExactTimes {
  static constexpr size_t kMaxPool = size_t(8) << 20;   // 8M times = 64 MB
  int64_t step = 0;
  bool ok = true;
  uint64_t total = 0;          // points covered
  std::vector<int64_t> first;
  std::vector<int32_t> slot;   // -1: regular
  std::vector<int64_t> pool;
  void add(uint32_t seq, const int64_t* t, uint32_t n) {
    if (!ok) return;
    if (seq != first.size()) { ok = false; return; }
    bool reg = step > 0;
    for (uint32_t i = 1; i < n && reg; ++i) reg = t[i] - t[i - 1] == step;
    if (total % kBlock) { ok = false; return; }   // only the last block may be short
    total += n;
    first.push_back(t[0]);
    if (reg) { slot.push_back(-1); return; }
    if (pool.size() + kBlock > kMaxPool) { ok = false; return; }
    slot.push_back(static_cast<int32_t>(pool.size() / kBlock));
    pool.insert(pool.end(), t, t + n);
    pool.resize((slot.back() + 1) * size_t(kBlock), 0);
  }
  bool has(uint64_t i) const { return ok && i < total; }
  int64_t at(uint64_t i) const {
    const size_t b = static_cast<size_t>(i / kBlock), r = static_cast<size_t>(i % kBlock);
    return slot[b] < 0 ? first[b] + static_cast<int64_t>(r) * step : pool[static_cast<size_t>(slot[b]) * kBlock + r];
  }
};

// Time axis (version 4). Time of point i = start + i x period
struct TimeAxis {
  bool start = false, period = false, naive = true;
  int64_t t0 = 0; double p = 0; int off = 0, frac = 0;
  uint32_t irregular = 0; uint64_t first_irregular = 0;
  int na = 0; uint64_t aidx[SeriesMeta::kAnchors] = {}; int64_t ans[SeriesMeta::kAnchors] = {};
  const ExactTimes* ex = nullptr;   // version 5: stored times (used when set and covering the index)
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
  bool has_time() const { return (start && period) || (ex && ex->ok); }
  // Time (ns). Advances by the period from the previous anchor (the real time of the point after a time jump)
  int64_t ns_at(uint64_t i, int upto = -1) const {
    if (ex && upto < 0 && ex->has(i)) return ex->at(i);
    uint64_t bi = 0; int64_t bt = t0;
    const int lim = upto < 0 ? na : upto;
    for (int k = 0; k < lim; ++k) if (aidx[k] <= i) { bi = aidx[k]; bt = ans[k]; }
    return bt + static_cast<int64_t>(std::llround(double(i - bi) * p * 1e9));
  }
  std::string at(uint64_t i) const {
    const int64_t t = ns_at(i);
    int digits = frac;
    if (ex && ex->has(i)) { int64_t f = t % 1000000000LL; if (f < 0) f = -f; digits = std::max(frac, f == 0 ? 0 : f % 1000000 == 0 ? 3 : f % 1000 == 0 ? 6 : 9); }
    return splog_io::format_iso(t, off, naive, digits);
  }
  bool approx_after(uint64_t end) const { return !(ex && ex->ok) && irregular > static_cast<uint32_t>(na) && first_irregular > 0 && end > first_irregular; }
  // appends ,"key":"time" (does nothing without a time axis)
  void put(Out& o, const char* key, uint64_t i) const { if (has_time()) { o.f(",\"%s\":", key); o.str(at(i)); } }
  void put_dur(Out& o, const char* key, uint64_t n) const { if (period) { o.f(",\"%s\":", key); o.num(double(n) * p); } }
};

// Version 5 time records: the real time of every point of one block (filled by the extension handler while reading)
struct BlockTimes {
  int64_t seq = -1; uint32_t n = 0;
  int64_t t[kBlock] = {};
  static void on_ext(void* u, const ExtRec& r) {
    if (r.type != kExtTime) return;
    BlockTimes* b = static_cast<BlockTimes*>(u);
    b->seq = r.seq; b->n = r.n;
    std::memcpy(b->t, r.times, sizeof(int64_t) * r.n);
  }
  bool has(uint64_t i) const { return seq >= 0 && i / kBlock == static_cast<uint64_t>(seq) && i % kBlock < n; }
  int64_t at(uint64_t i) const { return t[i % kBlock]; }
};
// exact time text: fraction digits are the larger of the file's usual digits and what this value needs
static std::string iso_exact(int64_t ns, const TimeAxis& ta) {
  int64_t f = ns % 1000000000LL; if (f < 0) f = -f;
  const int need = f == 0 ? 0 : f % 1000000 == 0 ? 3 : f % 1000 == 0 ? 6 : 9;
  return splog_io::format_iso(ns, ta.off, ta.naive, std::max(need, ta.frac));
}

// Version 5 order check over the time records (used by verify, and by summary for its "order" section).
// Time without points between two neighbouring points: the step minus one period, or 0 when the step is at most 1.5 periods.
static int64_t time_gap_ns(int64_t from, int64_t to, int64_t period_ns) {
  if (period_ns <= 0 || to <= from) return 0;
  const int64_t step = splog_io::sat_diff(to, from);
  return step - period_ns > period_ns / 2 ? step - period_ns : 0;
}
static int64_t sat_add(int64_t a, int64_t b) { return a > INT64_MAX - b ? INT64_MAX : a + b; }   // a, b >= 0
struct VerifyState {
  bool has_seal = false; Seal seal{}; uint64_t seal_off = 0;
  int64_t pend_seq = -1; uint32_t pend_n = 0;
  uint64_t trec = 0, base = 0;
  bool time_ok = true;          // every block had its time record, in order, with the right n
  std::string time_problem;
  // order
  bool have_kept = false, have_prev = false; int64_t M = 0, prev = 0;
  uint64_t k = 0, k_early = 0, backward = 0;
  int64_t max_late = 0, max_back = 0, tmin = 0, tmax = 0;
  bool witness_ok = true; int64_t first_violation = -1;
  std::vector<int64_t> late;    // lateness of each late outlier (for --tolerance)
  struct Item { uint64_t index; int64_t t; bool early; int64_t late_ns; };
  std::vector<Item> listed; size_t max_list = 20;
  int64_t tol = -1;
  // time gaps: a kept point more than 1.5 periods after the kept point before it (the device was off, or lines were lost)
  struct Gap { int64_t from, to, missing_ns; };
  int64_t period_ns = 0;        // 0: unknown, gaps are not looked for
  int64_t first_kept = 0;
  uint64_t ngaps = 0; int64_t gap_total = 0; Gap gap_max{0, 0, 0};
  std::vector<Gap> gaps;        // the first max_list
  static void on_ext(void* u, const ExtRec& r) {
    VerifyState* v = static_cast<VerifyState*>(u);
    if (r.type == kExtSeal) { v->has_seal = true; v->seal = r.seal; v->seal_off = r.offset; return; }
    if (r.type != kExtTime) return;
    if (static_cast<uint64_t>(r.seq) != v->trec || v->pend_seq >= 0) {
      if (v->time_ok) { char b[128]; std::snprintf(b, sizeof b, "time record %u out of place (expected %" PRIu64 ")", r.seq, v->trec); v->time_problem = b; }
      v->time_ok = false;
    }
    v->pend_seq = r.seq; v->pend_n = r.n; ++v->trec;
    uint32_t w = 0;
    for (uint32_t i = 0; i < r.n; ++i) {
      const uint64_t gi = v->base + i;
      const int64_t t = r.times[i];
      if (gi == 0) { v->tmin = v->tmax = t; }
      v->tmin = std::min(v->tmin, t); v->tmax = std::max(v->tmax, t);
      if (v->have_prev && t < v->prev) { ++v->backward; v->max_back = std::max(v->max_back, splog_io::sat_diff(v->prev, t)); }
      v->prev = t; v->have_prev = true;
      const bool out = w < r.n_out && r.outpos[w] == i;
      if (out) {
        ++w; ++v->k;
        const bool early = !(v->have_kept && t < v->M);
        int64_t ln = 0;
        if (early) ++v->k_early;
        else { ln = splog_io::sat_diff(v->M, t); v->max_late = std::max(v->max_late, ln); v->late.push_back(ln); }
        if (v->listed.size() < v->max_list) v->listed.push_back({gi, t, early, ln});
      } else {
        if (v->have_kept && t < v->M && v->witness_ok) { v->witness_ok = false; v->first_violation = static_cast<int64_t>(gi); }
        if (!v->have_kept) v->first_kept = t;
        else if (const int64_t miss = time_gap_ns(v->M, t, v->period_ns)) {
          const Gap g{v->M, t, miss};
          ++v->ngaps; v->gap_total = sat_add(v->gap_total, miss);
          if (miss > v->gap_max.missing_ns) v->gap_max = g;
          if (v->gaps.size() < v->max_list) v->gaps.push_back(g);
        }
        if (!v->have_kept || t > v->M) v->M = t;
        v->have_kept = true;
      }
    }
  }
};
// ------------------------------------------------------------------ analysis (shared by summary and compare)
struct Opt {
  uint32_t merge_gap = 0;
  size_t top_events = 20, top_blocks = 10, outliers = 3, max_steps = 50, max_notable = 40;
  bool all_blocks = false, all_events = false, verify_a = true, strict = false, timing = false;
  std::string baseline;   // summary --baseline: a normal-operation splog file whose range of window medians is compared
  bool plateaus = false;  // summary --plateaus: short level shifts that return (see plateau_scan)
  bool drift = false;     // summary --drift: slow drifts out of the range of the start of the file (see drift_scan)
};

struct CorruptRec { uint64_t block, start; int64_t end; Fail reason; };
struct BlkRec {
  uint64_t base; uint32_t n, nb; bool stats;
  uint32_t min_raw, max_raw, nsteps, step_pos; double mean; float step_delta;
  uint32_t nmiss = 0;                         // missing points (NaN) among the nb B points
  double lvl_before = NAN, lvl_after = NAN;   // mainline medians just before / from the step (filled by post_analyze)
  uint32_t anom() const { return nb - nmiss; }   // anomalies proper (B points that are not missing)
};
struct MissRun { uint64_t start, end; double before = NAN, after = NAN; };   // run of missing points (NaN) [start, end)
struct Event {   // a cluster of anomalies (joined when gap <= merge_gap)
  uint64_t start, end, peak_idx; uint32_t peak_raw; double dev;   // dev = peak value - mainline mean of that block
};

struct StuckInfo { uint32_t raw; uint64_t count, first, last; uint64_t dec[10]; };

struct Analysis {
  std::string path;
  bool opened = false;
  FileInfo fi{};
  VT vt{};
  TimeAxis ta{};
  ExactTimes ex{};          // version 5: stored times
  VerifyState ord{};        // version 5: order outliers from the time records
  static void on_ext(void* u, const ExtRec& r) {
    auto* a = static_cast<Analysis*>(u);
    if (r.type == kExtTime) { a->ex.add(r.seq, r.times, r.n); a->ord.base = static_cast<uint64_t>(r.seq) * kBlock; }
    VerifyState::on_ext(&a->ord, r);
    if (r.type == kExtTime) a->ord.pend_seq = -1;   // summary does not pair records with blocks (verify does)
  }
  Status st = Status::Ok, end_st = Status::Ok;
  Fail stop_reason = Fail::None;
  bool stopped = false;               // stopped early because of corruption
  uint64_t valid = 0, seen = 0;       // seen = points whose positions are known (including points in corrupt blocks)
  bool trailer_ok = false; uint64_t trailer_total = 0;
  std::vector<CorruptRec> corrupt;
  std::vector<BlkRec> blocks;
  // anomalies
  uint64_t nB = 0, max_run = 0, nclusters = 0, nonfinite = 0, zero = 0;
  uint64_t nmiss = 0;                 // missing points (NaN). Not anomalies: excluded from count, rate, events and statistics
  std::vector<MissRun> miss;          // runs of missing points
  std::vector<uint64_t> bpos;         // positions of the anomalies (for the deciles)
  std::vector<Event> events;          // all events
  std::vector<Event> top;             // top events by |dev|, excluding stuck values (all of them with --all-events)
  uint64_t stuck_events = 0;          // events whose peak is a stuck-value candidate (excluded from top)
  std::vector<StuckInfo> stuck;       // stuck-value candidates (with positions)
  std::vector<float> absdev;          // |value - block mean| per point
  std::unordered_map<uint32_t, uint64_t> freq;
  uint64_t hist_sigma[5] = {0, 0, 0, 0, 0};   // |dev|/sigma: <10, 10-100, 100-1000, >=1000, unknown
  // mainline (from the version 3 block statistics)
  bool stats = false;
  uint64_t nA = 0; double wsum = 0; uint32_t gmin = 0, gmax = 0; uint64_t gmin_blk = 0, gmax_blk = 0; bool have_minmax = false;
  int64_t gmin_idx = -1, gmax_idx = -1;   // exact positions of the mainline min/max (found by decompressing only that block)
  uint64_t gmin_run[2] = {0, 0}, gmax_run[2] = {0, 0};   // run [start, end) containing that point where the same value continues (may cross blocks)
  double sigma_value = 0;             // sigma0 converted to value units (for reference)
  // lowest / highest sustained level: the window of lvl_win points whose mainline median is lowest / highest,
  // and the extent of the neighbouring windows that stay past halfway from the typical window median (no threshold to tune)
  struct LevelExt { bool ok = false; uint64_t s = 0, e = 0, xs = 0, xe = 0; double med = NAN; };
  LevelExt lvl_lo, lvl_hi;
  uint64_t lvl_win = 0; double lvl_typ = NAN;
  // window medians over all finite values (W = lvl_W), kept for the --baseline comparison
  struct LvlWin { uint64_t s, e; double med; };
  std::vector<LvlWin> lvl_wins; uint64_t lvl_W = 0;
  // summary --baseline: windows whose median is outside the range of the baseline's window medians (see baseline_compare)
  struct BaseCmp {
    bool asked = false;
    const char* state = "ok";   // ok, cannot_open, unreadable, baseline_too_short, target_too_short
    uint64_t points = 0, windows = 0, win_out = 0, win_cmp = 0;
    double lo = NAN, hi = NAN, margin = NAN;   // in the target's value units (before the int32 scale)
    struct Iv { uint64_t s, e; bool above; double peak; };
    std::vector<Iv> iv; size_t total = 0;
  } bl;
  // summary --plateaus (see plateau_scan)
  struct Plateaus {
    bool asked = false, ok = false;
    struct Scale { uint32_t w; double noise; bool used; };
    std::vector<Scale> scales;
    struct Iv { uint64_t s, e; double score, level, around; bool up; };
    std::vector<Iv> iv; size_t total = 0;
  } pl;
  // summary --drift (see drift_scan)
  struct Drift {
    bool asked = false, ok = false;
    uint64_t W = 0, ref_windows = 0;
    double lo = NAN, hi = NAN, margin = NAN, noise = NAN, ref_level = NAN;
    struct Iv { uint64_t s, alarm, e; bool up; double peak, change; };
    std::vector<Iv> iv; size_t total = 0;
  } dr;
  // trend segments (splog_trend.hpp) and, per segment, the levels just outside it, anomaly clusters and missing points inside
  splog_trend::Result trend;
  struct TrendInfo { double before = NAN, after = NAN; uint64_t spikes = 0, missing = 0; };
  std::vector<TrendInfo> trend_info;
  // notable_blocks (selected) and the positions of their mainline min/max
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
  if (a.fi.has_time_records()) {
    a.ord.max_list = 5;
    a.ex.step = a.ta.period ? static_cast<int64_t>(std::llround(a.ta.p * 1e9)) : 0;
    sd.set_ext_handler(Analysis::on_ext, &a);
  }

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

  a.sigma_value = a.fi.sigma0;   // finalized at the end (once the mean is known)
  const bool reached_end = sd.scan([&](uint64_t i, uint32_t raw) { pend.emplace_back(i, raw); },
          [&](uint64_t base, const BlockHdr& h) {
            const double mean = h.has_stats ? h.mean : NAN;
            const uint32_t na = h.n - h.nb;
            a.blocks.push_back({base, h.n, h.nb, h.has_stats, h.min_raw, h.max_raw, h.nsteps, h.step_pos, h.mean, h.step_delta});
            BlkRec& cb = a.blocks.back();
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
              if (!finite_raw(raw, dt)) ++a.nonfinite;
              if (dt == DType::F32 && (raw & 0x7F800000u) == 0x7F800000u && (raw & 0x007FFFFFu)) {   // NaN = missing
                ++a.nmiss; ++cb.nmiss;
                if (!a.miss.empty() && a.miss.back().end == i) a.miss.back().end = i + 1;
                else a.miss.push_back({i, i + 1});
                continue;
              }
              ++a.nB;
              a.bpos.push_back(i);
              ++a.freq[raw];
              if (raw == 0 || (dt == DType::F32 && raw == 0x80000000u)) ++a.zero;
              double v = raw_value(raw, dt);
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
  if (a.fi.has_time_records()) {
    sd.set_ext_handler(nullptr, nullptr);   // later reads (post_analyze) must not feed the cache again
    if (a.ex.ok && !a.ex.first.empty()) a.ta.ex = &a.ex;
  }
  a.st = sd.status();
  a.end_st = reached_end ? sd.end_status() : sd.status();
  a.trailer_ok = sd.trailer_ok();
  a.trailer_total = sd.trailer_total();
  if (a.end_st == Status::Corrupt || a.end_st == Status::IoError) {   // stopped at corruption that cannot be skipped
    a.stopped = true;
    a.stop_reason = sd.fail_reason();
    a.corrupt.push_back({sd.fail_block(), a.seen, -1, sd.fail_reason()});
  }
  // sigma0 in value units (for reference). For int32, 1 LSB = 1
  double gmean = a.nA ? a.wsum / a.nA : NAN;
  a.sigma_value = a.fi.sigma0 * sigma_unit(a.fi, gmean);
  for (float d : a.absdev) {
    if (!std::isfinite(d) || a.sigma_value <= 0) { ++a.hist_sigma[4]; continue; }
    double z = d / a.sigma_value;
    ++a.hist_sigma[z < 10 ? 0 : z < 100 ? 1 : z < 1000 ? 2 : 3];
  }
  post_analyze(a, opt, sd, idx);   // stuck-value positions, top_events, notable_blocks, min/max positions (with the file still open)
  std::fclose(src.f);
  a.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  return true;
}

// ---- derived quantities
static double quantile(std::vector<float>& v, double q) {   // finite values only (v gets reordered)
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
// Splits the whole range with known positions [0, seen) into 10 equal parts and counts, in each, the anomalies (at their real
// positions) and the correctly read points that are not missing.
static void decile_counts(const Analysis& a, double cnt[10], double pts[10]) {
  for (int k = 0; k < 10; ++k) cnt[k] = pts[k] = 0;
  const uint64_t tot = a.seen;
  if (!tot) return;
  auto overlap = [&](uint64_t lo, uint64_t hi, int k) {
    uint64_t s = tot * k / 10, e = tot * (k + 1) / 10;
    return std::min(hi, e) > std::max(lo, s) ? std::min(hi, e) - std::max(lo, s) : 0;
  };
  for (auto& b : a.blocks) for (int k = 0; k < 10; ++k) pts[k] += double(overlap(b.base, b.base + b.n, k));
  for (auto& m : a.miss) for (int k = 0; k < 10; ++k) pts[k] -= double(overlap(m.start, m.end, k));
  for (uint64_t i : a.bpos) cnt[std::min<uint64_t>(9, i * 10 / tot)] += 1;
}
static std::vector<double> deciles(const Analysis& a) {   // share of all anomalies that falls in each part
  double c[10], p[10];
  decile_counts(a, c, p);
  std::vector<double> d(10, 0.0);
  if (a.nB) for (int k = 0; k < 10; ++k) d[k] = c[k] / double(a.nB);
  return d;
}
static std::vector<double> decile_rates(const Analysis& a) {   // anomaly rate of each part (count / points)
  double c[10], p[10];
  decile_counts(a, c, p);
  std::vector<double> d(10, 0.0);
  for (int k = 0; k < 10; ++k) d[k] = p[k] > 0 ? c[k] / p[k] : NAN;
  return d;
}
struct Stuck { uint32_t raw; uint64_t count; };
static std::vector<Stuck> stuck_values(const Analysis& a, size_t maxn = 5) {
  // The same value entering B many times = candidate stuck value (drop to 0, upper rail)
  std::vector<Stuck> v;
  const uint64_t thr = std::max<uint64_t>(5, a.nB / 100);
  // In quantized real data (12-bit ECG etc.), common values near the baseline also show up in B many times.
  // A stuck value stands out on its own, so require at least 4x the count of its neighbours (raw 4 bytes +-1).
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

// ---- sealer identity from the file header (summary; verify adds the checks)
// Addendum 1 adds "sealer" to summary/info; addendum 3 (R3) keeps it to exactly the three fields and no notes:
// verdicts, warnings and checks belong to splog verify.
static void put_sealer_header(Out& o, const FileInfo& fi) {
  o.raw(",\"sealer\":{\"identity\":"); o.str(fi.has_identity() ? "present" : "absent");
  o.raw(",\"public_key_fingerprint\":");
  if (fi.has_identity()) o.str(Sha256::hex(fi.key_fp)); else o.raw("null");
  o.raw(",\"signature\":"); o.str(fi.is_signed() ? "not_checked" : "unsigned");
  o.raw("}");
}
// ---- shared JSON parts
static void put_detector(Out& o, const Analysis& a) {
  const FileInfo& fi = a.fi;
  if (!fi.has_config) {   // versions 1/2: the settings are not in the file
    o.raw("{\"known\":false,\"note\":\"format v1/v2 does not record detector config\"}");
    return;
  }
  o.f("{\"known\":true,\"separate\":%s,\"k\":", fi.separate ? "true" : "false"); o.num(fi.k);
  o.f(",\"adaptive\":%s,\"sigma0_raw\":", fi.adaptive ? "true" : "false"); o.num(fi.sigma0);
  o.raw(",\"sigma0_approx\":"); o.num(a.sigma_value * a.vt.mul);
  o.f(",\"sigma0_given\":%s,\"M\":%u,\"L\":%u,\"step_rule\":", fi.sigma0_given ? "true" : "false", fi.M, fi.L); o.num(fi.step_rule);
  o.raw(",\"zstd_level\":"); o.f("%d", fi.level);
  o.f(",\"rules\":%d", fi.det_ver);
  if (fi.adaptive) {   // the adaptive threshold follows the extrapolation residual, about 1.7 sigma on steady noise
    o.raw(",\"adaptive_note\":\"adaptive: the threshold follows the recent noise of the extrapolation (on steady noise about 1.7x the fixed threshold with the same k), so it suits signals whose noise changes (spectra, day/night). On a flat series it misses small single-point spikes that the fixed threshold catches");
    if (a.trend.computed && !a.trend.osc.ok) o.raw("; no daily-like oscillation was found here, so encoding without --adaptive may suit this series better");
    o.raw("\"");
  }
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
  o.f(",\"anomalies\":%u", b.anom());
  if (b.nmiss) o.f(",\"missing\":%u", b.nmiss);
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
    // level_shift = median of the mainline from the step on - median just before it (kLevelWin points each side).
    // Fallback (levels unavailable): mean of the next block - mean of the previous block, when both are contiguous.
    if (std::isfinite(B[i].lvl_before) && std::isfinite(B[i].lvl_after)) sh = B[i].lvl_after - B[i].lvl_before;
    else if (i > 0 && i + 1 < B.size() && mean_ok(i - 1) && mean_ok(i + 1) && B[i - 1].base + B[i - 1].n == B[i].base && B[i].base + B[i].n == B[i + 1].base)
      sh = B[i + 1].mean - B[i - 1].mean;
    bool pers = std::isfinite(sh) && std::fabs(sh) >= 0.5 * std::fabs(B[i].step_delta) && (sh > 0) == (B[i].step_delta > 0);
    v.push_back({B[i].base + B[i].step_pos, i, B[i].step_delta, sh, pers, B[i].nsteps});
  }
  return v;
}

// ---- post-processing of the analysis (called with the file still open)
static int64_t locate_in_block(Analysis& a, StreamDecoder& sd, const BlockIndex& idx, uint64_t blk, uint32_t raw) {
  // Decompresses block blk and returns the index of the first mainline (non-B) point with value raw, or -1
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
// Finds the run [start, end) of consecutive points with value raw containing i0 (B points included; stops at unreadable blocks or the end).
// Decompresses block by block, up to max_blocks blocks each way.
static void run_extent(Analysis& a, StreamDecoder& sd, const BlockIndex& idx, uint64_t i0, uint32_t raw, uint64_t out[2], uint64_t max_blocks = 4096) {
  static uint32_t buf[kBlock];
  out[0] = i0; out[1] = i0 + 1;
  auto block_of = [&](uint64_t blk) -> const BlkRec* {
    auto it = std::lower_bound(a.blocks.begin(), a.blocks.end(), blk * kBlock, [](const BlkRec& b, uint64_t x) { return b.base < x; });
    return (it == a.blocks.end() || it->base != blk * kBlock) ? nullptr : &*it;
  };
  // backwards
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
  // forwards
  for (uint64_t blk = i0 / kBlock, k = 0; k < max_blocks; --blk, ++k) {
    const BlkRec* b = block_of(blk);
    if (!b) break;
    size_t got = sd.decode_range(b->base, b->n, buf, &idx);
    if (got == SIZE_MAX || got < b->n) break;
    size_t j = out[0] - b->base;   // look at [b->base, out[0]) from the back
    while (j > 0 && buf[j - 1] == raw) --j;
    out[0] = b->base + j;
    if (j > 0 || blk == 0) break;
  }
}
static void select_notable(Analysis& a, const Opt& opt);

// Median of the finite mainline values in [at - kLevelWin, at) (before) or [at, at + kLevelWin) (after). NaN if none or unreadable.
constexpr uint64_t kLevelWin = 64;
static double level_near(const Analysis& a, StreamDecoder& sd, const BlockIndex& idx, uint64_t at, bool before) {
  static uint32_t buf[kLevelWin];
  static uint8_t isb[kLevelWin];
  uint64_t lo = before ? (at > kLevelWin ? at - kLevelWin : 0) : at;
  uint64_t hi = before ? at : std::min<uint64_t>(at + kLevelWin, a.seen);
  if (hi <= lo) return NAN;
  size_t got = sd.decode_range(lo, static_cast<size_t>(hi - lo), buf, &idx, isb);
  if (got == SIZE_MAX) return NAN;
  double v[kLevelWin]; size_t n = 0;
  for (size_t i = 0; i < got; ++i) {
    if (isb[i]) continue;
    double x = raw_value(buf[i], a.fi.dtype);
    if (std::isfinite(x)) v[n++] = x;
  }
  if (!n) return NAN;
  std::sort(v, v + n);
  return (n & 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

// Window medians: W = seen / 256 clamped to [16, 4096] points, over all finite values (the median ignores the few
// anomalies). One sequential decode of the readable blocks. Windows with fewer than W / 2 finite points (gaps, damage)
// are skipped. Needs at least 8 usable windows.
static void trend_segments(Analysis& a, StreamDecoder& sd, const BlockIndex& idx, std::vector<splog_trend::Win>&& wins,
                           uint64_t W, double sig_pt, double r_pt);
static void sustained_levels(Analysis& a, StreamDecoder& sd, const BlockIndex& idx) {
  const uint64_t W = std::min<uint64_t>(4096, std::max<uint64_t>(16, a.seen / 256));
  if (a.seen < 8 * W) return;
  a.lvl_W = W;
  struct Win { uint64_t s, e; double med; };
  std::vector<Win> wins;
  std::vector<double> v; v.reserve(W);
  // for the trend segments: medians of the mainline only (B excluded), the point noise per window, and a subsample of the
  // mainline points for their spread (every stride-th point so that at most 1M are kept)
  std::vector<splog_trend::Win> twins;
  std::vector<double> tv; tv.reserve(W);
  std::vector<double> wsig, sub;
  const uint64_t nmain = a.valid >= a.nB + a.nmiss ? a.valid - a.nB - a.nmiss : 0;
  const uint64_t stride = std::max<uint64_t>(1, (nmain + 999999) / 1000000);
  uint64_t jmain = 0;
  size_t bp = 0;
  uint64_t cur = UINT64_MAX;
  auto flush = [&]() {
    if (cur != UINT64_MAX && v.size() * 2 >= W && (cur + 1) * W <= a.seen) {
      std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
      wins.push_back({cur * W, (cur + 1) * W, v[v.size() / 2]});
      a.lvl_wins.push_back({cur * W, (cur + 1) * W, v[v.size() / 2]});
    }
    if (cur != UINT64_MAX) {
      if (tv.size() >= 8) wsig.push_back(splog_trend::robust_sigma_d2(tv));   // before the median below reorders tv
      if (tv.size() * 2 >= W && (cur + 1) * W <= a.seen) twins.push_back({cur * W, (cur + 1) * W, splog_trend::median_inplace(tv)});
    }
    v.clear(); tv.clear();
  };
  sd.set_corrupt_handler(on_corrupt_noop, nullptr);
  sd.decode_blocks([&](uint64_t base, const uint32_t* vals, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t at = base + i;
      const uint64_t w = at / W;
      if (w != cur) { flush(); cur = w; }
      double x = raw_value(vals[i], a.fi.dtype);
      if (!std::isfinite(x)) continue;
      v.push_back(x);
      while (bp < a.bpos.size() && a.bpos[bp] < at) ++bp;
      if (bp < a.bpos.size() && a.bpos[bp] == at) continue;   // anomaly: not mainline
      tv.push_back(x);
      if (jmain++ % stride == 0) sub.push_back(x);
    }
  });
  flush();
  {
    const double sig_pt = wsig.empty() ? 0.0 : splog_trend::median_of(wsig);
    const double r_pt = sub.empty() ? 0.0 : splog_trend::spread98(std::move(sub));
    trend_segments(a, sd, idx, std::move(twins), W, sig_pt, r_pt);
  }
  if (wins.size() < 8) return;
  std::vector<double> m; for (auto& w : wins) m.push_back(w.med);
  std::nth_element(m.begin(), m.begin() + m.size() / 2, m.end());
  const double typ = m[m.size() / 2];
  a.lvl_win = W; a.lvl_typ = typ;
  auto fill = [&](Analysis::LevelExt& L, bool low) {
    size_t k = 0;
    for (size_t i = 1; i < wins.size(); ++i) if (low ? wins[i].med < wins[k].med : wins[i].med > wins[k].med) k = i;
    if (!(low ? wins[k].med < typ : wins[k].med > typ)) return;
    const double half = 0.5 * (wins[k].med + typ);
    auto past = [&](size_t i) { return low ? wins[i].med < half : wins[i].med > half; };
    size_t i0 = k, i1 = k;
    while (i0 > 0 && wins[i0 - 1].e == wins[i0].s && past(i0 - 1)) --i0;
    while (i1 + 1 < wins.size() && wins[i1 + 1].s == wins[i1].e && past(i1 + 1)) ++i1;
    L.ok = true; L.s = wins[k].s; L.e = wins[k].e; L.med = wins[k].med; L.xs = wins[i0].s; L.xe = wins[i1].e;
  };
  fill(a.lvl_lo, true); fill(a.lvl_hi, false);
}

// Trend segments (see splog_trend.hpp), then for each segment the levels just outside it, the anomaly clusters
// (runs of consecutive B points) and the missing points inside it
static void trend_segments(Analysis& a, StreamDecoder& sd, const BlockIndex& idx, std::vector<splog_trend::Win>&& wins,
                           uint64_t W, double sig_pt, double r_pt) {
  std::vector<uint32_t> buf; std::vector<uint8_t> isb;
  auto fetch = [&](uint64_t s, uint64_t e, std::vector<double>& out) {
    e = std::min(e, a.seen);
    out.assign(e > s ? e - s : 0, NAN);
    if (out.empty()) return;
    buf.resize(out.size()); isb.resize(out.size());
    size_t got = sd.decode_range(s, out.size(), buf.data(), &idx, isb.data());
    if (got == SIZE_MAX) return;
    for (size_t i = 0; i < got && i < out.size(); ++i) {
      if (isb[i]) continue;
      double x = raw_value(buf[i], a.fi.dtype);
      if (std::isfinite(x)) out[i] = x;
    }
  };
  a.trend = splog_trend::segments(wins, W, sig_pt, r_pt, a.seen, fetch);
  const uint64_t k = std::max<uint64_t>(4, std::min<uint64_t>(64, a.seen / 1024));
  std::vector<double> tmp, fin;
  auto level = [&](uint64_t s, uint64_t e) {
    fetch(s, e, tmp); fin.clear();
    for (double x : tmp) if (!std::isnan(x)) fin.push_back(x);
    return splog_trend::median_of(fin);
  };
  std::vector<splog_trend::Seg> kept;
  for (auto& sg : a.trend.segs) {
    Analysis::TrendInfo ti;
    ti.before = level(sg.s > k ? sg.s - k : 0, sg.s + 1);
    ti.after = level(sg.e - 1, sg.e - 1 + k);
    // the levels just outside must confirm the move: same direction and at least half the threshold
    if (std::isfinite(ti.before) && std::isfinite(ti.after) &&
        (sg.up ? ti.after - ti.before : ti.before - ti.after) < 0.5 * a.trend.h) continue;
    kept.push_back(sg);
    auto it = std::lower_bound(a.bpos.begin(), a.bpos.end(), sg.s);
    for (uint64_t prev = UINT64_MAX; it != a.bpos.end() && *it < sg.e; ++it) {
      if (prev == UINT64_MAX || *it != prev + 1) ++ti.spikes;
      prev = *it;
    }
    for (auto& mr : a.miss) {
      const uint64_t lo = std::max(mr.start, sg.s), hi = std::min(mr.end, sg.e);
      if (hi > lo) ti.missing += hi - lo;
    }
    a.trend_info.push_back(ti);
  }
  a.trend.segs.swap(kept);
}

// summary --baseline: compare the target's window medians with the range of a baseline file's window medians.
// The baseline (a log of normal operation) is cut into windows of the same W as the target's sustained_level; a window
// counts if it has at least W/2 finite values. Range [lo, hi] = the medians after setting aside the floor(kBlTrim x count)
// lowest and highest (a short event in the baseline must not widen the range), widened by the margin
// M = max(kBlRangeFrac x (hi - lo), kBlDiffMult x s_d, one step of the stored resolution for int32 baselines),
// s_d = noise of a window median measured inside the baseline windows: (median of quarters 1 and 4 - median of quarters
// 2 and 3) / 2, robust spread over the windows (MAD x 1.4826). A straight slope inside a window cancels, so a daily cycle
// does not widen the margin. The constants
// were chosen on synthetic development data only (compress_log/baseline in the project notes). An outside interval is a run of adjacent target windows past hi + M (above) or
// below lo - M (below). Values are compared in real units (int32 scale applied), so the two files may differ in type
// or scale. Reads the baseline once, sequentially. Does nothing to the rest of the summary.
static constexpr double kBlRangeFrac = 0.1, kBlDiffMult = 4.0, kBlTrim = 0.01;
static constexpr size_t kBlShow = 12;
static void baseline_compare(Analysis& a, const std::string& path, StreamDecoder& sd) {
  auto& B = a.bl;
  B.asked = true;
  FileSrc src; src.f = splog_platform::u8fopen(path, "rb");
  if (!src.f) { B.state = "cannot_open"; return; }
  std::setvbuf(src.f, g_vbuf[1], _IOFBF, sizeof g_vbuf[1]);
  if (!sd.open(src.reader())) { B.state = "unreadable"; std::fclose(src.f); return; }
  const FileInfo bfi = sd.info();
  const VT bvt = vt_of(bfi);
  const uint64_t W = a.lvl_W;
  std::vector<double> meds, v, qa, qb, d;
  uint64_t cur = UINT64_MAX, seen = 0;
  const uint64_t q = W / 4;
  const double conv = bvt.mul / a.vt.mul;   // baseline value -> target value units
  auto umed = [](std::vector<double>& x) { std::nth_element(x.begin(), x.begin() + x.size() / 2, x.end()); return x[x.size() / 2]; };
  auto flush = [&]() {
    if (W && cur != UINT64_MAX && v.size() * 2 >= W) {
      meds.push_back(umed(v) * conv);
      if (!qa.empty() && !qb.empty()) d.push_back((umed(qa) - umed(qb)) * conv);
    }
    v.clear(); qa.clear(); qb.clear();
  };
  sd.set_corrupt_handler(on_corrupt_noop, nullptr);
  sd.decode_blocks([&](uint64_t base, const uint32_t* vals, uint32_t n) {
    seen = base + n;
    if (!W) return;
    for (uint32_t i = 0; i < n; ++i) {
      const uint64_t w = (base + i) / W;
      if (w != cur) { flush(); cur = w; }
      const double x = raw_value(vals[i], bfi.dtype);
      if (!std::isfinite(x)) continue;
      v.push_back(x);
      const uint64_t j = (base + i) % W;
      (j < q || j >= W - q ? qa : qb).push_back(x);
    }
  });
  // the last window counts only if complete (as in the target)
  if (W && cur != UINT64_MAX && (cur + 1) * W <= seen) flush();
  std::fclose(src.f);
  B.points = seen; B.windows = meds.size();
  if (!W || a.lvl_wins.empty()) { B.state = "target_too_short"; return; }
  if (meds.size() < 8) { B.state = "baseline_too_short"; return; }
  double sdv = 0;
  if (!d.empty()) {
    const double md = umed(d);
    for (auto& x : d) x = std::fabs(x - md);
    sdv = umed(d) * 1.4826 / 2;
  }
  {
    std::vector<double> srt(meds);
    std::sort(srt.begin(), srt.end());
    const size_t k = static_cast<size_t>(kBlTrim * static_cast<double>(srt.size()));
    B.lo = srt[k]; B.hi = srt[srt.size() - 1 - k];
  }
  const double quantum = bfi.dtype == DType::I32 ? conv : 0.0;   // window medians of int32 values move in whole steps
  B.margin = std::max({kBlRangeFrac * (B.hi - B.lo), kBlDiffMult * sdv, quantum});
  const double up = B.hi + B.margin, dn = B.lo - B.margin;
  std::vector<Analysis::BaseCmp::Iv> all;
  for (size_t i = 0; i < a.lvl_wins.size(); ++i) {
    const auto& w = a.lvl_wins[i];
    ++B.win_cmp;
    const int side = w.med > up ? 1 : w.med < dn ? -1 : 0;
    if (!side) continue;
    ++B.win_out;
    if (!all.empty() && all.back().e == w.s && all.back().above == (side > 0)) {
      auto& c = all.back(); c.e = w.e;
      if (side > 0 ? w.med > c.peak : w.med < c.peak) c.peak = w.med;
    } else all.push_back({w.s, w.e, side > 0, w.med});
  }
  B.total = all.size();
  auto beyond = [&](const Analysis::BaseCmp::Iv& x) { return x.above ? x.peak - B.hi : B.lo - x.peak; };
  std::stable_sort(all.begin(), all.end(), [&](const auto& x, const auto& y) { return beyond(x) > beyond(y); });
  if (all.size() > kBlShow) all.resize(kBlShow);
  std::sort(all.begin(), all.end(), [](const auto& x, const auto& y) { return x.s < y.s; });
  B.iv = std::move(all);
}

// summary --plateaus: short level shifts that return (4 to about 40 points), which the spike detector (at most 3 points)
// and the step detector (one-sided) do not flag. Mainline values only (B points and missing values left out).
// For scales w = 4, 8, 16, 32 at positions every max(1, w/4) points: the window [i, i+w), the K points before and the
// K points after (K = max(16, 2w)). up = min(v_up - b, v_up - a), where b, a are the medians before / after and v_up is
// the lower median or the 4th largest value of the window, whichever is lower (so at least 4 points and a majority moved);
// down is the mirror. noise s_w = 1.4826 x MAD over the positions of (window median - median of before and after).
// A window counts when up or down > kPlC x s_w; overlapping and touching windows of any scale merge into one interval.
// Both sides must agree, so a step (one side only) is not reported. kPlC was chosen on synthetic development data only.
static constexpr double kPlC = 5.0;
static constexpr size_t kPlShow = 12;
static void plateau_scan(Analysis& a, StreamDecoder& sd) {
  auto& P = a.pl;
  P.asked = true;
  const uint64_t n = a.seen;
  std::vector<double> x(n, NAN);
  size_t bp = 0;
  sd.set_corrupt_handler(on_corrupt_noop, nullptr);
  sd.decode_blocks([&](uint64_t base, const uint32_t* vals, uint32_t m) {
    for (uint32_t i = 0; i < m && base + i < n; ++i) {
      const uint64_t at = base + i;
      while (bp < a.bpos.size() && a.bpos[bp] < at) ++bp;
      if (bp < a.bpos.size() && a.bpos[bp] == at) continue;
      const double v = raw_value(vals[i], a.fi.dtype);
      if (std::isfinite(v)) x[at] = v;
    }
  });
  struct Hit { uint64_t s, e; double score, level, around; bool up; };
  std::vector<Hit> hits;
  // sorted finite values of a sliding range (at most 64 values, so insert / erase by memmove is cheap)
  struct Sorted {
    std::vector<double> v;
    void add(double t) { if (!std::isnan(t)) v.insert(std::upper_bound(v.begin(), v.end(), t), t); }
    void del(double t) { if (!std::isnan(t)) v.erase(std::lower_bound(v.begin(), v.end(), t)); }
  };
  // k-th smallest (from 0) of the union of two sorted ranges
  auto kth2 = [](const std::vector<double>& p, const std::vector<double>& q, size_t k) {
    size_t lo = k > q.size() ? k - q.size() : 0, hi = std::min(k, p.size());
    while (lo < hi) {   // number i of elements taken from p
      const size_t i = (lo + hi) / 2, j = k - i;
      if (j > 0 && i < p.size() && q[j - 1] > p[i]) lo = i + 1; else hi = i;
    }
    const size_t i = lo, j = k - i;
    if (i >= p.size()) return q[j];
    if (j >= q.size()) return p[i];
    return std::min(p[i], q[j]);
  };
  // the four scales are independent: one thread each (results merged and sorted below, so the output does not depend on timing)
  const uint32_t scales[4] = {4, 8, 16, 32};
  Analysis::Plateaus::Scale scs[4];
  std::vector<Hit> shits[4];
  auto run_scale = [&](int si) {
    const uint32_t w = scales[si];
    std::vector<double> dv;
    std::vector<Hit>& hits = shits[si];
    const uint64_t K = std::max<uint64_t>(16, 2 * w), st = std::max<uint32_t>(1, w / 4);
    Analysis::Plateaus::Scale sc{w, 0.0, false};
    if (n < w + 2 * K + 1) { scs[si] = sc; return; }
    double s = 0;
    for (int pass = 0; pass < 2; ++pass) {
      Sorted B, W, A;
      for (uint64_t j = 0; j < K; ++j) B.add(x[j]);
      for (uint64_t j = K; j < K + w; ++j) W.add(x[j]);
      for (uint64_t j = K + w; j < K + w + K; ++j) A.add(x[j]);
      if (pass == 0) dv.clear();
      for (uint64_t i = K; i + w + K <= n; i += st) {
        if (i > K) {   // slide all three ranges by st (i - st -> i)
          for (uint64_t j = i - st; j < i; ++j) { B.del(x[j - K]); B.add(x[j]); W.del(x[j]); A.del(x[j + w]); }
          for (uint64_t j = i - st; j < i; ++j) { W.add(x[j + w]); A.add(x[j + w + K]); }
        }
        const size_t nb = B.v.size(), na = A.v.size(), c = W.v.size();
        if (c * 2 < w || nb * 2 < K || na * 2 < K) continue;
        const double mid = W.v[c / 2], around = kth2(B.v, A.v, (nb + na) / 2);
        if (pass == 0) { dv.push_back(mid - around); continue; }
        if (c < 4) continue;
        const double b = B.v[nb / 2], af = A.v[na / 2];
        const double vu = W.v[std::min((c - 1) / 2, c - 4)], vd = W.v[std::max<size_t>(c / 2, 3)];
        const double up = std::max(0.0, std::min(vu - b, vu - af)), dn = std::max(0.0, std::min(b - vd, af - vd));
        const double score = std::max(up, dn) / s;
        if (score > kPlC) hits.push_back({i, i + w, score, mid, around, up >= dn});
      }
      if (pass == 0) {
        if (dv.size() < 8) break;
        auto umed = [](std::vector<double>& v) { std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end()); return v[v.size() / 2]; };
        const double md = umed(dv);
        for (auto& d : dv) d = std::fabs(d - md);
        s = umed(dv) * 1.4826;
        sc.noise = s; sc.used = s > 0;
        if (!(s > 0)) break;
      }
    }
    scs[si] = sc;
  };
  {
    std::vector<std::thread> th;
    for (int si = 1; si < 4; ++si) th.emplace_back(run_scale, si);
    run_scale(0);
    for (auto& t : th) t.join();
  }
  for (int si = 0; si < 4; ++si) { P.scales.push_back(scs[si]); hits.insert(hits.end(), shits[si].begin(), shits[si].end()); }
  P.ok = true;
  std::sort(hits.begin(), hits.end(), [](const Hit& p, const Hit& q) { return p.s != q.s ? p.s < q.s : p.e < q.e; });
  std::vector<Analysis::Plateaus::Iv> all;
  for (const auto& h : hits) {
    if (!all.empty() && h.s <= all.back().e) {
      auto& c = all.back();
      c.e = std::max(c.e, h.e);
      if (h.score > c.score) { c.score = h.score; c.level = h.level; c.around = h.around; c.up = h.up; }
    } else all.push_back({h.s, h.e, h.score, h.level, h.around, h.up});
  }
  P.total = all.size();
  std::stable_sort(all.begin(), all.end(), [](const auto& p, const auto& q) { return p.score > q.score; });
  if (all.size() > kPlShow) all.resize(kPlShow);
  std::sort(all.begin(), all.end(), [](const auto& p, const auto& q) { return p.s < q.s; });
  P.iv = std::move(all);
}

// summary --drift: slow drifts (a leak, wear) out of the normal range, flagged close to where they start.
// Windows of Wd = max(16, W/4) points (W as in sustained_level), median of all finite values (windows with fewer than
// Wd/2 are skipped and leave the sums as they are). Reference = the first 20% of the windows (at least 16): range
// [lo, hi] = their medians with the lowest and highest 1% set aside, margin M = 0.1 x (hi - lo). sigma = noise of a
// window median (quarters 1+4 vs 2+3 over all windows, as for --baseline), at least one int32 step and at least the
// smallest gap between distinct reference medians (counts stored with decimals). Two CUSUMs add up
// only the distance beyond the range: S+ = max(0, S+ + (m - hi - M)/sigma - 0.5), S- likewise below lo - M.
// An interval starts where S left 0, alarm = where it first passed kDrH, and it ends where S is back at 0 (or the end).
// A mean-shift CUSUM from the reference median was tried first and rejected (two-state and daily signals fire); kDrH
// was chosen on synthetic development data only.
static constexpr double kDrH = 5.0, kDrTrim = 0.01, kDrMargin = 0.1, kDrRef = 0.2;
static constexpr size_t kDrShow = 12;
static void drift_scan(Analysis& a, StreamDecoder& sd) {
  auto& D = a.dr;
  D.asked = true;
  const uint64_t n = a.seen;
  const uint64_t W = std::min<uint64_t>(4096, std::max<uint64_t>(16, n / 256)), Wd = std::max<uint64_t>(16, W / 4), q = Wd / 4;
  D.W = Wd;
  const uint64_t nw = n / Wd;
  std::vector<double> meds(nw, NAN), dq, v, qa, qb;
  auto umed = [](std::vector<double>& x) { std::nth_element(x.begin(), x.begin() + x.size() / 2, x.end()); return x[x.size() / 2]; };
  uint64_t cur = UINT64_MAX;
  auto flush = [&]() {
    if (cur != UINT64_MAX && cur < nw && v.size() * 2 >= Wd) {
      meds[cur] = umed(v);
      if (!qa.empty() && !qb.empty()) dq.push_back(umed(qa) - umed(qb));
    }
    v.clear(); qa.clear(); qb.clear();
  };
  sd.set_corrupt_handler(on_corrupt_noop, nullptr);
  sd.decode_blocks([&](uint64_t base, const uint32_t* vals, uint32_t m) {
    for (uint32_t i = 0; i < m; ++i) {
      const uint64_t at = base + i, w = at / Wd;
      if (w != cur) { flush(); cur = w; }
      const double x = raw_value(vals[i], a.fi.dtype);
      if (!std::isfinite(x)) continue;
      v.push_back(x);
      const uint64_t j = at % Wd;
      (j < q || j >= Wd - q ? qa : qb).push_back(x);
    }
  });
  flush();
  const uint64_t nref = std::max<uint64_t>(16, static_cast<uint64_t>(kDrRef * static_cast<double>(nw)));
  std::vector<double> ref;
  for (uint64_t j = 0; j < nref && j < nw; ++j) if (!std::isnan(meds[j])) ref.push_back(meds[j]);
  if (nw < nref || ref.size() < 16) return;
  D.ref_windows = nref;
  D.ref_level = umed(ref);
  std::sort(ref.begin(), ref.end());
  const size_t k = static_cast<size_t>(kDrTrim * static_cast<double>(ref.size()));
  D.lo = ref[k]; D.hi = ref[ref.size() - 1 - k];
  D.margin = kDrMargin * (D.hi - D.lo);
  double s2 = 0;
  if (!dq.empty()) {
    const double md = umed(dq);
    for (auto& x : dq) x = std::fabs(x - md);
    s2 = umed(dq) * 1.4826 / 2;
  }
  double gap = 0;   // smallest positive gap between distinct reference medians: medians of counts move in whole steps
  for (size_t i = 1; i < ref.size(); ++i) if (ref[i] > ref[i - 1] && (gap == 0 || ref[i] - ref[i - 1] < gap)) gap = ref[i] - ref[i - 1];
  D.noise = std::max({s2, a.fi.dtype == DType::I32 ? 1.0 : 0.0, gap});
  if (!(D.noise > 0)) return;
  D.ok = true;
  std::vector<Analysis::Drift::Iv> all;
  std::vector<double> tmp;
  auto change = [&](uint64_t j0, uint64_t j1) {   // median of the window medians in the second half of [j0, j1) - reference level
    tmp.clear();
    for (uint64_t j = j0 + (j1 - j0) / 2; j < j1; ++j) if (!std::isnan(meds[j])) tmp.push_back(meds[j]);
    return tmp.empty() ? NAN : umed(tmp) - D.ref_level;
  };
  for (int sgn : {1, -1}) {
    double S = 0, peak = 0;
    uint64_t st = UINT64_MAX, al = UINT64_MAX;
    for (uint64_t j = 0; j < nw; ++j) {
      const double m = meds[j];
      if (std::isnan(m)) continue;
      const double z = sgn > 0 ? (m - D.hi - D.margin) / D.noise : (D.lo - D.margin - m) / D.noise;
      S = std::max(0.0, S + z - 0.5);
      if (S > 0 && st == UINT64_MAX) st = j;
      if (S > kDrH && al == UINT64_MAX) al = j;
      if (S > peak) peak = S;
      if (S == 0) {
        if (al != UINT64_MAX) all.push_back({st * Wd, al * Wd, j * Wd, sgn > 0, peak, change(st, j)});
        st = al = UINT64_MAX; peak = 0;
      }
    }
    if (al != UINT64_MAX) all.push_back({st * Wd, al * Wd, nw * Wd, sgn > 0, peak, change(st, nw)});
  }
  D.total = all.size();
  std::stable_sort(all.begin(), all.end(), [](const auto& x, const auto& y) { return x.peak > y.peak; });
  if (all.size() > kDrShow) all.resize(kDrShow);
  std::sort(all.begin(), all.end(), [](const auto& x, const auto& y) { return x.s != y.s ? x.s < y.s : x.up > y.up; });
  D.iv = std::move(all);
}

static void post_analyze(Analysis& a, const Opt& opt, StreamDecoder& sd, const BlockIndex& idx) {
  const DType dt = a.fi.dtype;
  // 0. local levels around step candidates and missing runs (decompresses at most 2 x 64 points each)
  sd.set_corrupt_handler(on_corrupt_noop, nullptr);
  for (auto& b : a.blocks) {
    if (!b.stats || !b.nsteps || b.step_pos >= b.n) continue;
    const uint64_t at = b.base + b.step_pos;
    b.lvl_before = level_near(a, sd, idx, at, true);
    b.lvl_after = level_near(a, sd, idx, at, false);
  }
  for (size_t r = 0; r < a.miss.size() && r < 1000; ++r) {
    a.miss[r].before = level_near(a, sd, idx, a.miss[r].start, true);
    a.miss[r].after = level_near(a, sd, idx, a.miss[r].end, false);
  }
  // 0b. lowest / highest sustained level (window medians of the mainline; decompresses the readable data once)
  sustained_levels(a, sd, idx);
  if (opt.plateaus) plateau_scan(a, sd);   // only with --plateaus
  if (opt.drift) drift_scan(a, sd);         // only with --drift
  // 1. stuck-value candidates and their positions (scan B once more; a few ms for 10M points)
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
  // 2. top_events (events whose peak is a stuck-value candidate are excluded and only counted)
  auto absd = [](double d) { return std::isfinite(d) ? std::fabs(d) : -1.0; };
  auto is_stuck = [&](uint32_t raw) { for (auto& si : a.stuck) if (si.raw == raw) return true; return false; };
  for (auto& e : a.events) { if (is_stuck(e.peak_raw)) ++a.stuck_events; else a.top.push_back(e); }
  auto cmp = [&](const Event& x, const Event& y) { double ax = absd(x.dev), ay = absd(y.dev); return ax != ay ? ax > ay : x.start < y.start; };
  const size_t K = opt.all_events ? a.top.size() : std::min(a.top.size(), opt.top_events);
  std::partial_sort(a.top.begin(), a.top.begin() + K, a.top.end(), cmp);
  a.top.resize(K);
  // 3. exact positions of the mainline min/max
  if (a.have_minmax) {
    a.gmin_idx = locate_in_block(a, sd, idx, a.gmin_blk, a.gmin);
    a.gmax_idx = locate_in_block(a, sd, idx, a.gmax_blk, a.gmax);
    if (a.gmin_idx >= 0) run_extent(a, sd, idx, static_cast<uint64_t>(a.gmin_idx), a.gmin, a.gmin_run);
    if (a.gmax_idx >= 0) run_extent(a, sd, idx, static_cast<uint64_t>(a.gmax_idx), a.gmax, a.gmax_run);
  }
  // 4. choose notable_blocks, and the mainline min/max positions of outlier blocks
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
    // top by B count
    std::vector<size_t> ord;
    for (size_t i = 0; i < nb; ++i) if (a.blocks[i].anom()) ord.push_back(i);
    std::sort(ord.begin(), ord.end(), [&](size_t x, size_t y) { return a.blocks[x].anom() != a.blocks[y].anom() ? a.blocks[x].anom() > a.blocks[y].anom() : x < y; });
    for (size_t r = 0; r < ord.size() && r < opt.top_blocks; ++r) why[ord[r]].push_back("top_anomaly_count");
    // outliers in mean / range: deviation from the median of the +-5 neighbouring blocks, divided by the overall MAD (z)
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
  // blocks that are "step only" duplicate step_candidates, so they are not output
  auto other = [&](size_t i) { for (auto r : why[i]) if (std::strcmp(r, "step") != 0) return true; return false; };
  std::vector<size_t> sel;
  for (size_t i = 0; i < nb; ++i) if (other(i)) sel.push_back(i);
  a.notable_total = sel.size();
  if (sel.size() > opt.max_notable) {
    std::stable_sort(sel.begin(), sel.end(), [&](size_t x, size_t y) {
      return why[x].size() != why[y].size() ? why[x].size() > why[y].size() : a.blocks[x].anom() > a.blocks[y].anom();
    });
    sel.resize(opt.max_notable);
    std::sort(sel.begin(), sel.end());
  }
  a.notable = sel;
}

// Series info (version 4). {"known": false} for versions 1-3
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
  if (t.ex && t.ex->ok && a.seen) { o.raw(",\"last_time\":"); o.str(t.at(a.seen - 1)); }
  else if (t.has_time() && a.seen) { o.raw(",\"end\":"); o.str(t.at(a.seen)); }
  if (t.period && a.seen) { o.raw(",\"total_duration_s\":"); o.num(double(a.seen) * t.p); }
  o.f(",\"irregular_intervals\":%" PRIu32, t.irregular);
  if (t.has_time() && t.na) {   // time jump: difference between the real time at that point and the time expected from the period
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
  if (t.ex && t.ex->ok) { o.raw(",\"exact_times\":true,\"rule\":\"exact: the file stores every point's time (format v5); every *_time is the stored time of that index\"}}"); return; }
  o.raw(",\"rule\":\"time of index i = start + i * period_s");
  if (t.na) o.raw(", restarting at each time_jumps entry (its recorded time); jump_s = recorded time - time expected from the period");
  if (t.approx_after(UINT64_MAX)) o.raw("; more irregular intervals than recorded jumps, so times from times_approximate_from_index on may be off");
  o.raw("\"}}");
}

// A level (median of values) in value units: float32 files print the shortest form of the float32 nearest to it
static void put_level(Out& o, const Analysis& a, double x) {
  if (a.vt.dt == DType::F32 && std::isfinite(x)) o.raw(splog_io::shortest_float(static_cast<float>(x)).c_str());
  else o.num(x * a.vt.mul);
}
// missing values (NaN): count and runs, with the mainline level (median of up to 64 points) just before and just after each run
static void put_missing(Out& o, const Analysis& a) {
  constexpr size_t kShow = 20;
  o.f(",\"missing\":{\"count\":%" PRIu64 ",\"runs\":%zu", a.nmiss, a.miss.size());
  if (a.fi.dtype == DType::F32 && a.fi.det_ver < 2)
    o.raw(",\"note\":\"file made before v0.2: missing values may sit in the mainline and are not all counted here; re-encode to list them\"");
  else o.raw(",\"note\":\"NaN points; not counted as anomalies. before/after = mainline median just before / after the run\"");
  // longest first, then by position
  std::vector<size_t> ord(a.miss.size());
  for (size_t i = 0; i < ord.size(); ++i) ord[i] = i;
  std::stable_sort(ord.begin(), ord.end(), [&](size_t x, size_t y) { return a.miss[x].end - a.miss[x].start > a.miss[y].end - a.miss[y].start; });
  if (ord.size() > kShow) ord.resize(kShow);
  std::sort(ord.begin(), ord.end());
  o.f(",\"runs_shown\":%zu,\"missing_runs\":[", ord.size());
  for (size_t r = 0; r < ord.size(); ++r) {
    const MissRun& m = a.miss[ord[r]];
    if (r) o.raw(",");
    o.f("{\"start\":%" PRIu64 ",\"end\":%" PRIu64 ",\"length\":%" PRIu64, m.start, m.end, m.end - m.start);
    a.ta.put(o, "start_time", m.start); a.ta.put_dur(o, "duration_s", m.end - m.start);
    o.raw(",\"before\":"); put_level(o, a, m.before);
    o.raw(",\"after\":"); put_level(o, a, m.after);
    o.raw(",\"change\":"); put_level(o, a, m.after - m.before);
    o.raw("}");
  }
  o.raw("]}");
}

// ------------------------------------------------------------------ summary
// summary --baseline (see baseline_compare). Only written when --baseline is given
static void put_baseline(Out& o, const Analysis& a) {
  const auto& B = a.bl;
  o.f(",\"baseline\":{\"note\":\"medians of %" PRIu64 "-point windows compared with the range of the baseline file's window medians (same window), widened by margin; outside = adjacent windows past high + margin or below low - margin. Says the level left the normal range, not why. Check with zoom\",\"state\":\"%s\",\"window\":%" PRIu64
      ",\"baseline_samples\":%" PRIu64 ",\"baseline_windows\":%" PRIu64, a.lvl_W, B.state, a.lvl_W, B.points, B.windows);
  if (std::strcmp(B.state, "ok") != 0) { o.raw("}"); return; }
  o.raw(",\"low\":"); put_level(o, a, B.lo);
  o.raw(",\"high\":"); put_level(o, a, B.hi);
  o.raw(",\"margin\":"); put_level(o, a, B.margin);
  o.f(",\"windows_compared\":%" PRIu64 ",\"windows_outside\":%" PRIu64 ",\"intervals_total\":%zu,\"intervals_shown\":%zu,\"intervals\":[",
      B.win_cmp, B.win_out, B.total, B.iv.size());
  for (size_t i = 0; i < B.iv.size(); ++i) {
    const auto& x = B.iv[i];
    if (i) o.raw(",");
    o.f("{\"side\":\"%s\",\"start\":%" PRIu64 ",\"end\":%" PRIu64 ",\"length\":%" PRIu64, x.above ? "above" : "below", x.s, x.e, x.e - x.s);
    a.ta.put(o, "start_time", x.s); a.ta.put(o, "end_time", x.e - 1); a.ta.put_dur(o, "duration_s", x.e - x.s);
    o.raw(",\"peak_median\":"); put_level(o, a, x.peak);
    o.raw(",\"beyond_range\":"); put_level(o, a, x.above ? x.peak - B.hi : B.lo - x.peak);
    o.raw("}");
  }
  o.raw("]}");
}

// summary --plateaus (see plateau_scan). Only written when --plateaus is given
static void put_plateaus(Out& o, const Analysis& a) {
  const auto& P = a.pl;
  o.f(",\"plateaus\":{\"note\":\"short level shifts that return (about 4 to 40 points; spikes of at most 3 points are the detector's), both sides agreeing, so a step is not one. score = shift / noise of window medians at that scale, reported above %g. Check with zoom\",\"threshold\":%g,\"scales\":[", kPlC, kPlC);
  for (size_t i = 0; i < P.scales.size(); ++i) {
    const auto& sc = P.scales[i];
    if (i) o.raw(",");
    o.f("{\"window\":%u,\"noise\":", sc.w);
    if (sc.used) put_level(o, a, sc.noise); else o.raw("null");
    o.raw("}");
  }
  o.f("],\"intervals_total\":%zu,\"intervals_shown\":%zu,\"intervals\":[", P.total, P.iv.size());
  for (size_t i = 0; i < P.iv.size(); ++i) {
    const auto& x = P.iv[i];
    if (i) o.raw(",");
    o.f("{\"direction\":\"%s\",\"start\":%" PRIu64 ",\"end\":%" PRIu64 ",\"length\":%" PRIu64, x.up ? "up" : "down", x.s, x.e, x.e - x.s);
    a.ta.put(o, "start_time", x.s); a.ta.put(o, "end_time", x.e - 1); a.ta.put_dur(o, "duration_s", x.e - x.s);
    o.raw(",\"level\":"); put_level(o, a, x.level);
    o.raw(",\"level_around\":"); put_level(o, a, x.around);
    o.raw(",\"score\":"); o.num(std::round(x.score * 10) / 10);
    o.raw("}");
  }
  o.raw("]}");
}

// summary --drift (see drift_scan). Only written when --drift is given
static void put_drift(Out& o, const Analysis& a) {
  const auto& D = a.dr;
  o.f(",\"drift\":{\"note\":\"slow drifts out of the range of the first 20%% of the file (reference): CUSUM of how far %" PRIu64 "-point window medians go past the range + margin, in units of the noise of a window median. start = where the sum left 0, alarm = where it passed %g, end = where it came back to 0. A drift that stays inside the reference range is not reported. Check with zoom\",\"state\":\"%s\",\"window\":%" PRIu64,
      D.W, kDrH, D.ok ? "ok" : "too_short", D.W);
  if (!D.ok) { o.raw("}"); return; }
  o.f(",\"reference_windows\":%" PRIu64 ",\"reference_level\":", D.ref_windows); put_level(o, a, D.ref_level);
  o.raw(",\"low\":"); put_level(o, a, D.lo);
  o.raw(",\"high\":"); put_level(o, a, D.hi);
  o.raw(",\"margin\":"); put_level(o, a, D.margin);
  o.raw(",\"noise\":"); put_level(o, a, D.noise);
  o.f(",\"threshold\":%g,\"intervals_total\":%zu,\"intervals_shown\":%zu,\"intervals\":[", kDrH, D.total, D.iv.size());
  for (size_t i = 0; i < D.iv.size(); ++i) {
    const auto& x = D.iv[i];
    if (i) o.raw(",");
    o.f("{\"direction\":\"%s\",\"start\":%" PRIu64 ",\"alarm\":%" PRIu64 ",\"end\":%" PRIu64 ",\"length\":%" PRIu64, x.up ? "up" : "down", x.s, x.alarm, x.e, x.e - x.s);
    a.ta.put(o, "start_time", x.s); a.ta.put(o, "alarm_time", x.alarm); a.ta.put(o, "end_time", x.e - 1); a.ta.put_dur(o, "duration_s", x.e - x.s);
    o.raw(",\"level_change\":"); put_level(o, a, x.change);
    o.raw(",\"peak\":"); o.num(std::round(x.peak * 10) / 10);
    o.raw("}");
  }
  o.raw("]}");
}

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
  if (a.fi.has_time_records()) {   // version 5: order of the stored times (from the time records; splog verify also checks the seal)
    const VerifyState& v = a.ord;
    o.f(",\"order\":{\"exact_times\":%s,\"sealed\":%s,\"outliers\":%" PRIu64 ",\"jumped_ahead\":%" PRIu64 ",\"late\":%" PRIu64 ",\"max_lateness_s\":",
        a.ta.ex ? "true" : "false", a.fi.sealed() ? "true" : "false", v.k, v.k_early, v.k - v.k_early);
    o.num(double(v.max_late) / 1e9);
    o.f(",\"backward_steps\":%" PRIu64 ",\"witness_ok\":%s,\"first_outliers\":[", v.backward, v.witness_ok ? "true" : "false");
    for (size_t i = 0; i < v.listed.size(); ++i) {
      const auto& it = v.listed[i];
      if (i) o.raw(",");
      o.f("{\"index\":%" PRIu64 ",\"time\":", it.index); o.str(iso_exact(it.t, a.ta));
      o.f(",\"kind\":\"%s\"", it.early ? "jumped_ahead" : "late");
      if (!it.early) { o.raw(",\"lateness_s\":"); o.num(double(it.late_ns) / 1e9); }
      o.raw("}");
    }
    o.raw("],\"note\":\"outliers: points whose stored time breaks the time order (the fewest such points); run splog verify for the full list and the seal check\"}");
  }
  o.raw(",\"detector\":"); put_detector(o, a);
  // global
  o.f(",\"global\":{\"blocks\":%zu,\"samples\":%" PRIu64 ",\"stats_available\":%s", a.blocks.size(), a.valid, a.stats ? "true" : "false");
  if (a.stats) {
    o.f(",\"mainline_samples\":%" PRIu64 ",\"mainline_min\":", a.nA); put_value(o, a.gmin, a.vt);
    o.raw(",\"mainline_max\":"); put_value(o, a.gmax, a.vt);
    // which block it is in (the first block where it appears); a hint for zoom
    o.f(",\"mainline_min_block\":%" PRIu64 ",\"mainline_max_block\":%" PRIu64, a.gmin_blk, a.gmax_blk);
    // exact position (first point in that block's mainline); can be passed to zoom --center as is
    o.raw(",\"mainline_min_index\":"); if (a.gmin_idx >= 0) o.f("%" PRId64, a.gmin_idx); else o.raw("null");
    if (a.gmin_idx >= 0) a.ta.put(o, "mainline_min_time", static_cast<uint64_t>(a.gmin_idx));
    o.raw(",\"mainline_max_index\":"); if (a.gmax_idx >= 0) o.f("%" PRId64, a.gmax_idx); else o.raw("null");
    if (a.gmax_idx >= 0) a.ta.put(o, "mainline_max_time", static_cast<uint64_t>(a.gmax_idx));
    // run [start, end) containing that point where the same value continues. length > 1 is the dropout / stuck run itself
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
    // sustained levels: catches slow excursions (a drift down or up over many points) that the spike / step detector does not flag
    if (a.lvl_win) {
      o.f(",\"sustained_level\":{\"note\":\"median of the mainline per window of %" PRIu64 " points; extent = neighbouring windows past halfway from typical to the extreme. Check these ranges with zoom\",\"window\":%" PRIu64 ",\"typical\":", a.lvl_win, a.lvl_win);
      put_level(o, a, a.lvl_typ);
      auto put_ext = [&](const char* k, const Analysis::LevelExt& L) {
        o.f(",\"%s\":", k);
        if (!L.ok) { o.raw("null"); return; }
        o.f("{\"start\":%" PRIu64 ",\"end\":%" PRIu64 ",\"median\":", L.s, L.e); put_level(o, a, L.med);
        a.ta.put(o, "start_time", L.s);
        o.f(",\"extent_start\":%" PRIu64 ",\"extent_end\":%" PRIu64 ",\"extent_length\":%" PRIu64, L.xs, L.xe, L.xe - L.xs);
        a.ta.put(o, "extent_start_time", L.xs); a.ta.put_dur(o, "extent_duration_s", L.xe - L.xs);
        o.raw("}");
      };
      put_ext("lowest", a.lvl_lo); put_ext("highest", a.lvl_hi);
      o.raw("}");
    }
    // trend segments: where the mainline rose or fell consistently, spikes ignored (window medians; see splog_trend.hpp)
    if (a.trend.computed) {
      const auto& T = a.trend;
      o.f(",\"trends\":{\"note\":\"rises and falls of the mainline, spikes ignored: ZigZag over medians of %" PRIu64 "-point windows, keeping the part of each swing that moved consistently; the largest %zu by change are listed. abrupt = done within one window. level_before/after = median just outside the segment, spikes = anomaly clusters inside it. A repeating up-and-down is reported once under oscillation, not as segments. Check with zoom\",\"window\":%" PRIu64, T.W, splog_trend::kMaxLegs, T.W);
      o.f(",\"no_trend\":%s", T.no_trend ? "true" : "false");
      if (!T.no_trend) { o.raw(",\"threshold\":"); put_level(o, a, T.h); }
      o.f(",\"omitted\":%zu,\"oscillation\":", T.omitted);
      if (!T.osc.ok) o.raw("null");
      else {
        o.f("{\"start\":%" PRIu64 ",\"end\":%" PRIu64, T.osc.s, T.osc.e);
        a.ta.put(o, "start_time", T.osc.s);
        o.raw(",\"period_points\":"); o.num(std::round(T.osc.period_pts * 10) / 10);
        if (a.ta.period) { o.raw(",\"period_s\":"); o.num(T.osc.period_pts * a.ta.p); }
        o.f(",\"cycles\":%ld,\"amplitude\":", T.osc.cycles); put_level(o, a, T.osc.amp);
        o.raw("}");
      }
      o.f(",\"segments_shown\":%zu,\"segments\":[", T.segs.size());
      for (size_t i = 0; i < T.segs.size(); ++i) {
        const auto& sg = T.segs[i]; const auto& ti = a.trend_info[i];
        if (i) o.raw(",");
        o.f("{\"direction\":\"%s\",\"abrupt\":%s,\"start\":%" PRIu64 ",\"end\":%" PRIu64 ",\"length\":%" PRIu64,
            sg.up ? "up" : "down", sg.abrupt ? "true" : "false", sg.s, sg.e, sg.e - sg.s);
        a.ta.put(o, "start_time", sg.s); a.ta.put(o, "end_time", sg.e - 1); a.ta.put_dur(o, "duration_s", sg.e - sg.s);
        o.raw(",\"level_before\":"); put_level(o, a, ti.before);
        o.raw(",\"level_after\":"); put_level(o, a, ti.after);
        o.f(",\"spikes\":%" PRIu64 ",\"missing\":%" PRIu64 "}", ti.spikes, ti.missing);
      }
      o.raw("]}");
    }
  }
  if (a.bl.asked) put_baseline(o, a);
  if (a.pl.asked) put_plateaus(o, a);
  if (a.dr.asked) put_drift(o, a);
  o.raw("}");
  put_missing(o, a);
  // detected_anomalies
  Quant q = quantiles(a);
  auto dec = deciles(a);
  o.f(",\"detected_anomalies\":{\"note\":\"points the detector put in stream B under the config in 'detector'; 0 does not mean no anomalies\""
      ",\"count\":%" PRIu64 ",\"rate\":", a.nB);
  o.num(a.valid > a.nmiss ? double(a.nB) / double(a.valid - a.nmiss) : NAN);
  o.f(",\"max_run\":%" PRIu64 ",\"events\":%" PRIu64 ",\"merge_gap\":%u,\"nonfinite\":%" PRIu64 ",\"zero_valued\":%" PRIu64, a.max_run, a.nclusters, opt.merge_gap,
      a.nonfinite, a.zero);
  o.raw(",\"abs_diff_from_block_mean\":"); put_quant(o, q, a.vt.mul);
  o.f(",\"amplitude_sigma_hist\":{\"lt10\":%" PRIu64 ",\"10_100\":%" PRIu64 ",\"100_1000\":%" PRIu64 ",\"ge1000\":%" PRIu64 ",\"unknown\":%" PRIu64 "}",
      a.hist_sigma[0], a.hist_sigma[1], a.hist_sigma[2], a.hist_sigma[3], a.hist_sigma[4]);
  // deciles: share = fraction of all anomalies in that part (sums to 1), rate = anomaly rate of that part (count / points)
  auto rate = decile_rates(a);
  o.raw(",\"anomaly_rate_by_decile\":[");
  for (int k = 0; k < 10; ++k) { if (k) o.raw(","); if (std::isfinite(rate[k])) o.f("%.5f", rate[k]); else o.raw("null"); }
  // anomaly rate without stuck-value candidates (shows where non-stuck anomalies such as spikes increased). Same as above if there are no candidates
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
  // step_candidates (version 3: the largest per block, plus the count).
  // level_shift = mainline median of the 64 points from the step on - that of the 64 points before it
  // (fallback: mean of the next block - mean of the previous block). persistent if |level_shift| >= |jump|/2
  // (spikes longer than M points are also detected as steps, but they return, so the level does not change)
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
      o.raw(",\"jump\":"); put_level(o, a, st.jump);
      o.raw(",\"level_shift\":"); put_level(o, a, st.shift);
      const BlkRec& sb = a.blocks[st.blk];
      if (std::isfinite(sb.lvl_before) && std::isfinite(sb.lvl_after)) {
        o.raw(",\"level_before\":"); put_level(o, a, sb.lvl_before);
        o.raw(",\"level_after\":"); put_level(o, a, sb.lvl_after);
      }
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
    if (a.nmin_idx[r] >= 0 || a.nmax_idx[r] >= 0) {   // add the positions before the closing }
      o.s.pop_back();
      o.raw(",\"min_index\":"); if (a.nmin_idx[r] >= 0) o.f("%" PRId64, a.nmin_idx[r]); else o.raw("null");
      if (a.nmin_idx[r] >= 0) a.ta.put(o, "min_time", static_cast<uint64_t>(a.nmin_idx[r]));
      o.raw(",\"max_index\":"); if (a.nmax_idx[r] >= 0) o.f("%" PRId64, a.nmax_idx[r]); else o.raw("null");
      if (a.nmax_idx[r] >= 0) a.ta.put(o, "max_time", static_cast<uint64_t>(a.nmax_idx[r]));
      o.raw("}");
    }
  }
  o.raw("]");
  put_sealer_header(o, a.fi);   // last: present, but not in front (addendum 3, R3)
  o.raw("}");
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
  // setting differences (sigma0 excluded; both values are just listed)
  const FileInfo &fa = A.fi, &fb = B.fi;
  std::string diff;
  Out d;
  auto add = [&](const char* k, double x, double y) { if (x != y) { if (!d.s.empty()) d.raw(","); d.f("\"%s\":", k); pair_num(d, x, y); } };
  auto addb = [&](const char* k, bool x, bool y) { if (x != y) { if (!d.s.empty()) d.raw(","); d.f("\"%s\":[%s,%s]", k, x ? "true" : "false", y ? "true" : "false"); } };
  bool known = fa.has_config && fb.has_config;
  if (known) {
    add("k", fa.k, fb.k); addb("adaptive", fa.adaptive, fb.adaptive); add("M", fa.M, fb.M); add("L", fa.L, fb.L); add("step_rule", fa.step_rule, fb.step_rule);
    addb("separate", fa.separate, fb.separate);
    // the detector rules changed for float32 in v0.2 (they are the same for int32)
    if ((fa.dtype == DType::F32 || fb.dtype == DType::F32) && fa.det_ver != fb.det_ver) add("rules", fa.det_ver, fb.det_ver);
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
  // anomalies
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
  // stuck values (drops to 0, rails)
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
  // breakdown of the anomaly count difference: stuck-value candidates (union of both files) and the rest (spikes, steps, dropouts, ...)
  {
    const int64_t tot = static_cast<int64_t>(B.nB) - static_cast<int64_t>(A.nB);
    o.f(",\"delta_breakdown\":{\"total\":%" PRId64 ",\"stuck_values\":%" PRId64 ",\"other\":%" PRId64
        ",\"note\":\"delta = B - A; stuck_values = sum of deltas over stuck_values.candidates; other = the rest (spikes, steps, dropouts...)\"}",
        tot, stuck_delta, tot - stuck_delta);
  }
  // positional skew (whole range in 10 parts). rate = anomaly rate of the part (count / points), share = fraction of all anomalies in the part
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
  // ranges that differ: compare B counts per 8-block window, join windows with |diff| > 4*sqrt(total+1) (gaps up to 1 window). Top 5 by |diff|, sorted by start
  {
    const size_t W = 8;
    size_t nbk = 0;
    for (auto* x : ab) if (!x->blocks.empty()) nbk = std::max<size_t>(nbk, x->blocks.back().base / kBlock + 1);
    std::vector<uint64_t> ca(nbk, 0), cb(nbk, 0), pa(nbk, 0), pb(nbk, 0);
    for (auto& b : A.blocks) { ca[b.base / kBlock] = b.anom(); pa[b.base / kBlock] = b.n - b.nmiss; }
    for (auto& b : B.blocks) { cb[b.base / kBlock] = b.anom(); pb[b.base / kBlock] = b.n - b.nmiss; }
    struct Rg { size_t w0, w1; int64_t d; uint64_t na, nb, ptsa, ptsb; };
    std::vector<Rg> rg;
    const size_t nw = (nbk + W - 1) / W;
    size_t last_flag = SIZE_MAX;
    for (size_t w = 0; w < nw; ++w) {
      uint64_t sa2 = 0, sb2 = 0, qa2 = 0, qb2 = 0;
      for (size_t i = w * W; i < std::min(nbk, (w + 1) * W); ++i) { sa2 += ca[i]; sb2 += cb[i]; qa2 += pa[i]; qb2 += pb[i]; }
      if (!qa2 || !qb2) continue;   // skip windows that cannot be read in either file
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
  // mainline and steps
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
  if (!src.f) { std::fprintf(stderr, TR("cannot open %s\n", "開けません: %s\n"), path.c_str()); return 2; }
  std::setvbuf(src.f, g_vbuf[0], _IOFBF, 1 << 16);   // range reads, so a small buffer
  Analysis a; a.path = path;
  if (!sd.open(src.reader())) {
    o.f("{\"schema_version\":1,\"command\":\"zoom\",\"status\":\"corrupt\",\"reason\":\"%s\"}", fail_name(sd.fail_reason()));
    std::fclose(src.f); return 1;
  }
  a.fi = sd.info();
  a.vt = vt_of(a.fi); a.ta.init(a.fi);
  const DType dt = a.fi.dtype;
  // index (walks headers only; about 1 ms for 10M points). Even if it stops at a corrupt header, the index up to there is usable
  static uint64_t ib[4096];
  BlockIndex idx; idx.reset(ib, 4096);
  sd.build_index(idx);
  Status ist = sd.status();
  const uint64_t avail = idx.total;   // points confirmed by the headers
  std::vector<uint32_t> val(count);
  std::vector<uint8_t> flag(count, 0), have(count, 0);
  const bool exact = a.fi.has_time_records();
  std::vector<int64_t> rtime(exact ? count : 0);
  std::vector<uint8_t> rtime_ok(exact ? count : 0, 0);
  static BlockTimes bt;
  bt.seq = -1;
  if (exact) sd.set_ext_handler(BlockTimes::on_ext, &bt);
  struct Bad { uint64_t block, s, e; Fail r; };
  std::vector<Bad> bad;
  Status st = Status::Ok;
  uint64_t end = start + count;
  // decode block by block; record the reason for corrupt blocks and move on
  for (uint64_t b = start / kBlock; b * kBlock < end; ++b) {
    uint64_t s = std::max<uint64_t>(start, b * kBlock), e = std::min<uint64_t>(end, (b + 1) * kBlock);
    if (ist != Status::Ok && s >= avail) {   // beyond the index (cut or corrupt header)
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
    if (exact)
      for (uint64_t i = s; i < s + got; ++i)
        if (bt.has(i)) { rtime[i - start] = bt.at(i); rtime_ok[i - start] = 1; }
    if (got < e - s) { if (st == Status::Ok) st = sd.status() == Status::Ok ? Status::Ok : sd.status(); break; }   // end of data
  }
  if (ist == Status::Corrupt && st == Status::Ok && end > avail) st = Status::Corrupt;
  sd.set_ext_handler(nullptr, nullptr);
  // missing points (NaN) are stored in B but are not anomalies (as in summary): is_anomaly = 0
  if (dt == DType::F32)
    for (uint64_t i = 0; i < count; ++i)
      if (have[i] && (val[i] & 0x7F800000u) == 0x7F800000u && (val[i] & 0x007FFFFFu)) flag[i] = 0;
  uint64_t nret = 0;
  for (uint64_t i = 0; i < count; ++i) nret += have[i];
  // real end of the data (if the range sticks out)
  uint64_t data_end = avail;
  std::fclose(src.f);
  ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  if (csv) {
    o.f("# schema_version=1 command=zoom start=%" PRIu64 " end=%" PRIu64 " status=%s returned=%" PRIu64 "\n", start, end, status_name(st), nret);
    if (a.fi.has_config) o.f("# detector k=%g adaptive=%d sigma0_raw=%.9g M=%u L=%u step_rule=%g\n", a.fi.k, a.fi.adaptive, a.fi.sigma0, a.fi.M, a.fi.L, a.fi.step_rule);
    if (a.vt.sc) o.f("# value = stored integer * 10^%d (values below are already scaled)\n", a.vt.sc);
    if (exact) o.raw("# time: exact (stored time of every row)\n");
    else if (a.ta.has_time()) o.f("# time start=%s period_s=%.15g (time of index i = file start + i * period_s)\n", a.ta.at(start).c_str(), a.ta.p);
    for (auto& x : bad) o.f("# corrupt block=%" PRIu64 " start=%" PRIu64 " end=%" PRIu64 " reason=%s\n", x.block, x.s, x.e, fail_name(x.r));
    o.raw(exact ? (dt == DType::F32 ? "index,time,value,bits,is_anomaly\n" : "index,time,value,is_anomaly\n")
                : (dt == DType::F32 ? "index,value,bits,is_anomaly\n" : "index,value,is_anomaly\n"));
    for (uint64_t i = 0; i < count; ++i) {
      if (!have[i]) continue;
      uint32_t r = val[i];
      if (exact) {   // "index,time,..." : print index and time, then the value columns without the index
        o.f("%" PRIu64 ",%s,", start + i, rtime_ok[i] ? iso_exact(rtime[i], a.ta).c_str() : "");
        if (dt == DType::F32) {
          float x; std::memcpy(&x, &r, 4);
          if (std::isnan(x)) o.f("NaN,0x%08x,%d\n", r, flag[i]);
          else if (std::isinf(x)) o.f("%s,0x%08x,%d\n", x > 0 ? "Inf" : "-Inf", r, flag[i]);
          else o.f("%s,0x%08x,%d\n", splog_io::shortest_float(x).c_str(), r, flag[i]);
        } else if (a.vt.sc) o.f("%s,%d\n", splog_io::scaled_int_str(static_cast<int32_t>(r), a.vt.sc).c_str(), flag[i]);
        else o.f("%" PRId32 ",%d\n", static_cast<int32_t>(r), flag[i]);
        continue;
      }
      if (dt == DType::F32) {
        float x; std::memcpy(&x, &r, 4);
        if (std::isnan(x)) o.f("%" PRIu64 ",NaN,0x%08x,%d\n", start + i, r, flag[i]);
        else if (std::isinf(x)) o.f("%" PRIu64 ",%s,0x%08x,%d\n", start + i, x > 0 ? "Inf" : "-Inf", r, flag[i]);
        else o.f("%" PRIu64 ",%s,0x%08x,%d\n", start + i, splog_io::shortest_float(x).c_str(), r, flag[i]);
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
  if (exact) {   // format v5: the real time of every row
    bool any = false;
    for (uint64_t i = 0; i < count; ++i) if (have[i] && rtime_ok[i]) { o.raw(",\"start_time\":"); o.str(iso_exact(rtime[i], a.ta)); any = true; break; }
    o.raw(",\"time_rule\":\"exact: row_times[k] is the stored time of rows[k]\",\"row_times\":[");
    bool f1 = true;
    for (uint64_t i = 0; i < count; ++i) {
      if (!have[i]) continue;
      if (!f1) o.raw(",");
      f1 = false;
      if (rtime_ok[i]) o.str(iso_exact(rtime[i], a.ta)); else o.raw("null");
    }
    o.raw("]");
    (void)any;
  } else if (a.ta.has_time()) {   // row time = start_time + (index - start) x period_s
    o.raw(",\"start_time\":"); o.str(a.ta.at(start));
    o.f(",\"period_s\":%.15g", a.ta.p);
    o.raw(",\"time_rule\":\"time of row = start_time + (index - start) * period_s (restart at time_jump_in_range if present)\"");
    if (a.ta.approx_after(end)) o.f(",\"times_approximate_from_index\":%" PRIu64, a.ta.first_irregular);
    for (int k = 0; k < a.ta.na; ++k)   // if a time jump falls inside the range, row times are not simply start_time + delta * period
      if (a.ta.aidx[k] > start && a.ta.aidx[k] < end) {
        o.f(",\"time_jump_in_range\":{\"index\":%" PRIu64 ",\"time\":", a.ta.aidx[k]); o.str(a.ta.at(a.ta.aidx[k])); o.raw("}");
        break;
      }
  }
  a.sigma_value = a.fi.sigma0 * sigma_unit(a.fi, NAN);
  o.raw(",\"detector\":");
  if (a.fi.has_config) {   // zoom does not read the overall mean, so sigma0_approx is not output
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
      else o.raw(splog_io::shortest_float(x).c_str());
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
// Writes the values out. csv: index[,time],value (exact: decimals with the stored digits, floats as the shortest round-trip form)
// raw: the stored 4 bytes (i32/f32). raw-src: the source type (i16/u16 as 2 bytes, f64 as 8 bytes; not for text sources)
// Corrupt blocks are skipped in csv (reported on stderr); raw/raw-src stop there.
static int decode_cmd(const std::string& path, uint64_t start, uint64_t count, bool has_range, const std::string& fmt,
                      const std::string& outp, StreamDecoder& sd) {
  FileSrc src; src.f = splog_platform::u8fopen(path, "rb");
  if (!src.f) { std::fprintf(stderr, TR("cannot open %s\n", "開けません: %s\n"), path.c_str()); return 2; }
  std::setvbuf(src.f, g_vbuf[0], _IOFBF, sizeof g_vbuf[0]);
  if (!sd.open(src.reader())) { std::fprintf(stderr, TR("corrupt file header (%s)\n", "ファイルヘッダが壊れています（%s）\n"), fail_name(sd.fail_reason())); std::fclose(src.f); return 1; }
  const FileInfo fi = sd.info();
  const VT vt = vt_of(fi);
  TimeAxis ta; ta.init(fi);
  const SrcType srct = fi.has_meta ? fi.meta.src : SrcType::Unknown;
  if (fmt == "raw-src" && (srct == SrcType::Text || srct == SrcType::Unknown)) {
    std::fprintf(stderr, TR("raw-src: the source type is %s; use --format csv or raw\n", "raw-src: 元の型が %s です。--format csv か raw を使ってください\n"), srct == SrcType::Text ? TR("text (CSV)", "テキスト（CSV）") : TR("unknown (format v1-v3)", "不明（形式 v1〜v3）"));
    std::fclose(src.f); return 2;
  }
  static uint64_t ib[4096];
  BlockIndex idx; idx.reset(ib, 4096);
  sd.build_index(idx);
  const Status ist = sd.status();
  const uint64_t avail = idx.total;
  if (!has_range) { start = 0; count = avail; }
  static BlockTimes bt;
  const bool exact = fi.has_time_records();   // format v5: every point's real time is stored
  bt.seq = -1;
  if (exact) sd.set_ext_handler(BlockTimes::on_ext, &bt);
  const uint64_t end = start + count;
  FILE* out = stdout;
  if (!outp.empty() && outp != "-") { out = splog_platform::u8fopen(outp, "wb"); if (!out) { std::fprintf(stderr, TR("cannot create %s\n", "作れません: %s\n"), outp.c_str()); std::fclose(src.f); return 2; } }
  const bool csv = fmt == "csv";
  std::string line;
  if (csv) {
    line = ta.has_time() || exact ? "index,time,value\n" : "index,value\n";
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
      if (ist != Status::Ok) { std::fprintf(stderr, TR("%s from index %" PRIu64 " (block %" PRIu64 "); the rest is unreadable\n", "%s: index %" PRIu64 "（ブロック %" PRIu64 "）から先は読めません\n"), ist == Status::Truncated ? TR("truncated", "切れています") : TR("corrupt", "壊れています"), s, b); rc = 1; }
      break;
    }
    const size_t got = sd.decode_range(s, e - s, val, &idx, nullptr);
    if (got == SIZE_MAX) {
      std::fprintf(stderr, "corrupt block %" PRIu64 " [%" PRIu64 ", %" PRIu64 ") reason=%s%s\n", b, s, e, fail_name(sd.fail_reason()),
                   csv && fail_is_payload(sd.fail_reason()) ? TR(" (skipped)", "（飛ばしました）") : "");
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
        if (exact) {
          if (!bt.has(i)) { std::fprintf(stderr, TR("time record missing for index %" PRIu64 "\n", "index %" PRIu64 " の時刻レコードがありません\n"), i); rc = 1; buf += ','; }
          else { buf += iso_exact(bt.at(i), ta); buf += ','; }
        } else if (ta.has_time()) { buf += ta.at(i); buf += ','; }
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
        if (!fits) { std::fprintf(stderr, TR("value %d at index %" PRIu64 " does not fit the source type\n", "値 %d（index %" PRIu64 "）は元の型に収まりません\n"), v, i); rc = 1; break; }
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
  sd.set_ext_handler(nullptr, nullptr);
  std::fclose(src.f);
  if (out != stdout && std::fclose(out) != 0) { std::fprintf(stderr, "%s", TR("write failed\n", "書き出しに失敗しました\n")); return 2; }
  if (out == stdout) std::fflush(stdout);
  std::fprintf(stderr, TR("decoded %" PRIu64 " points\n", "%" PRIu64 " 点を復元しました\n"), written);
  return rc;
}


// ------------------------------------------------------------------ verify (format v5/v6: chain, seal, signature, order witness)
// Reads every block (all CRCs), every time record and the seal, then:
//   - version 6: follows the SHA-256 block chain (links in every block header, head in the trailer) and reports the first
//     block that no longer matches; checks seal version 2 (seal hash, chain head, file length, block count, order statistics);
//     with --verify-key checks the Ed25519 signature of the seal hash
//   - version 5: recomputes the SHA-256 of the bytes before the seal and compares it with the seal (content_sha256_ok)
//   - checks the order witness: with the listed outliers removed, the times never decrease (n - k - 1 comparisons)
//   - computes the SHA-256 of the whole file; --expect HEX / --anchor RECORD compare it with a value kept elsewhere
// --tolerance DUR also counts the outliers that are late by more than DUR (outliers within DUR are only reordered a little).
// Verdict: "ok" (everything the file claims was checked and holds), "failed", or "partial" (nothing failed, but something
// could not be checked, e.g. a signature without --verify-key). Never report "partial" as success.
// --dir DIR verifies every splog file in a folder and reports missing / repeated series numbers.
static bool sha_file(FILE* f, uint64_t upto, bool all, uint8_t out[32]) {
  if (std::fseek(f, 0, SEEK_SET) != 0) return false;
  Sha256 h;
  static char buf[1 << 16];
  uint64_t done = 0;
  for (;;) {
    size_t want = sizeof buf;
    if (!all) { if (done >= upto) break; want = static_cast<size_t>(std::min<uint64_t>(want, upto - done)); }
    size_t r = std::fread(buf, 1, want, f);
    if (r == 0) break;
    h.update(buf, r); done += r;
  }
  if (std::ferror(f) || (!all && done != upto)) return false;
  h.final(out);
  return true;
}
static std::string lower_hex(std::string e) {
  for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return e;
}
struct VerifyOpt {
  int64_t tol_ns = -1;
  size_t max_list = 20;
  std::string expect;                 // lower-case hex, or empty
  bool anchor = false;                // --anchor given
  struct AnchorRec {                  // one "splog anchor" line (every field but file_sha may be absent)
    std::string file, file_sha, seal_sha, series_id;
    bool has_series = false; uint64_t seq = 0;
  };
  std::vector<AnchorRec> anchors;     // every record of the --anchor argument, in order
  bool key = false;                   // --verify-key given
  uint8_t pk[32] = {}, fp[32] = {};
};
// file name without the folder (as "splog anchor" writes it)
static std::string base_name(const std::string& p) {
  const size_t k = p.find_last_of("/\\");
  return k == std::string::npos ? p : p.substr(k + 1);
}
struct VerifyRes {
  bool opened = false;
  int version = 0;
  std::string status, verdict = "failed", chain = "absent", signature = "unsigned", identity = "absent";
  bool sealed = false, has_series = false;
  std::string series_id, key_fp, file_sha, seal_sha, chain_head;
  uint64_t seq = 0, points = 0, bytes = 0;
  // time range and gaps (files with time records), for the gaps between the files of a series
  struct Gap { std::string from, to; int64_t missing_ns; };
  bool has_times = false; int64_t t_first = 0, t_last = 0, period_ns = 0;
  std::string first_iso, last_iso;
  uint64_t ngaps = 0; int64_t gap_total = 0; Gap gap_max{"", "", 0};
  std::vector<Gap> gaps;
  std::vector<std::string> problems, unverified, nonconformities;
};
static std::string json_list(const std::vector<std::string>& v) {
  Out o; o.raw("[");
  for (size_t i = 0; i < v.size(); ++i) { if (i) o.raw(","); o.str(v[i]); }
  o.raw("]");
  return o.s;
}
static void put_gap(Out& o, const VerifyRes::Gap& g) {
  o.raw("\"from\":"); o.str(g.from); o.raw(",\"to\":"); o.str(g.to);
  o.raw(",\"missing_s\":"); o.num(double(g.missing_ns) / 1e9);
}
static void put_gap_totals(Out& o, uint64_t n, int64_t total_ns, int64_t longest_ns) {
  o.f("\"count\":%" PRIu64 ",\"total_missing_s\":", n); o.num(double(total_ns) / 1e9);
  o.raw(",\"longest_missing_s\":"); o.num(double(longest_ns) / 1e9);
}
static void verify_one(const std::string& path, const VerifyOpt& opt, StreamDecoder& sd, Out& o, VerifyRes& R) {
  R = VerifyRes{};
  FileSrc src; src.f = splog_platform::u8fopen(path, "rb");
  o.raw("{\"schema_version\":1,\"command\":\"verify\",\"file\":"); o.str(path);
  if (!src.f) {
    R.status = "io_error"; R.problems.push_back("cannot open the file");
    o.raw(",\"status\":\"io_error\",\"problems\":"); o.raw(json_list(R.problems).c_str()); o.raw(",\"verdict\":\"failed\"}");
    return;
  }
  std::setvbuf(src.f, g_vbuf[0], _IOFBF, sizeof g_vbuf[0]);
  std::vector<std::string>& problems = R.problems;
  std::vector<std::string>& unverified = R.unverified;
  if (!sd.open(src.reader())) {
    std::fclose(src.f);
    R.status = "corrupt"; problems.push_back(std::string("file header: ") + fail_name(sd.fail_reason()));
    o.f(",\"status\":\"corrupt\",\"reason\":\"%s\",\"problems\":", fail_name(sd.fail_reason()));
    o.raw(json_list(problems).c_str()); o.raw(",\"verdict\":\"failed\"}");
    return;
  }
  R.opened = true;
  const FileInfo fi = sd.info();
  const bool v6 = fi.version >= 6;
  R.version = fi.version; R.sealed = fi.sealed();
  TimeAxis ta; ta.init(fi);
  static VerifyState v;
  v = VerifyState{};
  v.tol = opt.tol_ns; v.max_list = opt.max_list;
  v.period_ns = ta.period && ta.p < 1e9 ? static_cast<int64_t>(std::llround(ta.p * 1e9)) : 0;
  sd.set_ext_handler(VerifyState::on_ext, &v);
  // version 6: follow the chain past blocks whose payload alone is damaged, so the first changed block can be named
  struct Bad { std::vector<uint64_t> blocks; static void cb(void* u, uint64_t b, uint64_t, uint32_t, Fail) { static_cast<Bad*>(u)->blocks.push_back(b); } } bad;
  sd.set_corrupt_handler(v6 ? Bad::cb : nullptr, &bad);
  sd.set_chain_check(v6);
  uint64_t points = 0, blocks = 0;
  sd.decode_blocks([&](uint64_t base, const uint32_t*, uint32_t n) {
    if (fi.has_time_records()) {
      if (v.pend_seq != static_cast<int64_t>(blocks) || v.pend_n != n) {
        if (v.time_ok) { char b[128]; std::snprintf(b, sizeof b, "block %" PRIu64 " has no matching time record", blocks); v.time_problem = b; }
        v.time_ok = false;
      }
      v.pend_seq = -1;
    }
    points = base + n; ++blocks; v.base = points;
  });
  // blocks skipped in tolerant mode still count as blocks (their points are not decoded)
  if (!bad.blocks.empty()) { blocks = sd.chain_blocks(); }
  sd.set_ext_handler(nullptr, nullptr);
  sd.set_corrupt_handler(nullptr, nullptr);
  sd.set_chain_check(false);
  const Status st = sd.status();
  R.status = status_name(st);
  R.points = points;
  if (fi.has_time_records() && v.trec != blocks && v.time_ok && bad.blocks.empty()) { v.time_ok = false; v.time_problem = "time record without a block"; }
  o.f(",\"format_version\":%d,\"status\":\"%s\"", fi.version, status_name(st));
  if (st != Status::Ok) {
    std::string p = std::string("file is ") + status_name(st);
    if (!bad.blocks.empty()) { char b[96]; std::snprintf(b, sizeof b, " (payload damaged in %zu block(s), first %" PRIu64 ")", bad.blocks.size(), bad.blocks[0]); p += b; }
    else if (st == Status::Corrupt) p += std::string(" (") + fail_name(sd.fail_reason()) + ")";
    problems.push_back(p);
  }
  o.f(",\"points\":%" PRIu64 ",\"blocks\":%" PRIu64, points, blocks);
  // whole-file hash (for comparing with a value kept elsewhere)
  uint8_t fsha[32];
  const bool fsha_ok = sha_file(src.f, 0, true, fsha);
  std::fseek(src.f, 0, SEEK_END);
  const uint64_t fsize = static_cast<uint64_t>(std::ftell(src.f));
  R.bytes = fsize;
  if (fsha_ok) { R.file_sha = Sha256::hex(fsha); o.raw(",\"file_sha256\":"); o.str(R.file_sha); }
  if (!opt.expect.empty()) {
    const bool match = fsha_ok && opt.expect == R.file_sha;
    o.f(",\"expect\":{\"given\":true,\"match\":%s}", match ? "true" : "false");
    if (!match) problems.push_back("file SHA-256 differs from --expect");
  }
  // hash chain (version 6)
  o.raw(",\"chain\":{");
  if (!v6) {
    o.raw("\"present\":false,\"status\":\"absent\",\"note\":\"format v5 and older have no hash chain\"}");
  } else {
    const int64_t fb = sd.chain_first_bad();
    R.chain_head = Sha256::hex(sd.chain_head());
    if (fb != -2) {
      R.chain = "broken";
      o.raw("\"present\":true,\"status\":\"broken\",\"first_bad_block\":");
      if (fb < 0) o.raw("null,\"file_header_changed\":true"); else o.f("%" PRId64 ",\"file_header_changed\":false", fb);
      char b[128];
      if (fb < 0) std::snprintf(b, sizeof b, "hash chain broken: the file header changed");
      else std::snprintf(b, sizeof b, "hash chain broken at block %" PRId64, fb);
      problems.push_back(b);
    } else if (sd.chain_complete()) {
      R.chain = "ok";
      o.raw("\"present\":true,\"status\":\"ok\"");
    } else {
      R.chain = "incomplete";
      o.raw("\"present\":true,\"status\":\"incomplete\"");
      problems.push_back("hash chain could not be followed to the end (the file is cut off or damaged)");
    }
    o.f(",\"blocks_checked\":%" PRIu64 ",\"head\":", sd.chain_blocks()); o.str(R.chain_head);
    o.raw("}");
  }
  // series number (version 6)
  if (fi.has_series) {
    R.has_series = true; R.series_id = fi.series_id; R.seq = fi.seq;
    o.raw(",\"series_id\":"); o.str(fi.series_id); o.f(",\"series_number\":%" PRIu64, fi.seq);
  }
  // seal
  o.f(",\"sealed\":%s", fi.sealed() ? "true" : "false");
  const bool seal_v2 = v.has_seal && v.seal.version >= 2;
  if (fi.sealed()) {
    o.raw(",\"seal\":{");
    if (!v.has_seal) { o.raw("\"present\":false}"); problems.push_back("header says sealed but no seal record was read"); }
    else if (!v6) {
      if (v.seal.version != 1) problems.push_back("unexpected seal version for format v5");
      uint8_t csha[32];
      const bool cok = sha_file(src.f, v.seal_off, false, csha) && std::memcmp(csha, v.seal.sha, 32) == 0;
      o.f("\"present\":true,\"seal_version\":1,\"content_sha256\":"); o.str(Sha256::hex(v.seal.sha));
      o.f(",\"content_sha256_ok\":%s", cok ? "true" : "false");
      if (!cok) problems.push_back("bytes before the seal do not match the seal's SHA-256");
      bool sm = v.seal.total == points;
      if (v.seal.flags & 2)
        sm = sm && v.seal.k == v.k && v.seal.k_early == v.k_early && v.seal.max_late_ns == v.max_late && v.seal.backward == v.backward &&
             v.seal.max_back_ns == v.max_back && v.seal.t_min == v.tmin && v.seal.t_max == v.tmax;
      o.f(",\"stats_match\":%s}", sm ? "true" : "false");
      if (!sm) problems.push_back("order statistics in the seal differ from the data");
    } else {
      const Seal& S = v.seal;
      R.seal_sha = Sha256::hex(S.seal_hash);
      o.f("\"present\":true,\"seal_version\":%d,\"seal_sha256\":", S.version); o.str(R.seal_sha);
      if (!seal_v2) { o.raw("}"); problems.push_back("format v6 needs seal version 2"); }
      else {
        const bool hok = S.seal_hash_ok;
        const bool cok = R.chain == "ok" && std::memcmp(S.chain, sd.chain_head(), 32) == 0;
        const bool lok = S.file_len == fsize, bok = S.nblocks == blocks;
        const bool fok = ((S.flags & 1) != 0) == fi.has_time_records() && ((S.flags & 4) != 0) == fi.is_signed();
        bool sm = S.total == points;
        if (S.flags & 2)
          sm = sm && S.k == v.k && S.k_early == v.k_early && S.max_late_ns == v.max_late && S.backward == v.backward &&
               S.max_back_ns == v.max_back && S.t_min == v.tmin && S.t_max == v.tmax;
        o.f(",\"seal_sha256_ok\":%s,\"chain_head_ok\":%s,\"file_length_ok\":%s,\"block_count_ok\":%s,\"flags_ok\":%s,\"stats_match\":%s}",
            hok ? "true" : "false", cok ? "true" : "false", lok ? "true" : "false", bok ? "true" : "false", fok ? "true" : "false", sm ? "true" : "false");
        if (!hok) problems.push_back("the seal hash does not match the seal's contents");
        if (!cok) problems.push_back("the chain head in the seal differs from the data");
        if (!lok) problems.push_back("the file length in the seal differs from the file");
        if (!bok) problems.push_back("the block count in the seal differs from the data");
        if (!fok) problems.push_back("the seal's flags differ from the file header");
        if (!sm) problems.push_back("order statistics in the seal differ from the data");
      }
    }
  }
  // sealer identity and signature (version 6). The identity names who sealed the file (attribution); it says nothing
  // about whether the data are right. A signature is checked against --verify-key (a key the reader trusts); without
  // it, the signature is only checked against the key embedded in the file and reported as not_checked.
  const bool ident = fi.has_identity();
  R.identity = ident ? "present" : "absent";
  if (ident) R.key_fp = Sha256::hex(fi.key_fp);
  if (ident && !fi.fp_ok) problems.push_back("sealer identity: the fingerprint does not match the public key");
  {
    const char* reason = nullptr;
    int embedded_ok = -1;   // signature valid for the embedded key (-1: not applicable)
    if (!fi.is_signed()) {
      R.signature = "unsigned";
      if (opt.key) problems.push_back("--verify-key was given but the file is not signed");
    } else {
      const bool can = seal_v2 && v.seal.seal_hash_ok;
      embedded_ok = can && splog_sign::check(v.seal.sig, fi.sealer_pk, v.seal.seal_hash) ? 1 : 0;
      if (!seal_v2) { R.signature = "mismatch"; reason = "no seal record to check"; }
      else if (!v.seal.seal_hash_ok) { R.signature = "mismatch"; reason = "the seal hash does not match the seal's contents"; }
      else if (!embedded_ok) { R.signature = "mismatch"; reason = "the signature does not match the seal hash and the sealer's public key"; }
      else if (!opt.key) { R.signature = "not_checked"; reason = "no --verify-key given (the signature is valid for the public key in the file, but that key is self-declared)"; unverified.push_back("signature (no --verify-key given)"); }
      else if (std::memcmp(opt.pk, fi.sealer_pk, 32) != 0) { R.signature = "mismatch"; reason = "the given key is not the sealer key in this file"; }
      else R.signature = "ok";
      if (R.signature == "mismatch") problems.push_back(std::string("signature: ") + reason);
    }
    auto sig_obj = [&]() {
      o.raw("{\"status\":"); o.str(R.signature);
      if (fi.is_signed()) o.raw(",\"algorithm\":\"ed25519\"");
      if (embedded_ok >= 0) o.f(",\"valid_for_embedded_key\":%s", embedded_ok ? "true" : "false");
      if (reason) { o.raw(",\"reason\":"); o.str(reason); }
      o.raw("}");
    };
    o.raw(",\"sealer\":{\"identity\":"); o.str(R.identity);
    if (ident) {
      o.raw(",\"algorithm\":\"ed25519\",\"public_key\":"); o.str(Sha256::hex(fi.sealer_pk));
      o.raw(",\"public_key_fingerprint\":"); o.str(R.key_fp);
      o.f(",\"fingerprint_ok\":%s", fi.fp_ok ? "true" : "false");
      if (opt.key) o.f(",\"matches_verify_key\":%s", std::memcmp(opt.pk, fi.sealer_pk, 32) == 0 ? "true" : "false");
    } else {
      o.raw(",\"public_key_fingerprint\":null");
    }
    o.raw(",\"signature\":"); sig_obj();
    o.raw(",\"note\":\"the identity shows who sealed the file (self-declared key); it does not guarantee that the data are right\"}");
    o.raw(",\"signature\":"); sig_obj();
  }
  // conformance: a conforming file has the hash chain and a sealer identity (format v6). Older files are read and
  // checked in full, but never reported as conforming.
  if (!v6) R.nonconformities.push_back("no hash chain (format v" + std::to_string(fi.version) + ")");
  if (!ident) R.nonconformities.push_back(v6 ? "no sealer identity" : "no sealer identity (format v" + std::to_string(fi.version) + ")");
  // external anchor record
  if (opt.anchor) {
    // the record for this file: the one with the same file SHA-256, else the last one with the same series number,
    // else the last one with the same file name, else a single record unless it names another file of a series
    const VerifyOpt::AnchorRec* rec = nullptr;
    const char* by = nullptr;
    const std::string bn = base_name(path);
    for (const auto& a : opt.anchors) if (fsha_ok && a.file_sha == R.file_sha) { rec = &a; by = "file_sha256"; break; }
    if (!rec && R.has_series) for (const auto& a : opt.anchors) if (a.has_series && a.series_id == R.series_id && a.seq == R.seq) { rec = &a; by = "series_number"; }
    if (!rec) for (const auto& a : opt.anchors) if (!a.file.empty() && a.file == bn) { rec = &a; by = "file"; }
    if (!rec && opt.anchors.size() == 1) {
      const auto& a = opt.anchors[0];
      if (a.file.empty() || !a.has_series || !R.has_series) { rec = &a; by = "only_record"; }
    }
    o.f(",\"anchor\":{\"given\":true,\"records\":%zu,\"record_found\":%s", opt.anchors.size(), rec ? "true" : "false");
    if (!rec) {
      // nothing to compare with is not a mismatch: the file is reported as not checked (partial), never as ok
      o.raw(",\"file_sha256_match\":null,\"seal_sha256_match\":null}");
      unverified.push_back("anchor (no record for this file: its SHA-256, series number and name are not in the records given)");
    } else {
      const bool fm = fsha_ok && rec->file_sha == R.file_sha;
      o.f(",\"matched_by\":\"%s\",\"file_sha256_match\":%s,\"seal_sha256_match\":", by, fm ? "true" : "false");
      if (!fm) problems.push_back("file SHA-256 differs from the anchor record");
      if (rec->seal_sha.empty()) o.raw("null}");
      else {
        const bool sm = !R.seal_sha.empty() && rec->seal_sha == R.seal_sha;
        o.raw(sm ? "true}" : "false}");
        if (!sm) problems.push_back("seal hash differs from the anchor record");
      }
    }
  }
  // time stream and order
  o.f(",\"time_stream\":{\"present\":%s", fi.has_time_records() ? "true" : "false");
  if (fi.has_time_records()) {
    o.f(",\"records\":%" PRIu64 ",\"complete\":%s", v.trec, v.time_ok ? "true" : "false");
    if (!v.time_ok) { o.raw(",\"problem\":"); o.str(v.time_problem); problems.push_back(v.time_problem); }
  }
  o.raw("}");
  if (fi.has_time_records() && points > 0) {
    o.f(",\"order\":{\"outliers\":%" PRIu64 ",\"jumped_ahead\":%" PRIu64 ",\"late\":%" PRIu64 ",\"max_lateness_s\":", v.k, v.k_early, v.k - v.k_early);
    o.num(double(v.max_late) / 1e9);
    o.f(",\"backward_steps\":%" PRIu64 ",\"max_backward_s\":", v.backward); o.num(double(v.max_back) / 1e9);
    o.raw(",\"first_time\":"); o.str(iso_exact(v.tmin, ta)); o.raw(",\"last_time\":"); o.str(iso_exact(v.tmax, ta));
    o.f(",\"witness_ok\":%s", v.witness_ok ? "true" : "false");
    if (!v.witness_ok) { o.f(",\"first_violation\":%" PRId64, v.first_violation); problems.push_back("order witness does not hold"); }
    if (opt.tol_ns >= 0) {
      uint64_t beyond = v.k_early;
      for (int64_t x : v.late) if (x > opt.tol_ns) ++beyond;
      o.raw(",\"tolerance_s\":"); o.num(double(opt.tol_ns) / 1e9);
      o.f(",\"outliers_beyond_tolerance\":%" PRIu64, beyond);
    }
    o.raw(",\"claim\":");
    char cb[256];
    std::snprintf(cb, sizeof cb, "with the %" PRIu64 " listed outliers removed, the stored times never decrease", v.k);
    o.str(cb);
    o.raw(",\"listed\":[");
    for (size_t i = 0; i < v.listed.size(); ++i) {
      const auto& it = v.listed[i];
      if (i) o.raw(",");
      o.f("{\"index\":%" PRIu64 ",\"time\":", it.index); o.str(iso_exact(it.t, ta));
      o.f(",\"kind\":\"%s\"", it.early ? "jumped_ahead" : "late");
      if (!it.early) { o.raw(",\"lateness_s\":"); o.num(double(it.late_ns) / 1e9); }
      o.raw("}");
    }
    o.f("],\"listed_all\":%s}", v.listed.size() == v.k ? "true" : "false");
    if (v.have_kept) {
      R.has_times = true; R.t_first = v.first_kept; R.t_last = v.M; R.period_ns = v.period_ns;
      R.first_iso = iso_exact(v.first_kept, ta); R.last_iso = iso_exact(v.M, ta);
    }
    if (v.ngaps) {   // information, not a problem: the verdict does not depend on it
      auto conv = [&](const VerifyState::Gap& g) { return VerifyRes::Gap{iso_exact(g.from, ta), iso_exact(g.to, ta), g.missing_ns}; };
      R.ngaps = v.ngaps; R.gap_total = v.gap_total; R.gap_max = conv(v.gap_max);
      for (const auto& g : v.gaps) R.gaps.push_back(conv(g));
      o.raw(",\"time_gaps\":{"); put_gap_totals(o, R.ngaps, R.gap_total, R.gap_max.missing_ns); o.raw(",\"listed\":[");
      for (size_t i = 0; i < R.gaps.size(); ++i) { if (i) o.raw(","); o.raw("{"); put_gap(o, R.gaps[i]); o.raw("}"); }
      o.f("],\"listed_all\":%s}", R.gaps.size() == R.ngaps ? "true" : "false");
    }
  }
  std::fclose(src.f);
  o.raw(",\"problems\":"); o.raw(json_list(problems).c_str());
  o.raw(",\"unverified\":"); o.raw(json_list(unverified).c_str());
  o.f(",\"conformance\":{\"conforming\":%s,\"nonconformities\":", R.nonconformities.empty() ? "true" : "false");
  o.raw(json_list(R.nonconformities).c_str()); o.raw("}");
  R.verdict = !problems.empty() ? "failed" : !R.nonconformities.empty() ? "nonconforming" : !unverified.empty() ? "partial" : "ok";
  o.raw(",\"verdict\":"); o.str(R.verdict);
  const bool compared = !opt.expect.empty() || opt.anchor;
  if (R.verdict != "failed") {
    if (!fi.sealed() && !v6) o.raw(",\"note\":\"not sealed: only the CRC checks and (if present) the time stream were verified; CRCs do not protect against deliberate edits\"");
    else if (!fi.sealed()) o.raw(",\"note\":\"not sealed: the hash chain shows that no block was changed, removed or reordered after the file was written, but anyone can rebuild a whole chain; seal the file and keep its SHA-256 elsewhere (splog anchor) to detect a replaced file\"");
    else if (!compared) o.raw(",\"note\":\"the seal shows the file is self-consistent; to detect a rewritten or replaced file, compare file_sha256 with a copy kept elsewhere (--expect or --anchor)\"");
    if (R.verdict == "partial") o.raw(",\"partial_note\":\"nothing failed, but the items under unverified could not be checked; do not report this file as fully verified\"");
    if (R.verdict == "nonconforming") o.raw(",\"nonconforming_note\":\"readable, and the checks above passed, but the file does not meet the splog v6 rules (hash chain and sealer identity); do not report it as conforming\"");
  }
  o.raw("}");
}
static int verdict_rc(const std::string& v) { return v == "ok" ? 0 : v == "partial" ? 4 : v == "nonconforming" ? 5 : 1; }

// "splog anchor" records (one JSON line each). The argument is a file holding them, a folder of such files (every
// *.jsonl directly in it, in name order), or one record itself.
static bool read_anchor(const std::string& arg, VerifyOpt& opt) {
  std::string s = arg;
  if (s.empty() || s[0] != '{') {
    std::vector<std::string> paths, names;
    if (splog_platform::list_files(arg, names)) {
      for (const auto& n : names) if (n.size() > 6 && n.compare(n.size() - 6, 6, ".jsonl") == 0) paths.push_back(splog_platform::path_join(arg, n));
    } else paths.push_back(arg);
    s.clear();
    for (const auto& p : paths) {
      FILE* f = splog_platform::u8fopen(p, "rb");
      if (!f) return false;
      char buf[65536];
      size_t n;
      while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
      std::fclose(f);
      s += '\n';   // a last line without a line break must not run into the next file
    }
  }
  // raw JSON string value of key k in line l (handles \" and \\), or "" when absent / not a string
  auto str_field = [](const std::string& l, const char* k) -> std::string {
    const std::string key = std::string("\"") + k + "\"";
    size_t p = l.find(key);
    if (p == std::string::npos) return "";
    p = l.find(':', p + key.size());
    if (p == std::string::npos) return "";
    ++p;
    while (p < l.size() && (l[p] == ' ' || l[p] == '\t')) ++p;
    if (p >= l.size() || l[p] != '"') return "";
    std::string v;
    for (++p; p < l.size() && l[p] != '"'; ++p) {
      if (l[p] == '\\' && p + 1 < l.size()) ++p;
      v += l[p];
    }
    return v;
  };
  auto hex64 = [](const std::string& x) { if (x.size() != 64) return false; for (char c : x) if (!std::isxdigit(static_cast<unsigned char>(c))) return false; return true; };
  // one record per line (a file made with "splog anchor ... >> anchors.jsonl"); blank and other lines are skipped
  size_t b = 0;
  while (b < s.size()) {
    size_t e = s.find('\n', b);
    if (e == std::string::npos) e = s.size();
    const std::string l = s.substr(b, e - b);
    b = e + 1;
    VerifyOpt::AnchorRec r;
    r.file_sha = lower_hex(str_field(l, "file_sha256"));
    if (!hex64(r.file_sha)) continue;
    r.seal_sha = lower_hex(str_field(l, "seal_sha256"));
    if (!r.seal_sha.empty() && !hex64(r.seal_sha)) return false;
    r.file = str_field(l, "file");
    r.series_id = str_field(l, "series_id");
    const size_t q = l.find("\"series_number\":");
    if (!r.series_id.empty() && q != std::string::npos) {
      const char* c = l.c_str() + q + 16;
      while (*c == ' ') ++c;
      if (std::isdigit(static_cast<unsigned char>(*c))) { r.has_series = true; r.seq = std::strtoull(c, nullptr, 10); }
    }
    opt.anchors.push_back(r);
  }
  if (opt.anchors.empty()) return false;
  opt.anchor = true;
  return true;
}

static bool is_splog_file(const std::string& path) {
  FILE* f = splog_platform::u8fopen(path, "rb");
  if (!f) return false;
  uint8_t m[4] = {};
  const bool ok = std::fread(m, 1, 4, f) == 4 && get_u32(m) == kMagic;
  std::fclose(f);
  return ok;
}

// verify --dir: every splog file directly in a folder; series numbers grouped by series ID
static int verify_dir(const std::string& dir, const VerifyOpt& opt, StreamDecoder& sd, Out& o) {
  std::vector<std::string> names;
  if (!splog_platform::list_files(dir, names)) { std::fprintf(stderr, TR("cannot read the folder %s\n", "フォルダ %s を読めません\n"), dir.c_str()); return 2; }
  struct FileTimes { bool has = false; int64_t first = 0, last = 0, period_ns = 0; std::string first_iso, last_iso; uint64_t ngaps = 0; int64_t gap_total = 0, gap_longest = 0; std::vector<VerifyRes::Gap> gaps; };
  struct Ser { std::vector<std::pair<uint64_t, std::string>> nums; std::vector<std::string> fps; std::unordered_map<std::string, FileTimes> times; };
  std::vector<std::string> ids;
  std::unordered_map<std::string, Ser> ser;
  std::vector<std::string> problems, unverified, nonconf;
  uint64_t skipped = 0, unnumbered = 0, nfiles = 0;
  o.raw("{\"schema_version\":1,\"command\":\"verify\",\"dir\":"); o.str(dir); o.raw(",\"files\":[");
  for (const std::string& n : names) {
    const std::string path = splog_platform::path_join(dir, n);
    if ((n.size() > 4 && n.compare(n.size() - 4, 4, ".tmp") == 0) || !is_splog_file(path)) { ++skipped; continue; }
    Out tmp; VerifyRes R;
    verify_one(path, opt, sd, tmp, R);
    if (nfiles++) o.raw(",");
    o.raw("{\"file\":"); o.str(n);
    o.f(",\"format_version\":%d,\"status\":", R.version); o.str(R.status);
    o.raw(",\"chain\":"); o.str(R.chain);
    o.f(",\"sealed\":%s,\"signature\":", R.sealed ? "true" : "false"); o.str(R.signature);
    o.raw(",\"sealer_identity\":"); o.str(R.identity);
    if (!R.key_fp.empty()) { o.raw(",\"sealer_fingerprint\":"); o.str(R.key_fp); }
    if (R.has_series) { o.raw(",\"series_id\":"); o.str(R.series_id); o.f(",\"series_number\":%" PRIu64, R.seq); }
    if (!R.file_sha.empty()) { o.raw(",\"file_sha256\":"); o.str(R.file_sha); }
    o.raw(",\"verdict\":"); o.str(R.verdict);
    o.raw(",\"problems\":"); o.raw(json_list(R.problems).c_str());
    o.raw("}");
    if (R.verdict == "failed") problems.push_back(n + ": " + (R.problems.empty() ? std::string("failed") : R.problems[0]));
    if (R.verdict == "partial") for (const auto& u : R.unverified) unverified.push_back(n + ": " + u);
    if (R.verdict == "nonconforming") nonconf.push_back(n + ": " + R.nonconformities[0]);
    if (R.has_series) {
      if (!ser.count(R.series_id)) ids.push_back(R.series_id);
      Ser& s = ser[R.series_id];
      s.nums.push_back({R.seq, n});
      s.times[n] = FileTimes{R.has_times, R.t_first, R.t_last, R.period_ns, R.first_iso, R.last_iso, R.ngaps, R.gap_total, R.gap_max.missing_ns, R.gaps};
      if (!R.key_fp.empty() && std::find(s.fps.begin(), s.fps.end(), R.key_fp) == s.fps.end()) s.fps.push_back(R.key_fp);
    } else ++unnumbered;
  }
  o.f("],\"splog_files\":%" PRIu64 ",\"other_files_skipped\":%" PRIu64 ",\"files_without_series\":%" PRIu64 ",\"series\":[", nfiles, skipped, unnumbered);
  std::sort(ids.begin(), ids.end());
  for (size_t si = 0; si < ids.size(); ++si) {
    Ser& s = ser[ids[si]];
    std::sort(s.nums.begin(), s.nums.end());
    const uint64_t last = s.nums.back().first;
    std::vector<uint64_t> missing, dup;
    uint64_t nmiss = 0, expect = 1;
    for (size_t i = 0; i < s.nums.size(); ++i) {
      const uint64_t q = s.nums[i].first;
      if (i && q == s.nums[i - 1].first) { if (dup.empty() || dup.back() != q) dup.push_back(q); continue; }
      for (; expect < q; ++expect) { ++nmiss; if (missing.size() < 1000) missing.push_back(expect); }
      expect = q + 1;
    }
    if (si) o.raw(",");
    o.raw("{\"id\":"); o.str(ids[si]);
    o.f(",\"files\":%zu,\"first\":%" PRIu64 ",\"last\":%" PRIu64 ",\"missing_count\":%" PRIu64 ",\"missing\":[", s.nums.size(), s.nums.front().first, last, nmiss);
    for (size_t i = 0; i < missing.size(); ++i) o.f(i ? ",%" PRIu64 : "%" PRIu64, missing[i]);
    o.f("],\"missing_listed_all\":%s,\"duplicates\":[", missing.size() == nmiss ? "true" : "false");
    for (size_t i = 0; i < dup.size(); ++i) o.f(i ? ",%" PRIu64 : "%" PRIu64, dup[i]);
    o.raw("],\"sealer_fingerprints\":"); o.raw(json_list(s.fps).c_str());
    // times without points, inside the files and between one file and the next (a device that is switched off writes
    // nothing: no missing values, no missing number). Information: the verdict does not depend on it.
    {
      Out list;
      uint64_t cnt = 0, listed = 0; int64_t total = 0, longest = 0;
      auto put = [&](const VerifyRes::Gap& g, const std::string& after, const std::string& before) {
        if (listed >= opt.max_list) return;
        if (listed++) list.raw(",");
        list.raw("{"); put_gap(list, g);
        list.raw(",\"last_file_before\":"); list.str(after); list.raw(",\"first_file_after\":"); list.str(before); list.raw("}");
      };
      const FileTimes* prev = nullptr; const std::string* prev_name = nullptr;
      for (size_t i = 0; i < s.nums.size(); ++i) {
        if (i && s.nums[i].first == s.nums[i - 1].first) continue;   // a repeated number is reported above
        const std::string& name = s.nums[i].second;
        const FileTimes& ft = s.times[name];
        if (prev && ft.has) {
          if (const int64_t miss = time_gap_ns(prev->last, ft.first, std::max(prev->period_ns, ft.period_ns))) {
            ++cnt; total = sat_add(total, miss); longest = std::max(longest, miss);
            put(VerifyRes::Gap{prev->last_iso, ft.first_iso, miss}, *prev_name, name);
          }
        }
        cnt += ft.ngaps; total = sat_add(total, ft.gap_total); longest = std::max(longest, ft.gap_longest);
        for (const auto& g : ft.gaps) put(g, name, name);
        if (ft.has) { prev = &ft; prev_name = &name; }
      }
      if (prev) {
        o.raw(",\"time_gaps\":{"); put_gap_totals(o, cnt, total, longest);
        o.raw(",\"listed\":["); o.raw(list.s.c_str());
        o.f("],\"listed_all\":%s}", listed == cnt ? "true" : "false");
      }
    }
    o.raw("}");
    char b[256];
    if (nmiss) { std::snprintf(b, sizeof b, "series %s: %" PRIu64 " missing number(s) between 1 and %" PRIu64, ids[si].c_str(), nmiss, last); problems.push_back(b); }
    for (uint64_t d : dup) { std::snprintf(b, sizeof b, "series %s: number %" PRIu64 " is used by more than one file", ids[si].c_str(), d); problems.push_back(b); }
    if (s.fps.size() > 1) { std::snprintf(b, sizeof b, "series %s: files are sealed with %zu different keys", ids[si].c_str(), s.fps.size()); problems.push_back(b); }
  }
  o.raw("],\"problems\":"); o.raw(json_list(problems).c_str());
  o.raw(",\"unverified\":"); o.raw(json_list(unverified).c_str());
  o.raw(",\"nonconforming\":"); o.raw(json_list(nonconf).c_str());
  const std::string verdict = !problems.empty() || !nfiles ? "failed" : !nonconf.empty() ? "nonconforming" : !unverified.empty() ? "partial" : "ok";
  if (nfiles == 0) { o.raw(",\"note_empty\":\"no splog files in this folder\""); }
  o.raw(",\"verdict\":"); o.str(verdict);
  o.raw(",\"note\":\"a missing number after the last one (the newest file removed) cannot be seen from the files alone; compare last with the sealer's state file or with an anchor record\"}");
  return verdict_rc(verdict);
}

// splog anchor FILE: one JSON line to keep outside (timestamp authority, repository, lab notebook)
static int anchor_cmd(const std::string& path, const VerifyOpt& opt, StreamDecoder& sd, Out& o) {
  Out tmp; VerifyRes R;
  verify_one(path, opt, sd, tmp, R);
  if (R.verdict == "failed") {
    std::fprintf(stderr, TR("%s does not verify; no anchor record was made (%s)\n", "%s は検証に通りません。固定用レコードは作りませんでした（%s）\n"),
                 path.c_str(), R.problems.empty() ? "?" : R.problems[0].c_str());
    std::fwrite(tmp.s.data(), 1, tmp.s.size(), stderr); std::fputc('\n', stderr);
    return 1;
  }
  o.raw("{\"splog_anchor\":1,\"file\":"); o.str(base_name(path));
  o.f(",\"bytes\":%" PRIu64 ",\"file_sha256\":", R.bytes); o.str(R.file_sha);
  o.f(",\"format_version\":%d,\"points\":%" PRIu64, R.version, R.points);
  o.raw(",\"seal_sha256\":"); if (R.seal_sha.empty()) o.raw("null"); else o.str(R.seal_sha);
  o.raw(",\"chain_head\":"); if (R.chain_head.empty()) o.raw("null"); else o.str(R.chain_head);
  o.raw(",\"series_id\":"); if (R.has_series) o.str(R.series_id); else o.raw("null");
  o.raw(",\"series_number\":"); if (R.has_series) o.f("%" PRIu64, R.seq); else o.raw("null");
  o.raw(",\"sealer_fingerprint\":"); if (R.key_fp.empty()) o.raw("null"); else o.str(R.key_fp);
  o.f(",\"conforming\":%s}", R.nonconformities.empty() ? "true" : "false");
  return 0;
}

// ------------------------------------------------------------------ main
static void usage() {
  std::fprintf(stderr,
               "usage:\n"
               "  splog-cli summary <file> [--top-events N] [--top-blocks N] [--max-steps N] [--max-notable N] [--all-blocks] [--all-events] [--merge-gap n] [--no-verify-a] [--timing] [--baseline normal.splog] [--plateaus] [--drift]\n"
               "  splog-cli compare <a> <b> [--strict] [--merge-gap n] [--no-verify-a] [--timing]\n"
               "  splog-cli zoom <file> (--start i --count n | --center i --window w) [--json|--csv] [--timing]\n"
               "  splog-cli decode <file> [--start i --count n] [--format csv|raw|raw-src] [--out path]\n"
               "  splog-cli verify <file> [--expect SHA256] [--anchor RECORD] [--verify-key KEY.pub] [--tolerance 500ms] [--list N]\n"
               "  splog-cli verify --dir <folder> [--anchor RECORD] [--verify-key KEY.pub]   (every splog file; missing / repeated series numbers, time gaps)\n"
               "  splog-cli anchor <file> [--verify-key KEY.pub]           (one JSON line to keep outside: file SHA-256 + seal hash)\n"
               "%s", TR("exit: 0 ok, 1 file truncated/corrupt or verify failed (output still written), 2 usage/IO error, 3 compare --strict config mismatch,\n"
                        "      4 verify partial (nothing failed, but something could not be checked, e.g. a signature without --verify-key)\n",
                       "終了コード: 0 成功、1 ファイルが切れている・壊れている、または verify 不合格（出力は書く）、2 使い方・入出力の誤り、3 compare --strict で設定が違う、\n"
                       "            4 verify が一部未検証（失敗はないが確かめられない項目がある。例: --verify-key なしの署名）\n"));
}

#ifdef SPLOG_EMBED
int splog_cli_main(int argc, char** argv) {   // summary / compare / zoom / decode of the single tool splog
#else
int main(int argc0, char** argv0) {
  splog_platform::Args ua; splog_platform::utf8_args(argc0, argv0, ua);   // Windows: arguments as UTF-8
  splog_platform::set_console_utf8();
  int argc = ua.argc; char** argv = ua.argv;
#endif
  // Make stdout binary. In text mode Windows turns line breaks into CRLF and the output would differ from
  // other OSes (decode csv, zoom --csv, JSON). It also keeps raw output intact
  splog_platform::set_binary_stdout();
  if (argc < 3 && !(argc == 2 && std::string(argv[1]) == "verify")) { usage(); return 2; }
  std::string cmd = argv[1];
  std::vector<std::string> pos;
  Opt opt;
  bool csv = false, has_start = false, has_center = false;
  std::string dfmt = "csv", outp, expect, anchor_arg, key_path, dir;
  int64_t tol_ns = -1;
  size_t max_list = 20;
  uint64_t start = 0, count = 0, center = 0, window = 0;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> uint64_t {
      if (i + 1 >= argc) { usage(); std::exit(2); }
      char* e; unsigned long long v = std::strtoull(argv[++i], &e, 10);
      if (*e) { std::fprintf(stderr, TR("bad number: %s\n", "数値として読めません: %s\n"), argv[i]); std::exit(2); }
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
    else if (a == "--plateaus") opt.plateaus = true;
    else if (a == "--drift") opt.drift = true;
    else if (a == "--baseline") { if (i + 1 >= argc) { usage(); return 2; } opt.baseline = argv[++i]; }
    else if (a == "--timing") opt.timing = true;
    else if (a == "--start") { start = next(); has_start = true; }
    else if (a == "--count") count = next();
    else if (a == "--center") { center = next(); has_center = true; }
    else if (a == "--window") window = next();
    else if (a == "--csv") csv = true;
    else if (a == "--json") csv = false;
    else if (a == "--format") { if (i + 1 >= argc) { usage(); return 2; } dfmt = argv[++i]; }
    else if (a == "--out") { if (i + 1 >= argc) { usage(); return 2; } outp = argv[++i]; }
    else if (a == "--expect") { if (i + 1 >= argc) { usage(); return 2; } expect = argv[++i]; }
    else if (a == "--anchor") { if (i + 1 >= argc) { usage(); return 2; } anchor_arg = argv[++i]; }
    else if (a == "--verify-key") { if (i + 1 >= argc) { usage(); return 2; } key_path = argv[++i]; }
    else if (a == "--dir") { if (i + 1 >= argc) { usage(); return 2; } dir = argv[++i]; }
    else if (a == "--list") max_list = next();
    else if (a == "--tolerance") {
      if (i + 1 >= argc) { usage(); return 2; }
      double sec;
      if (!splog_io::parse_period(argv[++i], sec) && std::string(argv[i]) != "0") { std::fprintf(stderr, TR("cannot read --tolerance: %s (e.g. 500ms, 2s)\n", "--tolerance を読めません: %s（例: 500ms, 2s）\n"), argv[i]); return 2; }
      tol_ns = std::string(argv[i]) == "0" ? 0 : static_cast<int64_t>(std::llround(sec * 1e9));
    }
    else if (a.size() > 1 && a[0] == '-' && a[1] == '-') { std::fprintf(stderr, TR("unknown option %s\n", "知らないオプションです: %s\n"), a.c_str()); usage(); return 2; }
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
    if (!analyze(pos[0], opt, a, sd, 0)) { std::fprintf(stderr, TR("cannot open %s\n", "開けません: %s\n"), pos[0].c_str()); return 2; }
    if (!opt.baseline.empty() && a.opened) baseline_compare(a, opt.baseline, sd);
    summary_json(o, a, opt);
    rc = a.opened && a.st == Status::Ok ? 0 : 1;
  } else if (cmd == "compare" && pos.size() == 2) {
    Analysis A, B;
    if (!analyze(pos[0], opt, A, sd, 0) || !analyze(pos[1], opt, B, sd, 1)) { std::fprintf(stderr, "%s", TR("cannot open\n", "開けません\n")); return 2; }
    rc = compare_json(o, A, B, opt);
    if (rc == 0 && (A.st != Status::Ok || B.st != Status::Ok)) rc = 1;
  } else if (cmd == "zoom" && pos.size() == 1) {
    if (has_center) { start = center >= window ? center - window : 0; count = center + window + 1 - start; }   // [c-w, c+w+1)
    else if (!has_start) { usage(); return 2; }
    if (count == 0 || count > (uint64_t(1) << 26)) { std::fprintf(stderr, "%s", TR("count must be 1..67108864\n", "count は 1〜67108864 です\n")); return 2; }
    double ms = 0;
    rc = zoom(pos[0], start, count, csv, sd, o, ms);
  } else if ((cmd == "verify" && (pos.size() == 1) != !dir.empty()) || (cmd == "anchor" && pos.size() == 1)) {
    VerifyOpt vo;
    vo.tol_ns = tol_ns; vo.max_list = max_list;
    if (!expect.empty()) {
      vo.expect = lower_hex(expect);
      bool okx = vo.expect.size() == 64;
      for (char c : vo.expect) okx = okx && std::isxdigit(static_cast<unsigned char>(c));
      if (!okx) { std::fprintf(stderr, "%s", TR("--expect must be a SHA-256 in hex (64 characters)\n", "--expect は 16 進 64 文字の SHA-256 です\n")); return 2; }
    }
    if (!anchor_arg.empty() && !read_anchor(anchor_arg, vo)) {
      std::fprintf(stderr, TR("cannot read the anchor record %s (needs \"file_sha256\")\n", "固定用レコード %s を読めません（\"file_sha256\" が必要です）\n"), anchor_arg.c_str());
      return 2;
    }
    if (!key_path.empty()) {
      std::string err;
      if (!splog_sign::read_key_file(key_path, splog_sign::kPublicTag, vo.pk, err)) {
        std::fprintf(stderr, TR("cannot use the public key %s: %s\n", "公開鍵 %s を使えません: %s\n"), key_path.c_str(), err.c_str());
        return 2;
      }
      vo.key = true;
      splog_sign::fingerprint(vo.pk, vo.fp);
    }
    if (cmd == "anchor") rc = anchor_cmd(pos[0], vo, sd, o);
    else if (!dir.empty()) rc = verify_dir(dir, vo, sd, o);
    else { VerifyRes R; verify_one(pos[0], vo, sd, o, R); rc = R.opened || R.status != "io_error" ? verdict_rc(R.verdict) : 2; }
    if (cmd == "anchor" && rc != 0) return rc;
  } else if (cmd == "decode" && pos.size() == 1) {
    if (dfmt != "csv" && dfmt != "raw" && dfmt != "raw-src") { usage(); return 2; }
    if (has_start && count == 0) { std::fprintf(stderr, "%s", TR("--count must be >= 1\n", "--count は 1 以上です\n")); return 2; }
    return decode_cmd(pos[0], start, count, has_start, dfmt, outp, sd);
  } else { usage(); return 2; }
  double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  if (!csv) o.raw("\n");
  std::fwrite(o.s.data(), 1, o.s.size(), stdout);
  if (opt.timing) std::fprintf(stderr, "elapsed_ms=%.3f output_bytes=%zu\n", ms, o.s.size());
  return rc;
}
