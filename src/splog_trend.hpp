// splog_trend.hpp - trend segments for the summary: where the mainline rose or fell consistently, ignoring spikes.
// (日本語) 要約の「傾向の区間」。外れを除いた本線が一貫して上昇・下降した区間を、スパイクを無視して切り出す。
// 仕様の正本は Python の compress_log/trend/trend.py の segments_M（出力はこれと一致させる）。
//
// Method (no tuning per file):
//  1. Medians of the mainline (stream A, finite) per window of W points (W as sustained_level). Windows with fewer than
//     W/2 such points are skipped; a skipped window breaks the series into runs.
//  2. ZigZag over the window medians with reversal h = max(0.2 x visible spread, 10 x expected noise of a window median).
//     visible spread = max(P98-P2 of the window medians, P98-P2 of the mainline points). If the medians spread less than
//     10 x their expected noise there is no trend.
//  3. Periodic check: the autocorrelation of the differences of the medians has a peak > 0.3 after a dip < -0.3 and at
//     least 6 periods fit -> report it as an oscillation and remove it with a moving average of one period.
//  4. In each leg, the core that moved consistently: grown from every seed, skipping up to 3 windows that make no new
//     extreme (the "ignore a few outliers and keep scanning" idea of the four-way sort), stopping at a reversal of 1/3
//     of the leg. The largest core is kept, and the rest of the leg is searched again.
//  5. Each core is pinned to points: where a running median crosses 5% and 95% of the core's change.
//  6. The largest 12 by change are kept (the rest are counted as omitted).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <set>
#include <tuple>
#include <vector>

