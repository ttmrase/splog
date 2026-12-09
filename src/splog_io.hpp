// splog_io.hpp - shared I/O helpers (used by the encoder and the CLI). Not part of the core, so allocation is fine.
//   - reads decimal number text exactly as "integer mantissa x 10^exponent" (used to decide lossless decimal storage)
//   - reads and writes times (ISO 8601 / Unix time) and periods ("300s", "360Hz", ...)
// Uses no external libraries or OS-specific functions (strptime, timegm, ...), so results match on Windows/Linux/macOS.
//
// (日本語)
// splog_io.hpp — 入出力の共通部品（エンコーダと CLI で共有）。コアではないので確保してよい。
//   - 10 進の数値文字列を「整数の仮数 × 10^指数」として正確に読む（小数の無損失判定に使う）
//   - 時刻（ISO 8601 / Unix 時刻）の読み書き、周期（"300s", "360Hz" など）の読み書き
// 外部ライブラリや OS 固有の関数（strptime, timegm など）は使わない（Windows/Linux/macOS で同じ結果）。
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace splog_io {

// ------------------------------------------------------------------ decimal numbers
// Reads "[+-]digits[.digits][(e|E)[+-]digits]" as value = mant x 10^exp. Trailing zeros are dropped from the mantissa
// ("23.40" -> 234 x 10^-1). Returns false if there are more than 18 significant digits or the exponent is too large (handled as float).
struct Dec { int64_t mant = 0; int exp = 0; };
inline bool parse_decimal(const char* s, size_t n, Dec& d) {
  size_t i = 0;
  bool neg = false;
  if (i < n && (s[i] == '+' || s[i] == '-')) { neg = s[i] == '-'; ++i; }
  uint64_t m = 0; int digits = 0, exp = 0; bool any = false;
  auto push = [&](int dg) -> bool {
    if (m == 0 && dg == 0) return true;            // leading zeros do not count as digits
    if (digits >= 18) return false;
    m = m * 10 + static_cast<uint64_t>(dg); ++digits;
    return true;
  };
  while (i < n && s[i] >= '0' && s[i] <= '9') { if (!push(s[i] - '0')) return false; any = true; ++i; }
  if (i < n && s[i] == '.') {
    ++i;
    while (i < n && s[i] >= '0' && s[i] <= '9') { if (!push(s[i] - '0')) return false; --exp; any = true; ++i; }
  }
  if (!any) return false;
  if (i < n && (s[i] == 'e' || s[i] == 'E')) {
    ++i;
    bool en = false;
    if (i < n && (s[i] == '+' || s[i] == '-')) { en = s[i] == '-'; ++i; }
    if (i >= n || s[i] < '0' || s[i] > '9') return false;
    int e = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9') { e = e * 10 + (s[i] - '0'); if (e > 400) return false; ++i; }
    exp += en ? -e : e;
  }
  if (i != n) return false;
  if (m == 0) exp = 0;
  while (m != 0 && m % 10 == 0) { m /= 10; ++exp; }
  if (exp < -60 || exp > 60) return false;
  d.mant = neg ? -static_cast<int64_t>(m) : static_cast<int64_t>(m);
  d.exp = exp;
  return true;
}
// mant x 10^k exactly in int64 (k >= 0). false on overflow
inline bool mul_pow10(int64_t mant, int k, int64_t& out) {
  int64_t v = mant;
  for (int j = 0; j < k; ++j) {
    if (v > INT64_MAX / 10 || v < INT64_MIN / 10) return false;
    v *= 10;
  }
  out = v;
  return true;
}
// integer raw x 10^sc (sc <= 0 inserts a decimal point, sc > 0 appends zeros) as an exact decimal string
inline std::string scaled_int_str(int64_t raw, int sc) {
  char b[64];
  if (sc >= 0) {
    std::snprintf(b, sizeof b, "%lld", static_cast<long long>(raw));
    std::string s = b;
    if (raw != 0) s.append(static_cast<size_t>(sc), '0');
    return s;
  }
  const int d = -sc;
  const bool neg = raw < 0;
  uint64_t u = neg ? static_cast<uint64_t>(-(raw + 1)) + 1 : static_cast<uint64_t>(raw);
  std::snprintf(b, sizeof b, "%llu", static_cast<unsigned long long>(u));
  std::string digits = b;
  if (static_cast<int>(digits.size()) <= d) digits.insert(0, static_cast<size_t>(d + 1 - digits.size()), '0');
  std::string s = neg ? "-" : "";
  s += digits.substr(0, digits.size() - d);
  s += '.';
  s += digits.substr(digits.size() - d);
  return s;
}
// shortest representation of a float (fewest significant digits that round-trip)
// Plain notation (10, 1500, 0.0000001) when the decimal exponent is in [-7, 16]; otherwise %g's exponent form (1e+30).
inline std::string shortest_float(float f) {
  char b[64];
  int p = 1;
  for (; p <= 9; ++p) {
    std::snprintf(b, sizeof b, "%.*g", p, static_cast<double>(f));
    if (std::strtof(b, nullptr) == f) break;
  }
  if (p > 9) { p = 9; std::snprintf(b, sizeof b, "%.9g", static_cast<double>(f)); }
  const char* e = std::strchr(b, 'e');
  if (e) {
    const int ex = std::atoi(e + 1);
    if (ex >= -7 && ex <= 16) {
      char c[64];
      std::snprintf(c, sizeof c, "%.*f", std::max(0, p - 1 - ex), static_cast<double>(f));
      if (std::strtof(c, nullptr) == f) return c;
    }
  }
  return b;
}

// ------------------------------------------------------------------ calendar (proleptic Gregorian, Howard Hinnant's formulas)
inline int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}
inline void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  y = static_cast<int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  d = doy - (153 * mp + 2) / 5 + 1;
  m = mp + (mp < 10 ? 3 : -9);
  y += m <= 2;
}

