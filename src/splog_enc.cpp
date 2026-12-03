// splog_enc — 時系列を splog ファイル（既定は形式 v4）に変換する
//
//   splog_enc <入力|-> <出力|-> [オプション]
//
// 入力の形式（--format、既定は拡張子 .csv/.tsv/.txt なら csv、それ以外は raw）
//   raw … リトルエンディアンの数値の並び。--type i32|f32|i16|u16|f64（既定 i32。--f32 は --type f32 と同じ）
//   csv … 区切り文字は自動（タブ・カンマ・セミコロン）。1 行目が数値でなければ見出し。'#' で始まる行は無視
//         --column 名前|番号       値の列（番号は 1 始まり。既定: 時刻列以外で最初の数値の列）
//         --time-column 名前|番号  時刻の列（ISO 8601 か Unix 時刻。既定: ISO 8601 の列があれば自動）
//         --time-unit s|ms|us|ns   Unix 時刻の単位（既定 s）。--no-time で時刻列を自動で探さない
//         --delimiter ,|tab|;  --header / --no-header
//         --decimal auto|float  auto: 小数の桁が 9 以下で int32 に収まれば「整数 × 10^-d」で無損失に格納（既定）
//                               float: float32 で格納（値が変わる点があれば --allow-lossy が必要）
//         --allow-missing  空欄・NaN・NA などを NaN として格納（float32 になる）
// 値が変わる変換（float64 → float32、小数 → float32）は既定では拒否する。--allow-lossy で許可すると、
// 変わった点の数と最大の絶対誤差をファイルに記録する。
// 時間軸: 時刻列から開始時刻と周期（間隔の中央値）を求める。--start ISO8601、--period 300s|5min|360Hz で指定・上書き
// その他: --unit 単位、--name 系列名、--k K、--adaptive、--level L、--version V（1〜4、既定 4）、--quiet
// 終了コード: 0 成功、2 使い方・入出力・読み取りの誤り、3 値が変わるため変換しなかった
// 入力はリトルエンディアンを前提とする（x86-64 / ARM64 の Windows・Linux・macOS）。
#include "splog.hpp"
#include "splog_io.hpp"
#include "splog_platform.hpp"

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace splog;
using splog_io::Dec;

static void usage() {
  std::fprintf(stderr,
               "usage: splog_enc <in|-> <out|-> [--format raw|csv] [--type i32|f32|i16|u16|f64] [--f32]\n"
               "       [--column NAME|N] [--time-column NAME|N] [--time-unit s|ms|us|ns] [--no-time] [--delimiter ,|tab|;]\n"
               "       [--header|--no-header] [--decimal auto|float] [--allow-missing] [--allow-lossy]\n"
               "       [--start ISO8601] [--period 300s|5min|360Hz] [--unit U] [--name NAME]\n"
               "       [--k K] [--adaptive] [--level L] [--version 1|2|3|4] [--quiet]\n"
               "exit: 0 ok, 2 usage/IO/parse error, 3 refused because values would change (use --allow-lossy)\n");
}
[[noreturn]] static void die(const char* fmt, ...) {
  va_list ap; va_start(ap, fmt);
  std::fprintf(stderr, "splog_enc: ");
  std::vfprintf(stderr, fmt, ap);
  std::fprintf(stderr, "\n");
  va_end(ap);
  std::exit(2);
}

struct Args {
  std::string in, out, format, type = "i32", column, time_column, time_unit = "s", delimiter, decimal = "auto";
  std::string start, period, unit, name;
  int header = -1;   // -1 自動, 0 なし, 1 あり
  bool no_time = false, allow_missing = false, allow_lossy = false, quiet = false;
  EncConfig cfg;
};