namespace splog_trend {

struct Win { uint64_t s, e; double med; };
struct Seg { bool up = false, abrupt = false; uint64_t s = 0, e = 0; double change = 0; };
struct Osc { bool ok = false; long cycles = 0; double period_pts = 0, amp = 0; uint64_t s = 0, e = 0; };
struct Result {
  bool computed = false, no_trend = false;
  uint64_t W = 0; double h = 0, sigma_m = 0, range = 0;
  size_t omitted = 0;
  Osc osc;
  std::vector<Seg> segs;   // trend segments only (flat parts are not listed), sorted by start
};
// fetch(s, e, out): values of points [s, e) as double, NaN where not a finite mainline point (B, missing, unreadable)
using Fetch = std::function<void(uint64_t, uint64_t, std::vector<double>&)>;

constexpr double kFrac = 0.2, kFloorZ = 10.0, kTolF = 0.10, kProg = 0.02, kPerThr = 0.3;
constexpr int kSkips = 3, kMaxDepth = 6;
constexpr size_t kMaxLegs = 12;

inline double median_inplace(std::vector<double>& v) {   // reorders v; NaN for empty
  if (v.empty()) return NAN;
  const size_t n = v.size();
  std::nth_element(v.begin(), v.begin() + n / 2, v.end());
  const double hi = v[n / 2];
  if (n & 1) return hi;
  return 0.5 * (*std::max_element(v.begin(), v.begin() + n / 2) + hi);
}
inline double median_of(std::vector<double> v) { return median_inplace(v); }
// numpy.percentile (linear) of sorted values
inline double percentile_sorted(const std::vector<double>& v, double q) {
  if (v.empty()) return NAN;
  const double pos = q / 100.0 * double(v.size() - 1);
  const size_t lo = static_cast<size_t>(std::floor(pos));
  const size_t hi = std::min(lo + 1, v.size() - 1);
  const double t = pos - double(lo), a = v[lo], b = v[hi];
  const double d = b - a;
  return t >= 0.5 ? b - d * (1.0 - t) : a + d * t;   // numpy's _lerp
}
inline double pct_select(std::vector<double>& v, double q) {   // numpy.percentile (linear) with selection; reorders v
  const double pos = q / 100.0 * double(v.size() - 1);
  const size_t lo = static_cast<size_t>(std::floor(pos)), hi = std::min(lo + 1, v.size() - 1);
  std::nth_element(v.begin(), v.begin() + lo, v.end());
  const double a = v[lo];
  const double b = hi == lo ? a : *std::min_element(v.begin() + lo + 1, v.end());
  const double t = pos - double(lo), d = b - a;
  return t >= 0.5 ? b - d * (1.0 - t) : a + d * t;
}
inline double spread98(std::vector<double> v) {   // P98 - P2
  if (v.empty()) return NAN;
  const double p98 = pct_select(v, 98);
  return p98 - pct_select(v, 2);
}
// robust sigma from second differences: 1.4826 x MAD(d2) / sqrt(6). 0 for fewer than 5 values
inline double robust_sigma_d2(const std::vector<double>& m) {
  if (m.size() < 5) return 0.0;
  std::vector<double> d2(m.size() - 2);
  for (size_t i = 0; i + 2 < m.size(); ++i) d2[i] = m[i + 2] - 2 * m[i + 1] + m[i];
  const double md = median_inplace(d2);
  for (auto& x : d2) x = std::fabs(x - md);
  return 1.4826 * median_inplace(d2) / std::sqrt(6.0);
}

inline std::vector<size_t> zigzag(const double* v, size_t n, double h) {
  if (n < 2) return n ? std::vector<size_t>{0, n - 1} : std::vector<size_t>{};
  size_t hi = 0, lo = 0, ext = 0, i = 1; int d = 0;
  while (i < n && d == 0) {
    if (v[i] > v[hi]) hi = i;
    if (v[i] < v[lo]) lo = i;
    if (v[hi] - v[lo] >= h) {
      if (lo < hi) { d = 1; ext = hi; } else { d = -1; ext = lo; }
    }
    ++i;
  }
  if (d == 0) return {0, n - 1};
  std::vector<size_t> piv{0};
  if ((d == 1 && lo != 0) || (d == -1 && hi != 0)) piv.push_back(d == 1 ? lo : hi);
  for (; i < n; ++i) {
    if (d == 1) {
      if (v[i] > v[ext]) ext = i;
      else if (v[ext] - v[i] >= h) { piv.push_back(ext); d = -1; ext = i; }
    } else {
      if (v[i] < v[ext]) ext = i;
      else if (v[i] - v[ext] >= h) { piv.push_back(ext); d = 1; ext = i; }
    }
  }
  piv.push_back(ext);
  if (piv.back() != n - 1) piv.push_back(n - 1);
  std::vector<size_t> out;
  for (size_t p : piv) if (out.empty() || out.back() != p) out.push_back(p);
  return out;
}

struct Leg { size_t a, b; int dir; };   // dir: +1 up, -1 down, 0 flat

inline std::vector<Leg> legs_at(const std::vector<double>& m, const std::vector<std::pair<size_t, size_t>>& runs, double h) {
  std::vector<Leg> out;
  for (auto& r : runs) {
    const size_t a = r.first, b = r.second;
    if (b - a < 2) continue;
    auto piv = zigzag(m.data() + a, b - a, h);
    if (piv.size() < 2) continue;
    for (size_t k = 0; k + 1 < piv.size(); ++k) {
      const double dv = m[a + piv[k + 1]] - m[a + piv[k]];
      out.push_back({a + piv[k], a + piv[k + 1], std::fabs(dv) >= h ? (dv > 0 ? 1 : -1) : 0});
    }
  }
  return out;
}

// period in windows (parabolic interpolation), or 0 if not periodic
inline double periodic(const std::vector<double>& m, const std::vector<std::pair<size_t, size_t>>& runs) {
  std::vector<double> d;
  for (auto& r : runs) if (r.second - r.first > 2) for (size_t i = r.first + 1; i < r.second; ++i) d.push_back(m[i] - m[i - 1]);
  if (d.size() < 16) return 0;
  double mean = 0; for (double x : d) mean += x; mean /= double(d.size());
  for (auto& x : d) x -= mean;
  double v = 0; for (double x : d) v += x * x;
  if (v == 0) return 0;
  const size_t L = d.size() / 3;
  std::vector<double> ac(L);
  for (size_t k = 1; k <= L; ++k) { double s = 0; for (size_t i = 0; i + k < d.size(); ++i) s += d[i] * d[i + k]; ac[k - 1] = s / v; }
  double mn = L ? ac[0] : 0;
  for (size_t k = 1; k + 1 < ac.size(); ++k) {
    mn = std::min(mn, ac[k - 1]);   // min of ac[0..k-1]
    if (ac[k] > kPerThr && ac[k] >= ac[k - 1] && ac[k] >= ac[k + 1] && mn < -kPerThr && d.size() >= 6 * (k + 1)) {
      const double y0 = ac[k - 1], y1 = ac[k], y2 = ac[k + 1], den = y0 - 2 * y1 + y2;
      const double off = den != 0 ? 0.5 * (y0 - y2) / den : 0.0;
      return double(k + 1) + off;
    }
  }
  return 0;
}

inline std::vector<double> period_smooth(const std::vector<double>& m, const std::vector<std::pair<size_t, size_t>>& runs, double per) {
  std::vector<double> out = m;
  for (auto& r : runs) {
    const size_t a = r.first, n = r.second - r.first;
    if (double(n) < per) continue;
    std::vector<double> cs(n + 1, 0.0);
    for (size_t i = 0; i < n; ++i) cs[i + 1] = cs[i] + m[a + i];
    auto S = [&](double t) {
      t = std::min(std::max(t, 0.0), double(n));
      const size_t i = static_cast<size_t>(t);
      return cs[i] + (i < n ? m[a + i] * (t - double(i)) : 0.0);
    };
    const double half = per / 2;
    for (size_t i = 0; i < n; ++i) {
      double lo = double(i) + 0.5 - half, hi = double(i) + 0.5 + half;
      if (lo < 0) { lo = 0; hi = per; }
      if (hi > double(n)) { lo = double(n) - per; hi = double(n); }
      out[a + i] = (S(hi) - S(lo)) / (hi - lo);
    }
  }
  return out;
}

inline std::pair<size_t, size_t> core_from(const std::vector<double>& m, size_t a, size_t b, size_t c, int s, double sig) {
  auto y = [&](size_t i) { return m[i] * s; };
  const double big = std::fabs(y(b) - y(a)) / 3;
  double yl = y(c - 1); size_t li = c - 1, j = c - 1; int st = 0;
  while (j > a) {
    --j;
    if (y(j) < yl - sig) { yl = y(j); li = j; st = 0; }
    else if (y(j) > yl + big) break;
    else ++st;
    if (st > kSkips) break;
  }
  double yh = y(c); size_t hi = c; st = 0; j = c;
  while (j < b) {
    ++j;
    if (y(j) > yh + sig) { yh = y(j); hi = j; st = 0; }
    else if (y(j) < yh - big) break;
    else ++st;
    if (st > kSkips) break;
  }
  return {li, hi};
}

inline void best_cores(const std::vector<double>& m, size_t a, size_t b, int s, double sig, double h, int depth,
                       std::vector<std::pair<size_t, size_t>>& out) {
  if (b <= a || depth > kMaxDepth) return;
  const double sg = std::max(sig, kProg * std::fabs(m[b] - m[a]));
  bool have = false; size_t bca = 0, bcb = 0; double bd = 0;
  for (size_t c = a + 1; c <= b; ++c) {
    if (s * (m[c] - m[c - 1]) <= 0) continue;
    auto cc = core_from(m, a, b, c, s, sg);
    const double d = s * (m[cc.second] - m[cc.first]);
    if (!have || d > bd) { have = true; bca = cc.first; bcb = cc.second; bd = d; }
  }
  if (!have || bd < h) return;
  best_cores(m, a, bca, s, sig, h, depth + 1, out);
  out.push_back({bca, bcb});
  best_cores(m, bcb, b, s, sig, h, depth + 1, out);
}

// running median over [i - k/2, i + k/2] clipped to the array, NaN skipped (NaN if the window has none)
inline std::vector<double> running_median(const std::vector<double>& x, size_t k) {
  const size_t n = x.size(), hw = k / 2;
  std::vector<double> out(n, NAN);
  std::multiset<double> lo, hi;   // lo: lower half (max = *rbegin), hi: upper half
  auto rebalance = [&]() {
    while (lo.size() > hi.size() + 1) { auto it = std::prev(lo.end()); hi.insert(*it); lo.erase(it); }
    while (hi.size() > lo.size()) { auto it = hi.begin(); lo.insert(*it); hi.erase(it); }
  };
  auto add = [&](double v) {
    if (std::isnan(v)) return;
    if (lo.empty() || v <= *lo.rbegin()) lo.insert(v); else hi.insert(v);
    rebalance();
  };
  auto del = [&](double v) {
    if (std::isnan(v)) return;
    if (!lo.empty() && v <= *lo.rbegin()) lo.erase(lo.find(v));   // all of hi is >= max(lo), so a smaller v is in lo
    else hi.erase(hi.find(v));
    rebalance();
  };
  size_t r = 0;   // next index to add
  for (size_t i = 0; i < n; ++i) {
    const size_t want = std::min(n, i + hw + 1);
    while (r < want) add(x[r++]);
    if (i > hw) del(x[i - hw - 1]);
    const size_t c = lo.size() + hi.size();
    if (!c) continue;
    out[i] = (c & 1) ? *lo.rbegin() : 0.5 * (*lo.rbegin() + *hi.begin());
  }
  return out;
}

// wins: the usable windows in order; sig_pt: point noise; r_pt: P98-P2 of the mainline points; n: total points
inline Result segments(const std::vector<Win>& wins, uint64_t W, double sig_pt, double r_pt, uint64_t n, const Fetch& fetch) {
  Result res; res.W = W;
  if (wins.size() < 8) return res;
  res.computed = true;
  std::vector<double> m(wins.size());
  for (size_t i = 0; i < wins.size(); ++i) m[i] = wins[i].med;
  std::vector<std::pair<size_t, size_t>> runs;
  size_t s0 = 0;
  for (size_t i = 1; i <= wins.size(); ++i)
    if (i == wins.size() || wins[i].s != wins[i - 1].e) { runs.push_back({s0, i}); s0 = i; }
  const double sig = sig_pt * 1.2533 / std::sqrt(double(W));
  const double Rm = spread98(m);
  const double R = std::max(Rm, r_pt);
  res.sigma_m = sig; res.range = R;
  if (Rm == 0 || Rm < kFloorZ * sig) { res.no_trend = true; return res; }
  double h = std::max(kFrac * R, kFloorZ * sig);
  auto legs = legs_at(m, runs, h);
  std::vector<Leg> mv;
  for (auto& L : legs) if (L.dir) mv.push_back(L);
  if (mv.size() >= 4) {
    const double per = periodic(m, runs);
    if (per > 0) {
      std::vector<double> amps;
      for (auto& L : mv) amps.push_back(std::fabs(m[L.b] - m[L.a]));
      res.osc.ok = true;
      res.osc.s = wins[mv.front().a].s; res.osc.e = wins[mv.back().b].e;
      res.osc.period_pts = per * double(W);
      res.osc.cycles = std::lround(double(res.osc.e - res.osc.s) / (per * double(W)));
      res.osc.amp = median_of(amps);
      m = period_smooth(m, runs, per);
      legs = legs_at(m, runs, h);
    }
  }
  res.h = h;
  struct Core { double ch; size_t ca, cb; int dir; };
  std::vector<Core> cores;
  for (auto& L : legs) {
    if (!L.dir) continue;
    std::vector<std::pair<size_t, size_t>> cc;
    best_cores(m, L.a, L.b, L.dir, sig, h, 0, cc);
    for (auto& c : cc) cores.push_back({std::fabs(m[c.second] - m[c.first]), c.first, c.second, L.dir});
  }
  res.omitted = cores.size() > kMaxLegs ? cores.size() - kMaxLegs : 0;
  // largest first (ties as Python's tuple order: change, ca, cb, direction "up" > "down", all descending)
  std::sort(cores.begin(), cores.end(), [](const Core& x, const Core& y) {
    return std::make_tuple(x.ch, x.ca, x.cb, x.dir) > std::make_tuple(y.ch, y.ca, y.cb, y.dir);
  });
  if (cores.size() > kMaxLegs) cores.resize(kMaxLegs);
  std::stable_sort(cores.begin(), cores.end(), [](const Core& x, const Core& y) { return x.ca < y.ca; });
  // pin each core to points
  const size_t k = std::max<size_t>(3, W / 4) | 1;
  std::vector<double> seg;
  std::vector<Seg> segs;
  for (auto& c : cores) {
    const int sg = c.dir;
    const uint64_t a0 = wins[c.ca > 0 ? c.ca - 1 : 0].s, e0 = wins[std::min(wins.size() - 1, c.cb + 1)].e;
    uint64_t ps = wins[c.ca].s, pe = wins[c.cb].e;
    fetch(a0, e0, seg);
    auto y = running_median(seg, k);
    for (auto& v : y) v *= sg;
    const double lo = m[c.ca] * sg, hi = m[c.cb] * sg, D = hi - lo;
    bool anyf = false; for (double v : y) if (!std::isnan(v)) { anyf = true; break; }
    if (anyf && D > 0) {
      // the first crossing of 50% that holds for W/2 points (a short excursion before the real change must not
      // capture the segment); if none holds, the first crossing as before
      const double mid = lo + 0.5 * D;
      const size_t hold = std::max<size_t>(1, W / 2);
      size_t cidx = 0, first = SIZE_MAX;
      bool found = false;
      for (size_t i = 0; i < y.size() && !found; ++i) {
        if (std::isnan(y[i]) || y[i] < mid) continue;
        if (first == SIZE_MAX) first = i;
        bool holds = true;
        for (size_t j = i + 1; j < y.size() && j <= i + hold; ++j) if (!std::isnan(y[j]) && y[j] < mid) { holds = false; break; }
        if (holds) { cidx = i; found = true; }
      }
      if (!found && first != SIZE_MAX) cidx = first;
      size_t bi = 0;
      for (size_t i = 0; i <= cidx && i < y.size(); ++i) if (!std::isnan(y[i]) && y[i] <= lo + 0.05 * D) bi = i;
      ps = a0 + bi;
      size_t ai = y.size() - 1 - cidx;
      for (size_t i = cidx; i < y.size(); ++i) if (!std::isnan(y[i]) && y[i] >= hi - 0.05 * D) { ai = i - cidx; break; }
      pe = a0 + cidx + ai + 1;
    }
    if (pe <= ps) continue;
    Seg s; s.up = sg > 0; s.s = ps; s.e = pe; s.abrupt = (pe - ps) <= W; s.change = c.ch;
    segs.push_back(s);
  }
  std::stable_sort(segs.begin(), segs.end(), [](const Seg& x, const Seg& y) { return x.s < y.s; });
  for (auto& s : segs) {
    if (!res.segs.empty() && s.s < res.segs.back().e) s.s = res.segs.back().e;
    if (s.e <= s.s) continue;
    res.segs.push_back(s);
  }
  (void)n;
  return res;
}

}  // namespace splog_trend