// ISO 8601-style time: "YYYY-MM-DD[(T| )HH:MM[:SS[.frac]]][Z|+-HH[:]MM]" (date separator may be - or /).
// Result is Unix ns in UTC. Without a UTC offset, naive=true (treated as UTC); offset_min is the given offset.
inline bool parse_iso(const char* s, size_t n, int64_t& unix_ns, bool& naive, int& offset_min) {
  size_t i = 0;
  auto num = [&](int w, int& v) -> bool {
    v = 0;
    for (int k = 0; k < w; ++k) { if (i >= n || s[i] < '0' || s[i] > '9') return false; v = v * 10 + (s[i++] - '0'); }
    return true;
  };
  int Y, M, D, h = 0, mi = 0, se = 0;
  if (!num(4, Y)) return false;
  if (i >= n || (s[i] != '-' && s[i] != '/')) return false;
  const char sep = s[i++];
  if (!num(2, M) || i >= n || s[i++] != sep || !num(2, D)) return false;
  int64_t frac_ns = 0;
  if (i < n && (s[i] == 'T' || s[i] == ' ' || s[i] == 't')) {
    ++i;
    if (!num(2, h) || i >= n || s[i++] != ':' || !num(2, mi)) return false;
    if (i < n && s[i] == ':') {
      ++i;
      if (!num(2, se)) return false;
      if (i < n && (s[i] == '.' || s[i] == ',')) {
        ++i;
        int64_t scale = 100000000; bool any = false;
        while (i < n && s[i] >= '0' && s[i] <= '9') { frac_ns += (s[i] - '0') * scale; scale /= 10; ++i; any = true; }
        if (!any) return false;
      }
    }
  }
  naive = true; offset_min = 0;
  if (i < n && (s[i] == 'Z' || s[i] == 'z')) { naive = false; ++i; }
  else if (i < n && (s[i] == '+' || s[i] == '-')) {
    const bool neg = s[i++] == '-';
    int oh, om = 0;
    if (!num(2, oh)) return false;
    if (i < n && s[i] == ':') ++i;
    if (i < n && !num(2, om)) return false;
    offset_min = (neg ? -1 : 1) * (oh * 60 + om);
    naive = false;
  }
  if (i != n) return false;
  if (M < 1 || M > 12 || D < 1 || D > 31 || h > 24 || mi > 59 || se > 60) return false;
  const int64_t days = days_from_civil(Y, static_cast<unsigned>(M), static_cast<unsigned>(D));
  const int64_t sec = days * 86400 + h * 3600 + mi * 60 + se - static_cast<int64_t>(offset_min) * 60;
  unix_ns = sec * 1000000000LL + frac_ns;
  return true;
}
// Unix ns -> "YYYY-MM-DDTHH:MM:SS[.fff...][Z|+-HH:MM]". frac_digits is 0/3/6/9. No offset if naive
inline std::string format_iso(int64_t unix_ns, int offset_min, bool naive, int frac_digits) {
  int64_t t = unix_ns + static_cast<int64_t>(offset_min) * 60 * 1000000000LL;
  int64_t sec = t >= 0 ? t / 1000000000LL : -((-t + 999999999LL) / 1000000000LL);
  int64_t ns = t - sec * 1000000000LL;
  int64_t days = sec >= 0 ? sec / 86400 : -((-sec + 86399) / 86400);
  int64_t sod = sec - days * 86400;
  int64_t y; unsigned m, d;
  civil_from_days(days, y, m, d);
  char b[64];
  int k = std::snprintf(b, sizeof b, "%04lld-%02u-%02uT%02d:%02d:%02d", static_cast<long long>(y), m, d,
                        static_cast<int>(sod / 3600), static_cast<int>(sod / 60 % 60), static_cast<int>(sod % 60));
  std::string s(b, static_cast<size_t>(k));
  if (frac_digits > 0) {
    std::snprintf(b, sizeof b, "%09lld", static_cast<long long>(ns));
    s += '.';
    s.append(b, static_cast<size_t>(frac_digits));
  }
  if (!naive) {
    if (offset_min == 0) s += 'Z';
    else {
      int a = offset_min < 0 ? -offset_min : offset_min;
      std::snprintf(b, sizeof b, "%c%02d:%02d", offset_min < 0 ? '-' : '+', a / 60, a % 60);
      s += b;
    }
  }
  return s;
}