// ------------------------------------------------------------------ 入力の読み込み
static FILE* open_in(const std::string& p) {
  if (p == "-") { splog_platform::set_binary_stdin(); return stdin; }
  FILE* f = splog_platform::u8fopen(p, "rb");
  if (!f) die("入力を開けません: %s", p.c_str());
  return f;
}
static std::string read_all(const std::string& p) {
  FILE* f = open_in(p);
  std::string s;
  static char buf[1 << 16];
  size_t r;
  while ((r = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, r);
  if (std::ferror(f)) die("入力の読み込みに失敗しました: %s", p.c_str());
  if (f != stdin) std::fclose(f);
  return s;
}

// ------------------------------------------------------------------ CSV
static inline bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

// 1 行をフィールドに分ける（引用符 "..." と "" に対応）。フィールドは (先頭, 長さ) で返す
static void split_line(const std::string& s, size_t b, size_t e, char delim, std::vector<std::pair<size_t, size_t>>& f, uint64_t line) {
  f.clear();
  size_t i = b;
  for (;;) {
    size_t fs = i;
    while (fs < e && s[fs] == ' ') ++fs;
    size_t vb, ve;
    if (fs < e && (s[fs] == '"' || s[fs] == '\'')) {   // "..."（"" で " を表す）と '...'（PhysioNet の書き出しなど）
      const char q = s[fs];
      size_t j = fs + 1;
      for (;;) {
        if (j >= e) die("行 %" PRIu64 ": 引用符が閉じていません（改行を含むフィールドは未対応）", line);
        if (s[j] == q) { if (q == '"' && j + 1 < e && s[j + 1] == '"') { j += 2; continue; } break; }
        ++j;
      }
      vb = fs + 1; ve = j;
      i = j + 1;
      while (i < e && s[i] != delim) ++i;
    } else {
      i = fs;
      while (i < e && (delim == 0 || s[i] != delim)) ++i;
      vb = fs; ve = i;
    }
    while (ve > vb && is_space(s[ve - 1])) --ve;
    while (vb < ve && is_space(s[vb])) ++vb;
    f.emplace_back(vb, ve - vb);
    if (delim == 0 || i >= e) break;
    ++i;   // 区切り文字を飛ばす
  }
}
static std::string field_str(const std::string& s, size_t off, size_t len) {
  std::string t = s.substr(off, len);
  for (size_t k = 0; (k = t.find("\"\"", k)) != std::string::npos; ++k) t.erase(k, 1);
  return t;
}
static bool is_missing_token(const char* p, size_t n) {
  if (n == 0) return true;
  static const char* toks[] = {"NaN", "nan", "NAN", "NA", "N/A", "n/a", "null", "NULL", "None", "-", "#N/A"};
  for (const char* t : toks) if (std::strlen(t) == n && std::memcmp(t, p, n) == 0) return true;
  return false;
}
// 小数点のカンマ（"23,4"）は、区切りがカンマ以外のときだけ受け付ける
static bool to_number_text(const char* p, size_t n, char delim, char* buf, size_t cap, size_t& m) {
  if (n + 1 > cap) return false;
  int commas = 0, dots = 0;
  for (size_t k = 0; k < n; ++k) { commas += p[k] == ','; dots += p[k] == '.'; }
  for (size_t k = 0; k < n; ++k) buf[k] = (p[k] == ',' && delim != ',' && commas == 1 && dots == 0) ? '.' : p[k];
  buf[n] = 0; m = n;
  return true;
}
static bool is_inf_text(const char* b) {
  const char* p = b + (*b == '+' || *b == '-');
  return !std::strcmp(p, "inf") || !std::strcmp(p, "Inf") || !std::strcmp(p, "INF") || !std::strcmp(p, "Infinity") || !std::strcmp(p, "infinity");
}
static bool looks_number(const char* p, size_t n, char delim) {
  char b[128]; size_t m;
  if (!to_number_text(p, n, delim, b, sizeof b, m)) return false;
  Dec d;
  if (splog_io::parse_decimal(b, m, d)) return true;
  if (is_inf_text(b)) return true;
  // 有効桁が 18 桁を超える数値など（float で扱う）
  char* e; std::strtod(b, &e);
  bool digits_only = true;
  for (size_t k = 0; k < m; ++k) if (!std::strchr("0123456789+-.eE", b[k])) digits_only = false;
  return m > 0 && e == b + m && digits_only;
}
static bool looks_time(const char* p, size_t n) {
  int64_t ns; bool naive; int off;
  return splog_io::parse_iso(p, n, ns, naive, off);
}

// CSV の行を順に読む。コメント行は飛ばす。空行は、データの前と末尾では飛ばし、データの途中では
// 「全フィールドが空の行」（＝欠損値）として返す（黙って飛ばすと、それより後ろの位置がずれるため）。
struct LineReader {
  const std::string* s = nullptr;
  size_t pos = 0; uint64_t lineno = 0;
  bool in_data = false;
  uint64_t blank_pending = 0; size_t blank_b = 0;
  bool next(size_t& b, size_t& e) {
    const std::string& t = *s;
    if (blank_pending) { --blank_pending; b = e = blank_b; return true; }   // 溜めた空行を 1 つ返す
    uint64_t blanks = 0;
    while (pos < t.size()) {
      size_t nl = t.find('\n', pos);
      if (nl == std::string::npos) nl = t.size();
      b = pos; e = nl; pos = nl + 1; ++lineno;
      while (e > b && t[e - 1] == '\r') --e;
      size_t k = b;
      while (k < e && is_space(t[k])) ++k;
      if (k < e && t[k] == '#') continue;
      if (k == e) { if (in_data) ++blanks; continue; }
      if (blanks) {   // データ行の前に空行があった: 空行を先に返し、この行は次に読み直す
        pos = b; --lineno;
        blank_pending = blanks - 1; blank_b = b;
        e = b;
      }
      return true;
    }
    return false;   // 末尾の空行は捨てる
  }
};

// 列の配置（scan_csv が決める）と、データ行を先頭から順に読む for_each
struct CsvData {
  std::string val_name, time_name, val_unit;
  char delim = 0;
  bool time_is_iso = false;
  size_t vcol = SIZE_MAX, tcol = SIZE_MAX;
  LineReader start;   // 最初のデータ行の直前の状態
  // f(値の先頭, 長さ, 時刻の先頭, 長さ, 行番号)。時刻の列がなければ時刻は (nullptr, 0)
  template <class F> void for_each(const std::string& s, F&& f) const {
    LineReader r = start;
    std::vector<std::pair<size_t, size_t>> ff;
    size_t b, e;
    const size_t need = std::max(vcol, tcol == SIZE_MAX ? size_t(0) : tcol);
    while (r.next(b, e)) {
      split_line(s, b, e, delim, ff, r.lineno);
      if (ff.size() == 1 && ff[0].second == 0) {   // データの途中の空行: 全フィールドが空
        f(s.data() + b, size_t(0), tcol == SIZE_MAX ? nullptr : s.data() + b, size_t(0), r.lineno);
        continue;
      }
      if (ff.size() <= need) die("行 %" PRIu64 ": 列が足りません（%zu 列、必要 %zu 列）", r.lineno, ff.size(), need + 1);
      f(s.data() + ff[vcol].first, ff[vcol].second, tcol == SIZE_MAX ? nullptr : s.data() + ff[tcol].first,
        tcol == SIZE_MAX ? size_t(0) : ff[tcol].second, r.lineno);
    }
  }
};
static std::string quote_field(const char* p, size_t n) { return field_str(std::string(p, n), 0, n); }

static CsvData scan_csv(const std::string& s, const Args& A) {
  CsvData out;
  LineReader rd; rd.s = &s;
  if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF) rd.pos = 3;   // BOM
  size_t b, e;
  if (!rd.next(b, e)) die("CSV にデータ行がありません");
  char delim;
  if (!A.delimiter.empty()) delim = (A.delimiter == "tab" || A.delimiter == "\\t") ? '\t' : A.delimiter[0];
  else {
    int c[3] = {0, 0, 0}; bool q = false;
    for (size_t k = b; k < e; ++k) { if (s[k] == '"') q = !q; else if (!q) { c[0] += s[k] == '\t'; c[1] += s[k] == ','; c[2] += s[k] == ';'; } }
    delim = (c[0] > 0 && c[0] >= c[1] && c[0] >= c[2]) ? '\t' : c[2] > c[1] ? ';' : c[1] > 0 ? ',' : 0;
  }
  out.delim = delim;
  std::vector<std::pair<size_t, size_t>> f, f2;
  split_line(s, b, e, delim, f, rd.lineno);
  // 見出しの判定: 数値・時刻・欠損のどれでもないフィールドが 1 つでもあれば見出し
  bool header;
  if (A.header >= 0) header = A.header == 1;
  else {
    header = false;
    for (auto& x : f) {
      const char* p = s.data() + x.first;
      if (!looks_number(p, x.second, delim) && !looks_time(p, x.second) && !is_missing_token(p, x.second)) { header = true; break; }
    }
  }
  std::vector<std::string> names;
  if (header) {
    for (auto& x : f) names.push_back(field_str(s, x.first, x.second));
    if (!rd.next(b, e)) die("見出しの後にデータ行がありません");
  }
  split_line(s, b, e, delim, f2, rd.lineno);
  // 見出しの次に、数値も時刻も無い行があれば単位の行とみなす（例: 'hh:mm:ss.mmm','mV'）
  std::vector<std::string> units;
  if (header) {
    bool unit_row = true;
    for (auto& x : f2) {
      const char* p = s.data() + x.first;
      if (x.second == 0 || looks_number(p, x.second, delim) || looks_time(p, x.second)) { unit_row = false; break; }
    }
    if (unit_row) {
      for (auto& x : f2) units.push_back(field_str(s, x.first, x.second));
      if (!rd.next(b, e)) die("単位の行の後にデータ行がありません");
      split_line(s, b, e, delim, f2, rd.lineno);
    }
  }
  // データの最初の行（いま読んだ行）の先頭から読み直せるようにする。ここから先の空行は欠損として数える
  out.start.s = &s; out.start.pos = b; out.start.lineno = rd.lineno - 1; out.start.in_data = true;
  const size_t ncol = f2.size();
  auto col_index = [&](const std::string& spec, const char* what) -> size_t {
    for (size_t k = 0; k < names.size(); ++k) if (names[k] == spec) return k;
    char* endp; unsigned long v = std::strtoul(spec.c_str(), &endp, 10);
    if (*endp == 0 && v >= 1 && v <= ncol) return v - 1;
    std::string all;
    for (size_t k = 0; k < names.size(); ++k) { all += k ? ", " : ""; all += names[k]; }
    die("%s「%s」が見つかりません（列数 %zu%s%s）", what, spec.c_str(), ncol, names.empty() ? "" : "、見出し: ", all.c_str());
  };
  size_t tcol = SIZE_MAX, vcol = SIZE_MAX;
  if (!A.time_column.empty()) tcol = col_index(A.time_column, "時刻の列");
  else if (!A.no_time)
    for (size_t k = 0; k < ncol; ++k) if (looks_time(s.data() + f2[k].first, f2[k].second)) { tcol = k; break; }
  if (!A.column.empty()) vcol = col_index(A.column, "値の列");
  else {
    std::vector<size_t> numeric;
    for (size_t k = 0; k < ncol; ++k)
      if (k != tcol && looks_number(s.data() + f2[k].first, f2[k].second, delim)) numeric.push_back(k);
    if (numeric.empty()) die("数値の列が見つかりません。--column で指定してください");
    vcol = numeric[0];
    if (numeric.size() > 1 && !A.quiet) {
      std::string others;
      for (size_t k = 1; k < numeric.size(); ++k) { others += k > 1 ? ", " : ""; others += names.empty() ? std::to_string(numeric[k] + 1) : names[numeric[k]]; }
      std::fprintf(stderr, "注意: 値の列は %s を使います（他の数値の列: %s）。--column で選べます\n",
                   names.empty() ? std::to_string(vcol + 1).c_str() : names[vcol].c_str(), others.c_str());
    }
  }
  if (vcol == tcol) die("値の列と時刻の列が同じです");
  if (!names.empty()) { out.val_name = names[vcol]; if (tcol != SIZE_MAX) out.time_name = names[tcol]; }
  if (vcol < units.size()) out.val_unit = units[vcol];
  out.time_is_iso = tcol != SIZE_MAX && looks_time(s.data() + f2[tcol].first, f2[tcol].second);
  out.vcol = vcol; out.tcol = tcol;
  return out;
}

