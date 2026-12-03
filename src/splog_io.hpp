// splog_io.hpp — 入出力の共通部品（エンコーダと CLI で共有）。コアではないので確保してよい。
//   - 10 進の数値文字列を「整数の仮数 × 10^指数」として正確に読む（小数の無損失判定に使う）
//   - 時刻（ISO 8601 / Unix 時刻）の読み書き、周期（"300s", "360Hz" など）の読み書き
// 外部ライブラリや OS 固有の関数（strptime, timegm など）は使わない（Windows/Linux/macOS で同じ結果）。
#pragma once
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace splog_io {

// ------------------------------------------------------------------ 10 進数
// "[+-]digits[.digits][(e|E)[+-]digits]" を value = mant × 10^exp として読む。末尾の 0 は仮数から落とす
// （"23.40" → 234 × 10^-1）。有効桁が 18 桁を超える・指数が大きすぎるときは false（float で扱う）。
struct Dec { int64_t mant = 0; int exp = 0; };
inline bool parse_decimal(const char* s, size_t n, Dec& d) {
  size_t i = 0;
  bool neg = false;
  if (i < n && (s[i] == '+' || s[i] == '-')) { neg = s[i] == '-'; ++i; }
  uint64_t m = 0; int digits = 0, exp = 0; bool any = false;
  auto push = [&](int dg) -> bool {
    if (m == 0 && dg == 0) return true;            // 先頭の 0 は桁に数えない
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
// mant × 10^k を int64 で正確に（k ≥ 0）。はみ出すなら false
inline bool mul_pow10(int64_t mant, int k, int64_t& out) {
  int64_t v = mant;
  for (int j = 0; j < k; ++j) {
    if (v > INT64_MAX / 10 || v < INT64_MIN / 10) return false;
    v *= 10;
  }
  out = v;
  return true;
}
// 整数 raw × 10^sc（sc ≤ 0 は小数点を入れる、sc > 0 は 0 を足す）を正確な 10 進文字列に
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
// float の最短表現（round-trip する最小の有効桁）
inline std::string shortest_float(float f) {
  char b[48];
  for (int p = 1; p <= 9; ++p) {
    std::snprintf(b, sizeof b, "%.*g", p, static_cast<double>(f));
    if (std::strtof(b, nullptr) == f) return b;
  }
  std::snprintf(b, sizeof b, "%.9g", static_cast<double>(f));
  return b;
}

// ------------------------------------------------------------------ 暦（proleptic Gregorian、Howard Hinnant の式）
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

// ISO 8601 風の時刻: "YYYY-MM-DD[(T| )HH:MM[:SS[.frac]]][Z|±HH[:]MM]"（区切りは - と / のどちらでもよい）。
// 結果は UTC の Unix ns。時差の指定が無ければ naive=true（UTC とみなす）、offset_min は指定された時差。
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
// Unix ns → "YYYY-MM-DDTHH:MM:SS[.fff…][Z|±HH:MM]"。frac_digits は 0/3/6/9。naive なら時差を付けない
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

// 周期: "300s" "5min" "1h" "2.5ms" "100us" "1d" "360Hz" "1kHz"（単位なしは秒）→ 秒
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
// 秒 → 読みやすい表記（"5 min", "2.77778 ms (360 Hz)" など。表示用）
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
// 時刻の表示に要る小数の桁（周期と開始時刻の端数から 0/3/6/9 を選ぶ）
inline int frac_digits_for(double period_s, int64_t start_ns) {
  auto need = [](int64_t ns) { ns %= 1000000000LL; if (ns < 0) ns = -ns; return ns == 0 ? 0 : ns % 1000000 == 0 ? 3 : ns % 1000 == 0 ? 6 : 9; };
  int d = need(start_ns);
  const double pns = period_s * 1e9;
  const int64_t p = static_cast<int64_t>(std::llround(pns));
  int dp = std::fabs(pns - double(p)) > 1e-3 ? 9 : need(p);
  return d > dp ? d : dp;
}

}  // namespace splog_io