// period: "300s" "5min" "1h" "2.5ms" "100us" "1d" "360Hz" "1kHz" (no unit = seconds) -> seconds
inline bool parse_period(const std::string& t, double& sec) {
  char* e = nullptr;
  double v = std::strtod(t.c_str(), &e);
  if (e == t.c_str() || !(v > 0) || !std::isfinite(v)) return false;
  std::string u(e);
  if (u.empty() || u == "s" || u == "sec") sec = v;
  else if (u == "ms") sec = v * 1e-3;
  else if (u == "us") sec = v * 1e-6;
  else if (u == "ns") sec = v * 1e-9;
  else if (u == "min" || u == "m") sec = v * 60;
  else if (u == "h") sec = v * 3600;
  else if (u == "d") sec = v * 86400;
  else if (u == "Hz" || u == "hz") sec = 1.0 / v;
  else if (u == "kHz" || u == "khz") sec = 1.0 / (v * 1e3);
  else if (u == "MHz" || u == "mhz") sec = 1.0 / (v * 1e6);
  else return false;
  return true;
}
// seconds -> readable text ("5 min", "2.77778 ms (360 Hz)", ...; for display)
inline std::string describe_period(double s) {
  char b[96];
  if (s >= 86400 && std::fmod(s, 86400) == 0) std::snprintf(b, sizeof b, "%g d", s / 86400);
  else if (s >= 3600 && std::fmod(s, 3600) == 0) std::snprintf(b, sizeof b, "%g h", s / 3600);
  else if (s >= 60 && std::fmod(s, 60) == 0) std::snprintf(b, sizeof b, "%g min", s / 60);
  else if (s >= 1) std::snprintf(b, sizeof b, "%g s", s);
  else {
    const double hz = 1.0 / s;
    if (std::fabs(hz - std::round(hz)) < 1e-6 * hz) std::snprintf(b, sizeof b, "%g ms (%g Hz)", s * 1e3, std::round(hz));
    else std::snprintf(b, sizeof b, "%g ms", s * 1e3);
  }
  return b;
}
// fraction digits needed to show times (chooses 0/3/6/9 from the period and the start time's fraction)
inline int frac_digits_for(double period_s, int64_t start_ns) {
  auto need = [](int64_t ns) { ns %= 1000000000LL; if (ns < 0) ns = -ns; return ns == 0 ? 0 : ns % 1000000 == 0 ? 3 : ns % 1000 == 0 ? 6 : 9; };
  int d = need(start_ns);
  const double pns = period_s * 1e9;
  const int64_t p = static_cast<int64_t>(std::llround(pns));
  int dp = std::fabs(pns - double(p)) > 1e-3 ? 9 : need(p);
  return d > dp ? d : dp;
}