// ------------------------------------------------------------------ 値の変換
struct Values {
  std::vector<uint32_t> raw;
  DType dt = DType::I32;
  SeriesMeta meta;
  uint64_t first_lossy_line = 0; std::string first_lossy_text, first_lossy_stored;
  uint64_t missing = 0;
};
static uint32_t f2u(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

// 行ごとの中間データを持たず、CSV の本文を数回なめる（1,000 万行でも本文 ＋ 値 4 B/行 ＋ 時刻 16 B/行で済む）
static Values convert_csv_values(const std::string& s, const CsvData& c, const Args& A) {
  Values V;
  V.meta.src = SrcType::Text;
  char buf[128]; size_t m;
  auto bad = [&](const char* p, size_t len, uint64_t line) {
    die("行 %" PRIu64 ": 数値として読めません: \"%s\"", line, quote_field(p, len).c_str());
  };
  // 1 回目: 点数、欠損、整数経路が使えるか（全部が 10 進で、小数の桁 d ≤ 9）
  uint64_t n = 0, first_miss = 0;
  bool all_dec = true;
  int d = 0;
  c.for_each(s, [&](const char* p, size_t len, const char*, size_t, uint64_t line) {
    ++n;
    if (is_missing_token(p, len)) { if (!V.missing++) first_miss = line; return; }
    Dec x;
    if (!to_number_text(p, len, c.delim, buf, sizeof buf, m) || !splog_io::parse_decimal(buf, m, x)) {
      if (!looks_number(p, len, c.delim)) bad(p, len, line);
      all_dec = false; return;
    }
    d = std::max(d, -x.exp);
  });
  if (n == 0) die("CSV にデータ行がありません");
  if (V.missing && !A.allow_missing)
    die("欠損値（空欄・NaN・NA など）が %" PRIu64 " 点あります（最初は行 %" PRIu64 "）。--allow-missing で NaN として格納できます（float32 になります）", V.missing, first_miss);
  V.raw.resize(n);
  // 2 回目: 整数 × 10^-d（無損失）。int32 に収まらない値があれば float へ
  bool int_ok = A.decimal == "auto" && V.missing == 0 && all_dec && d <= 9;
  if (int_ok) {
    size_t i = 0;
    c.for_each(s, [&](const char* p, size_t len, const char*, size_t, uint64_t) {
      if (!int_ok) return;
      Dec x; int64_t v;
      to_number_text(p, len, c.delim, buf, sizeof buf, m);
      splog_io::parse_decimal(buf, m, x);
      if (!splog_io::mul_pow10(x.mant, x.exp + d, v) || v < INT32_MIN || v > INT32_MAX) { int_ok = false; return; }
      V.raw[i++] = static_cast<uint32_t>(static_cast<int32_t>(v));
    });
  }
  if (int_ok) { V.dt = DType::I32; V.meta.scale_exp = static_cast<int8_t>(-d); return V; }
  // 3 回目: float32。最短表現が元の文字列と同じ値なら無損失とみなす（"0.5" "1.25e-3" など）
  V.dt = DType::F32;
  V.meta.scale_exp = 0;
  size_t i = 0;
  c.for_each(s, [&](const char* p, size_t len, const char*, size_t, uint64_t line) {
    if (is_missing_token(p, len)) { V.raw[i++] = 0x7FC00000u; return; }
    if (!to_number_text(p, len, c.delim, buf, sizeof buf, m) || !looks_number(buf, m, '.')) bad(p, len, line);
    const float f = std::strtof(buf, nullptr);
    const double x = std::strtod(buf, nullptr);
    V.raw[i++] = f2u(f);
    bool same;
    Dec a, b2;
    if (splog_io::parse_decimal(buf, m, a)) {
      std::string sh = splog_io::shortest_float(f);
      same = std::isfinite(f) && splog_io::parse_decimal(sh.c_str(), sh.size(), b2) && a.mant == b2.mant && a.exp == b2.exp;
    } else same = is_inf_text(buf) && std::isinf(f);
    if (!same) {
      if (!V.meta.lossy_count++) { V.first_lossy_line = line; V.first_lossy_text = buf; V.first_lossy_stored = splog_io::shortest_float(f); }
      const double err = std::fabs(static_cast<double>(f) - x);
      V.meta.max_abs_error = std::isfinite(err) ? std::max(V.meta.max_abs_error, err) : INFINITY;
    }
  });
  V.meta.lossy = V.meta.lossy_count > 0;
  return V;
}

// ------------------------------------------------------------------ 時刻
struct TimeInfo {
  bool ok = false; int64_t start = 0; double period = 0; uint32_t irregular = 0, nonmono = 0;
  int64_t median = 0, first_irr_gap = 0; uint64_t first_irr = 0; bool naive = true; int offset = 0;
  std::vector<std::pair<uint64_t, int64_t>> irr;   // ずれた間隔の後ろの点と、その実際の時刻（最初の 5 箇所）
};
static TimeInfo convert_times(const std::string& s, const CsvData& c, const Args& A) {
  TimeInfo T;
  if (c.tcol == SIZE_MAX) return T;
  const int unit_shift = A.time_unit == "s" ? 9 : A.time_unit == "ms" ? 6 : A.time_unit == "us" ? 3 : A.time_unit == "ns" ? 0 : -1;
  if (unit_shift < 0) die("--time-unit は s, ms, us, ns のどれかです");
  std::vector<int64_t> t;
  c.for_each(s, [&](const char*, size_t, const char* p, size_t len, uint64_t line) {
    int64_t v;
    if (c.time_is_iso) {
      bool naive; int off;
      if (!splog_io::parse_iso(p, len, v, naive, off)) die("行 %" PRIu64 ": 時刻として読めません: \"%s\"", line, quote_field(p, len).c_str());
      if (t.empty()) { T.naive = naive; T.offset = off; }
    } else {
      Dec d;
      if (!splog_io::parse_decimal(p, len, d)) die("行 %" PRIu64 ": Unix 時刻として読めません: \"%s\"", line, quote_field(p, len).c_str());
      const int k = d.exp + unit_shift;
      if (k >= 0) { if (!splog_io::mul_pow10(d.mant, k, v)) die("行 %" PRIu64 ": 時刻が大きすぎます", line); }
      else { v = d.mant; for (int j = 0; j < -k && v != 0; ++j) v /= 10; }
      if (t.empty()) { T.naive = false; T.offset = 0; }
    }
    t.push_back(v);
  });
  const size_t n = t.size();
  if (n == 0) return T;
  T.ok = true;
  T.start = t[0];
  if (n >= 2) {
    std::vector<int64_t> tmp(n - 1);
    for (size_t i = 1; i < n; ++i) tmp[i - 1] = t[i] - t[i - 1];
    std::nth_element(tmp.begin(), tmp.begin() + tmp.size() / 2, tmp.end());
    T.median = tmp[tmp.size() / 2];
    std::vector<int64_t>().swap(tmp);
    if (T.median <= 0) die("時刻が増えていません（間隔の中央値 %" PRId64 " ns）。行の順番を確かめてください", T.median);
    T.period = double(T.median) / 1e9;
    for (size_t i = 1; i < n; ++i) {
      const int64_t x = t[i] - t[i - 1];
      if (x <= 0) ++T.nonmono;
      if (std::llabs(x - T.median) * 100 > T.median) {
        if (!T.irregular++) { T.first_irr = i; T.first_irr_gap = x; }
        if (T.irr.size() <= SeriesMeta::kAnchors) T.irr.emplace_back(i, t[i]);
      }
    }
  }
  return T;
}

// ------------------------------------------------------------------ 出力
struct FileOut { FILE* f; };
static bool write_cb(void* u, const void* p, size_t n) { return std::fwrite(p, 1, n, static_cast<FileOut*>(u)->f) == n; }

#ifdef SPLOG_EMBED
int splog_enc_main(int argc, char** argv) {   // 単体ツール splog の encode（argv[0] は "encode"）
#else
int main(int argc0, char** argv0) {
  splog_platform::Args ua; splog_platform::utf8_args(argc0, argv0, ua);   // Windows でも引数を UTF-8 で
  int argc = ua.argc; char** argv = ua.argv;
#endif
  splog_platform::set_console_utf8();   // 日本語のメッセージ（UTF-8）をコンソールで読めるように
  Args A;
  std::vector<std::string> pos;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto val = [&]() -> std::string { if (i + 1 >= argc) { usage(); std::exit(2); } return argv[++i]; };
    if (a == "--f32") A.type = "f32";
    else if (a == "--type") A.type = val();
    else if (a == "--format") A.format = val();
    else if (a == "--column") A.column = val();
    else if (a == "--time-column") A.time_column = val();
    else if (a == "--time-unit") A.time_unit = val();
    else if (a == "--no-time") A.no_time = true;
    else if (a == "--delimiter") A.delimiter = val();
    else if (a == "--header") A.header = 1;
    else if (a == "--no-header") A.header = 0;
    else if (a == "--decimal") A.decimal = val();
    else if (a == "--allow-missing") A.allow_missing = true;
    else if (a == "--allow-lossy") A.allow_lossy = true;
    else if (a == "--start") A.start = val();
    else if (a == "--period") A.period = val();
    else if (a == "--unit") A.unit = val();
    else if (a == "--name") A.name = val();
    else if (a == "--k") A.cfg.sep.k = std::atof(val().c_str());
    else if (a == "--adaptive") A.cfg.sep.adaptive = true;
    else if (a == "--version") A.cfg.version = std::atoi(val().c_str());
    else if (a == "--level") A.cfg.level = std::atoi(val().c_str());
    else if (a == "--quiet") A.quiet = true;
    else if (a.size() > 1 && a[0] == '-' && a[1] == '-') { std::fprintf(stderr, "unknown option %s\n", a.c_str()); usage(); return 2; }
    else pos.push_back(a);
  }
  if (pos.size() != 2) { usage(); return 2; }
  A.in = pos[0]; A.out = pos[1];
  if (A.cfg.version < 1 || A.cfg.version > 4) die("--version は 1〜4 です");
  if (A.cfg.version == 1) A.cfg.checksum = false;
  if (A.decimal != "auto" && A.decimal != "float") die("--decimal は auto か float です");
  if (A.format.empty()) {
    std::string lo = A.in;
    for (auto& ch : lo) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    auto ends = [&](const char* x) { size_t k = std::strlen(x); return lo.size() >= k && lo.compare(lo.size() - k, k, x) == 0; };
    A.format = (ends(".csv") || ends(".tsv") || ends(".txt") || (A.in == "-" && (!A.column.empty() || !A.time_column.empty()))) ? "csv" : "raw";
  }
  if (A.format != "csv" && A.format != "raw") die("--format は raw か csv です");

  // ---- 値を用意する（i32/f32/i16/u16 の raw は逐次、それ以外はメモリに読む）
  Values V;
  TimeInfo T;
  bool streaming = false;
  int in_width = 4;
  if (A.format == "csv") {
    std::string text = read_all(A.in);
    CsvData c = scan_csv(text, A);
    V = convert_csv_values(text, c, A);
    T = convert_times(text, c, A);
    if (A.name.empty()) A.name = c.val_name;
    if (A.unit.empty()) A.unit = c.val_unit;
    if (A.unit.empty() && !c.val_name.empty()) {   // 見出しの "温度[°C]" "temp (degC)" から単位を拾う
      const std::string& h = c.val_name;
      const size_t L = h.size();
      const char close = h[L - 1], open = close == ']' ? '[' : close == ')' ? '(' : 0;
      const size_t at = open ? h.rfind(open) : std::string::npos;
      if (at != std::string::npos && at + 2 < L) {
        A.unit = h.substr(at + 1, L - 2 - at);
        if (A.name == h) { A.name = h.substr(0, at); while (!A.name.empty() && A.name.back() == ' ') A.name.pop_back(); }
      }
    }
  } else {
    if (A.type == "i32") { V.dt = DType::I32; V.meta.src = SrcType::I32; streaming = true; }
    else if (A.type == "f32") { V.dt = DType::F32; V.meta.src = SrcType::F32; streaming = true; }
    else if (A.type == "i16" || A.type == "u16") { V.dt = DType::I32; V.meta.src = A.type == "i16" ? SrcType::I16 : SrcType::U16; streaming = true; in_width = 2; }
    else if (A.type == "f64") {
      V.dt = DType::F32; V.meta.src = SrcType::F64;
      std::string text = read_all(A.in);
      if (text.size() % 8) die("float64 の入力の長さ（%zu B）が 8 の倍数ではありません", text.size());
      const size_t n = text.size() / 8;
      V.raw.resize(n);
      for (size_t i = 0; i < n; ++i) {
        double x; std::memcpy(&x, text.data() + 8 * i, 8);
        const float f = static_cast<float>(x);
        V.raw[i] = f2u(f);
        if (!(static_cast<double>(f) == x || (std::isnan(x) && std::isnan(f)))) {
          if (!V.meta.lossy_count++) { char b[64]; std::snprintf(b, sizeof b, "%.17g", x); V.first_lossy_line = i; V.first_lossy_text = b; V.first_lossy_stored = splog_io::shortest_float(f); }
          const double err = std::fabs(static_cast<double>(f) - x);
          V.meta.max_abs_error = std::isfinite(err) ? std::max(V.meta.max_abs_error, err) : INFINITY;
        }
      }
      V.meta.lossy = V.meta.lossy_count > 0;
    } else die("--type は i32, f32, i16, u16, f64 のどれかです");
  }
  if (V.meta.lossy && !A.allow_lossy) {
    std::fprintf(stderr,
                 "splog_enc: %" PRIu32 " 点は float32 に入れると値が変わります（例: %s%" PRIu64 " の %s → %s、最大の絶対誤差 %.3g）。\n"
                 "  変換しませんでした。値が変わってよければ --allow-lossy を付けてください（変わった点の数と最大誤差をファイルに記録します）。\n",
                 V.meta.lossy_count, A.format == "csv" ? "行 " : "index ", V.first_lossy_line, V.first_lossy_text.c_str(),
                 V.first_lossy_stored.c_str(), V.meta.max_abs_error);
    return 3;
  }
  // ---- 時間軸
  SeriesMeta& M = V.meta;
  if (T.ok) {
    M.has_start = true; M.start_unix_ns = T.start; M.tz_naive = T.naive; M.tz_offset_min = static_cast<int16_t>(T.offset);
    if (T.period > 0) {
      M.has_period = true; M.period_s = T.period; M.irregular_count = T.irregular;
      M.n_anchors = static_cast<uint8_t>(std::min<size_t>(T.irr.size(), SeriesMeta::kAnchors));
      for (int k = 0; k < M.n_anchors; ++k) { M.anchor_index[k] = T.irr[k].first; M.anchor_ns[k] = T.irr[k].second; }
      M.first_irregular = T.irr.size() > SeriesMeta::kAnchors ? T.irr[SeriesMeta::kAnchors].first : 0;
    }
  }
  if (!A.start.empty()) {
    int64_t ns; bool naive; int off;
    if (!splog_io::parse_iso(A.start.c_str(), A.start.size(), ns, naive, off)) die("--start を ISO 8601 として読めません: %s", A.start.c_str());
    M.has_start = true; M.start_unix_ns = ns; M.tz_naive = naive; M.tz_offset_min = static_cast<int16_t>(off);
  }
  if (!A.period.empty()) {
    double p;
    if (!splog_io::parse_period(A.period, p)) die("--period を読めません: %s（例: 300s, 5min, 360Hz, 2.5ms）", A.period.c_str());
    M.has_period = true; M.period_s = p;
  }
  if (A.unit.size() > 23) die("--unit は 23 バイトまでです");
  std::snprintf(M.unit, sizeof M.unit, "%s", A.unit.c_str());
  if (A.name.size() > 63) {   // UTF-8 の文字の途中で切らない
    size_t k = 63;
    while (k > 0 && (static_cast<unsigned char>(A.name[k]) & 0xC0) == 0x80) --k;
    A.name.resize(k);
  }
  std::snprintf(M.name, sizeof M.name, "%s", A.name.c_str());
  A.cfg.sep.dtype = V.dt;
  A.cfg.meta = M;

  // ---- 書き出し（一時ファイルに書いてから名前を変える）
  FileOut fo{nullptr};
  std::string tmp;
  // 通常のファイル（または新規）だけ「一時ファイル → 名前変更」にする。/dev/null や名前付きパイプなどには直接書く
  const bool direct = A.out != "-" && splog_platform::u8is_special(A.out);
  if (direct) {
    fo.f = splog_platform::u8fopen(A.out, "wb");
    if (!fo.f) die("出力を開けません: %s", A.out.c_str());
  } else if (A.out == "-") {
    splog_platform::set_binary_stdout();
    fo.f = stdout;
  } else {
    tmp = A.out + ".tmp";
    fo.f = splog_platform::u8fopen(tmp, "wb");
    if (!fo.f) die("出力を作れません: %s", tmp.c_str());
  }
  std::vector<uint64_t> ws(Encoder::zstd_workspace_size(A.cfg.level) / 8 + 1);
  static Encoder enc;
  if (!enc.init(A.cfg, ws.data(), ws.size() * 8, Writer{write_cb, &fo})) die("エンコーダの初期化に失敗しました");
  uint64_t npts = 0;
  if (streaming) {
    FILE* in = open_in(A.in);
    static uint8_t buf[1 << 16];
    static uint32_t conv[(1 << 16) / 2];
    size_t carry = 0;
    for (;;) {
      const size_t r = std::fread(buf + carry, 1, sizeof buf - carry, in);
      const size_t have = carry + r;
      const size_t cnt = have / in_width;
      if (in_width == 4) enc.push(buf, cnt);
      else {
        for (size_t k = 0; k < cnt; ++k) {
          const uint16_t u = static_cast<uint16_t>(buf[2 * k] | (buf[2 * k + 1] << 8));
          const int32_t v = M.src == SrcType::I16 ? static_cast<int32_t>(static_cast<int16_t>(u)) : static_cast<int32_t>(u);
          conv[k] = static_cast<uint32_t>(v);
        }
        enc.push(conv, cnt);
      }
      npts += cnt;
      carry = have - cnt * in_width;
      if (carry) std::memmove(buf, buf + cnt * in_width, carry);
      if (r == 0) break;
    }
    if (std::ferror(in)) die("入力の読み込みに失敗しました");
    if (carry) die("入力の長さが %d B の倍数ではありません（末尾 %zu B が余りました）", in_width, carry);
    if (in != stdin) std::fclose(in);
  } else {
    enc.push(V.raw.data(), V.raw.size());
    npts = V.raw.size();
  }
  bool ok = enc.finish();
  if (direct) {
    if (!(std::fclose(fo.f) == 0 && ok)) die("書き出しに失敗しました: %s", A.out.c_str());
  } else if (fo.f != stdout) {
    ok = std::fclose(fo.f) == 0 && ok;
    if (!ok) { splog_platform::u8remove(tmp); die("書き出しに失敗しました: %s", A.out.c_str()); }
    if (!splog_platform::u8replace(tmp, A.out)) { splog_platform::u8remove(tmp); die("名前を変えられません: %s → %s", tmp.c_str(), A.out.c_str()); }
  } else {
    std::fflush(stdout);
    if (!ok) die("書き出しに失敗しました");
  }
  // ---- 報告（出力が標準出力なら標準エラーへ）
  if (A.quiet) return 0;
  FILE* rep = A.out == "-" ? stderr : stdout;
  std::fprintf(rep, "%" PRIu64 " points, %llu anomalies, %llu bytes\n", npts, static_cast<unsigned long long>(enc.anomalies()),
               static_cast<unsigned long long>(enc.bytes_written()));
  static const char* srcn[] = {"unknown", "i32", "f32", "i16", "u16", "f64", "text"};
  std::fprintf(rep, "  格納: %s（元: %s", V.dt == DType::F32 ? "float32" : "int32", srcn[static_cast<int>(M.src)]);
  if (M.scale_exp) std::fprintf(rep, "、値 = 整数 × 10^%d", M.scale_exp);
  if (M.lossy) std::fprintf(rep, "、値が変わった点 %" PRIu32 "、最大の絶対誤差 %.3g", M.lossy_count, M.max_abs_error);
  else std::fprintf(rep, "、無損失");
  std::fprintf(rep, "）\n");
  if (M.has_start || M.has_period) {
    std::fprintf(rep, "  時間軸:");
    if (M.has_start) std::fprintf(rep, " 開始 %s", splog_io::format_iso(M.start_unix_ns, M.tz_offset_min, M.tz_naive, splog_io::frac_digits_for(M.period_s, M.start_unix_ns)).c_str());
    if (M.has_period) std::fprintf(rep, " 周期 %s", splog_io::describe_period(M.period_s).c_str());
    std::fprintf(rep, "\n");
  }
  if (T.ok && T.irregular) {
    std::fprintf(rep, "  注意: 時刻の間隔が周期から 1%% 以上ずれた箇所が %" PRIu32 " あります（最初は index %" PRIu64 " の直前で、間隔 %+.6g 秒%s）。\n",
                 T.irregular, T.first_irr, double(T.first_irr_gap) / 1e9, T.nonmono ? "。時刻が戻る箇所があります" : "");
    if (M.first_irregular == 0)
      std::fprintf(rep, "        その箇所の実際の時刻をファイルに記録したので、CLI が示す時刻は正確です。\n");
    else
      std::fprintf(rep, "        最初の %d 箇所は実際の時刻を記録しました。index %" PRIu64 " から先の時刻は「直前の記録 + 周期 × 点数」の近似です。\n",
                   SeriesMeta::kAnchors, M.first_irregular);
  }
  return 0;
}