// ------------------------------------------------------------------ order witness (format v5)
// Smallest set R of points whose removal leaves the times non-decreasing (longest non-decreasing subsequence,
// patience sorting with predecessor links, O(n log n), O(n) memory). Also classifies each outlier:
//   late  ... its time is below the running maximum M of the kept points before it (lateness = M - t)
//   early ... otherwise (it jumped ahead of the points after it, e.g. a clock glitch into the future)
// When several smallest sets exist, the one keeping the most points on the regular grid is chosen (v0.4), so
// points that are really late are reported as late rather than the correct points they overlap.
struct OrderStats {
  std::vector<uint64_t> outliers;        // ascending indices (R)
  uint64_t k_early = 0, backward = 0;
  int64_t max_late_ns = 0, max_back_ns = 0, t_min = 0, t_max = 0;
};
inline int64_t sat_diff(int64_t a, int64_t b) {   // a - b for a >= b, saturating at INT64_MAX
  const uint64_t d = static_cast<uint64_t>(a) - static_cast<uint64_t>(b);
  return d > static_cast<uint64_t>(INT64_MAX) ? INT64_MAX : static_cast<int64_t>(d);
}
// On-grid score for the tie-break: 1 if t[i] is within half a period of the local grid (the median of t[j] - j*p over
// the 33 points around i, p = median positive step). Empty if the log has no positive step.
inline std::vector<uint8_t> grid_scores(const std::vector<int64_t>& t) {
  const size_t n = t.size();
  std::vector<int64_t> d;
  for (size_t i = 1; i < n; ++i) if (t[i] > t[i - 1]) d.push_back(t[i] - t[i - 1]);
  if (d.empty()) return {};
  std::nth_element(d.begin(), d.begin() + d.size() / 2, d.end());
  const double p = double(d[d.size() / 2]);
  std::vector<uint8_t> sc(n, 0);
  std::vector<double> w;
  const size_t hw = 16;
  for (size_t i = 0; i < n; ++i) {
    const size_t lo = i > hw ? i - hw : 0, hi = std::min(n, i + hw + 1);
    w.clear();
    for (size_t j = lo; j < hi; ++j) w.push_back(double(t[j]) - double(j) * p);
    std::nth_element(w.begin(), w.begin() + w.size() / 2, w.end());
    const double anchor = w[w.size() / 2];
    sc[i] = std::fabs(double(t[i]) - double(i) * p - anchor) <= 0.5 * p ? 1 : 0;
  }
  return sc;
}
// Among the smallest sets, keep the most on-grid points (a late point is the one off the regular grid, not the
// correct points it overlaps). Longest non-decreasing subsequence maximising (length, on-grid count), Fenwick tree
// over time ranks, O(n log n). Returns false (keep untouched) if the scores cannot break any tie.
inline bool lis_grid(const std::vector<int64_t>& t, const std::vector<uint8_t>& sc, std::vector<uint8_t>& keep) {
  const size_t n = t.size();
  std::vector<int64_t> ts(t);
  std::sort(ts.begin(), ts.end());
  ts.erase(std::unique(ts.begin(), ts.end()), ts.end());
  const size_t m = ts.size();
  struct Best { uint64_t len = 0, score = 0; int64_t idx = -1; };
  auto better = [](const Best& x, const Best& y) { return x.len != y.len ? x.len > y.len : x.score > y.score; };
  std::vector<Best> fw(m + 1);
  std::vector<int64_t> pred(n, -1);
  Best top;
  for (size_t i = 0; i < n; ++i) {
    const size_t r = static_cast<size_t>(std::lower_bound(ts.begin(), ts.end(), t[i]) - ts.begin()) + 1;   // 1-based rank
    Best b;
    for (size_t j = r; j > 0; j -= j & (~j + 1)) if (better(fw[j], b)) b = fw[j];   // best run ending at time <= t[i]
    Best me{b.len + 1, b.score + sc[i], static_cast<int64_t>(i)};
    pred[i] = b.idx;
    for (size_t j = r; j <= m; j += j & (~j + 1)) if (better(me, fw[j])) fw[j] = me;
    if (better(me, top)) top = me;
  }
  std::fill(keep.begin(), keep.end(), 0);
  for (int64_t j = top.idx; j >= 0; j = pred[static_cast<size_t>(j)]) keep[static_cast<size_t>(j)] = 1;
  return true;
}
inline OrderStats order_witness(const std::vector<int64_t>& t) {
  OrderStats S;
  const size_t n = t.size();
  if (n == 0) return S;
  std::vector<uint64_t> tails;               // tails[L] = index of the smallest last element of a run of length L+1
  std::vector<int64_t> pred(n, -1);
  tails.reserve(1024);
  for (size_t i = 0; i < n; ++i) {
    // first L whose tail is > t[i] (non-decreasing: equal values extend the run)
    size_t lo = 0, hi = tails.size();
    while (lo < hi) { size_t mid = (lo + hi) / 2; if (t[tails[mid]] <= t[i]) lo = mid + 1; else hi = mid; }
    if (lo > 0) pred[i] = static_cast<int64_t>(tails[lo - 1]);
    if (lo == tails.size()) tails.push_back(i); else tails[lo] = i;
  }
  std::vector<uint8_t> keep(n, 0);
  for (int64_t j = static_cast<int64_t>(tails.back()); j >= 0; j = pred[static_cast<size_t>(j)]) keep[static_cast<size_t>(j)] = 1;
  std::vector<int64_t>().swap(pred);
  if (static_cast<uint64_t>(tails.size()) < n) {   // there are outliers: prefer keeping the points on the regular grid
    const std::vector<uint8_t> sc = grid_scores(t);
    if (!sc.empty()) {
      std::vector<uint8_t> k2(n, 0);
      lis_grid(t, sc, k2);
      uint64_t a = 0, b = 0, ga = 0, gb = 0;
      for (size_t i = 0; i < n; ++i) { a += keep[i]; b += k2[i]; ga += keep[i] & sc[i]; gb += k2[i] & sc[i]; }
      if (b == a && gb > ga) keep.swap(k2);   // same size, more on-grid points; otherwise the classic choice stays
    }
  }
  bool have = false; int64_t M = 0;
  S.t_min = S.t_max = t[0];
  for (size_t i = 0; i < n; ++i) {
    S.t_min = std::min(S.t_min, t[i]); S.t_max = std::max(S.t_max, t[i]);
    if (i && t[i] < t[i - 1]) { ++S.backward; S.max_back_ns = std::max(S.max_back_ns, sat_diff(t[i - 1], t[i])); }
    if (keep[i]) { M = t[i]; have = true; continue; }
    S.outliers.push_back(i);
    if (have && t[i] < M) S.max_late_ns = std::max(S.max_late_ns, sat_diff(M, t[i]));
    else ++S.k_early;
  }
  return S;
}

}  // namespace splog_io
