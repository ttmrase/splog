// splog_enc - converts a time series into a splog file (format v4 by default)
//
//   splog_enc <in|-> <out|-> [options]      (also available as "splog encode")
//
// Input format (--format; default csv for .csv/.tsv/.txt, raw otherwise)
//   raw ... little-endian numbers. --type i32|f32|i16|u16|f64 (default i32; --f32 equals --type f32)
//   csv ... delimiter detected (tab, comma, semicolon). Line 1 is a header if it is not numeric. Lines starting with '#' are ignored
//         --column NAME|N       value column (N starts at 1; default: first numeric column other than the time column)
//         --time-column NAME|N  time column (ISO 8601 or Unix time; default: an ISO 8601 column if there is one)
//         --time-unit s|ms|us|ns   unit of Unix time (default s). --no-time disables the automatic time column
//         --delimiter ,|tab|;  --header / --no-header
//         --decimal auto|float  auto: store "integer x 10^-d" losslessly if decimals have <= 9 digits and fit int32 (default)
//                               float: store as float32 (needs --allow-lossy if any value changes)
//         --allow-missing  store empty / NaN / NA as NaN (as float32; missing points go to the anomaly index, not the mainline)
// Conversions that change values (float64 -> float32, decimal -> float32) are refused by default. With --allow-lossy
// they are allowed, and the file records how many points changed and the largest absolute error.
// Time axis: start time and period (median interval) come from the time column. --start ISO8601 and
// --period 300s|5min|360Hz set or override them.
// Other: --unit U, --name NAME, --k K, --adaptive, --level L, --version V (1-6, default 6; 1-5 write the old formats), --quiet,
//        --detector 1|2 (detector rules; 2 = default since v0.2, 1 = the v0.1 rules, only for comparison)
// Exit codes: 0 ok, 2 usage / IO / parse error, 3 refused because values would change
// Messages: English by default, Japanese with SPLOG_LANG=ja or a Japanese locale.
// Input is assumed little-endian (Windows / Linux / macOS on x86-64 / ARM64).
//
// (日本語)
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
// その他: --unit 単位、--name 系列名、--k K、--adaptive、--level L、--version V（1〜6、既定 6。1〜5 は旧形式）、--quiet、
//         --detector 1|2（検出器の規則。2 が v0.2 からの既定、1 は v0.1 の規則で比較用）
// 終了コード: 0 成功、2 使い方・入出力・読み取りの誤り、3 値が変わるため変換しなかった
// メッセージ: 既定は英語。SPLOG_LANG=ja か日本語のロケールで日本語になる。
// 入力はリトルエンディアンを前提とする（x86-64 / ARM64 の Windows・Linux・macOS）。
#include "splog.hpp"
#include "splog_io.hpp"
#include "splog_platform.hpp"
#include "splog_sign.hpp"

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
               "       [--k K] [--adaptive] [--level L] [--version 1-6] [--detector 1|2] [--quiet]\n"
               "       [--keep-time] [--seal] [--key KEY] [--sign] [--series ID --state FILE]\n"
               "         (format v6, the default: SHA-256 block chain and the sealer's public key always; every point's time and the\n"
               "          order witness / seal / Ed25519 signature with the sealer key / series number from the sealer's state file.\n"
               "          Without --key the default sealer key is used (made on first use; SPLOG_KEY overrides its path).\n"
               "          --version 4 writes the old v4 format, --version 5 the old v5 format; they have no sealer identity)\n"
               "%s", TR("exit: 0 ok, 2 usage/IO/parse error, 3 refused because values would change (use --allow-lossy)\n",
                       "終了コード: 0 成功、2 使い方・入出力・読み取りの誤り、3 値が変わるため変換しなかった（--allow-lossy で許可）\n"));
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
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
  int header = -1;   // -1 auto, 0 none, 1 present
  bool no_time = false, allow_missing = false, allow_lossy = false, quiet = false, keep_time = false, seal = false;
  bool chain = false, sign = false;           // format v6 (--chain is accepted; every v6 file has the chain)
  int version = 6;                            // --version (default 6)
  bool version_given = false;
  std::string key, series, state;             // format v6: --key KEY, --series ID, --state FILE
  EncConfig cfg;
};

// ------------------------------------------------------------------ series state file (format v6)
// Text: "splog-series-state 1", "series=ID", "last=N". Missing file = no number used yet.
static bool read_state(const std::string& path, const std::string& id, uint64_t& last, std::string& err) {
  last = 0;
  if (!splog_platform::u8exists(path)) return true;
  FILE* f = splog_platform::u8fopen(path, "rb");
  if (!f) { err = "cannot open"; return false; }
  char buf[1024];
  const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
  std::fclose(f);
  buf[n] = 0;
  std::string s(buf, n), got_id;
  bool tag = false, have_last = false;
  size_t p = 0;
  while (p < s.size()) {
    size_t e = s.find('\n', p);
    if (e == std::string::npos) e = s.size();
    std::string l = s.substr(p, e - p);
    while (!l.empty() && l.back() == '\r') l.pop_back();
    if (l == "splog-series-state 1") tag = true;
    else if (l.compare(0, 7, "series=") == 0) got_id = l.substr(7);
    else if (l.compare(0, 5, "last=") == 0) {
      char* q; const unsigned long long v = std::strtoull(l.c_str() + 5, &q, 10);
      if (*q || l.size() == 5) { err = "bad last= line"; return false; }
      last = v; have_last = true;
    }
    p = e + 1;
  }
  if (!tag || !have_last) { err = "not a splog series state file"; return false; }
  if (got_id != id) { err = "it belongs to series \"" + got_id + "\""; return false; }
  return true;
}
static bool write_state(const std::string& path, const std::string& id, uint64_t last) {
  char b[64]; std::snprintf(b, sizeof b, "%llu", static_cast<unsigned long long>(last));
  const std::string s = std::string("splog-series-state 1\nseries=") + id + "\nlast=" + b + "\n";
  const std::string tmp = path + ".tmp";
  FILE* f = splog_platform::u8fopen(tmp, "wb");
  if (!f) return false;
  bool ok = std::fwrite(s.data(), 1, s.size(), f) == s.size();
  ok = std::fclose(f) == 0 && ok;
  if (!ok || !splog_platform::u8replace(tmp, path)) { splog_platform::u8remove(tmp); return false; }
  return true;
}

// ------------------------------------------------------------------ reading input
static FILE* open_in(const std::string& p) {
  if (p == "-") { splog_platform::set_binary_stdin(); return stdin; }
  FILE* f = splog_platform::u8fopen(p, "rb");
  if (!f) die(TR("cannot open input: %s", "入力を開けません: %s"), p.c_str());
  return f;
}
static std::string read_all(const std::string& p) {
  FILE* f = open_in(p);
  std::string s;
  static char buf[1 << 16];
  size_t r;
  while ((r = std::fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, r);
  if (std::ferror(f)) die(TR("failed to read input: %s", "入力の読み込みに失敗しました: %s"), p.c_str());
  if (f != stdin) std::fclose(f);
  return s;
}

// ------------------------------------------------------------------ CSV
static inline bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

// Splits a line into fields (handles quotes "..." and ""). Fields are returned as (start, length)
static void split_line(const std::string& s, size_t b, size_t e, char delim, std::vector<std::pair<size_t, size_t>>& f, uint64_t line) {
  f.clear();
  size_t i = b;
  for (;;) {
    size_t fs = i;
    while (fs < e && s[fs] == ' ') ++fs;
    size_t vb, ve;
    if (fs < e && (s[fs] == '"' || s[fs] == '\'')) {   // "..." ("" stands for ") and '...' (e.g. PhysioNet exports)
      const char q = s[fs];
      size_t j = fs + 1;
      for (;;) {
        if (j >= e) die(TR("line %" PRIu64 ": unclosed quote (fields containing line breaks are not supported)", "行 %" PRIu64 ": 引用符が閉じていません（改行を含むフィールドは未対応）"), line);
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
    ++i;   // skip the delimiter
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
// A decimal comma ("23,4") is accepted only when the delimiter is not a comma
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
  // e.g. numbers with more than 18 significant digits (handled as float)
  char* e; std::strtod(b, &e);
  bool digits_only = true;
  for (size_t k = 0; k < m; ++k) if (!std::strchr("0123456789+-.eE", b[k])) digits_only = false;
  return m > 0 && e == b + m && digits_only;
}
static bool looks_time(const char* p, size_t n) {
  int64_t ns; bool naive; int off;
  return splog_io::parse_iso(p, n, ns, naive, off);
}

// Reads CSV lines in order, skipping comment lines. Blank lines are skipped before and after the data; inside the data
// they are returned as "a row whose fields are all empty" (= missing), because skipping them silently would shift later positions.
struct LineReader {
  const std::string* s = nullptr;
  size_t pos = 0; uint64_t lineno = 0;
  bool in_data = false;
  uint64_t blank_pending = 0; size_t blank_b = 0;
  bool next(size_t& b, size_t& e) {
    const std::string& t = *s;
    if (blank_pending) { --blank_pending; b = e = blank_b; return true; }   // return one pending blank line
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
      if (blanks) {   // blank lines before a data row: return them first and re-read this row next
        pos = b; --lineno;
        blank_pending = blanks - 1; blank_b = b;
        e = b;
      }
      return true;
    }
    return false;   // trailing blank lines are dropped
  }
};

// Column layout (decided by scan_csv) and for_each, which reads the data rows from the start
struct CsvData {
  std::string val_name, time_name, val_unit;
  char delim = 0;
  bool time_is_iso = false;
  size_t vcol = SIZE_MAX, tcol = SIZE_MAX;
  LineReader start;   // state just before the first data row
  // f(value start, length, time start, length, line number). Without a time column, the time is (nullptr, 0)
  template <class F> void for_each(const std::string& s, F&& f) const {
    LineReader r = start;
    std::vector<std::pair<size_t, size_t>> ff;
    size_t b, e;
    const size_t need = std::max(vcol, tcol == SIZE_MAX ? size_t(0) : tcol);
    while (r.next(b, e)) {
      split_line(s, b, e, delim, ff, r.lineno);
      if (ff.size() == 1 && ff[0].second == 0) {   // blank line inside the data: every field is empty
        f(s.data() + b, size_t(0), tcol == SIZE_MAX ? nullptr : s.data() + b, size_t(0), r.lineno);
        continue;
      }
      if (ff.size() <= need) die(TR("line %" PRIu64 ": too few columns (%zu, need %zu)", "行 %" PRIu64 ": 列が足りません（%zu 列、必要 %zu 列）"), r.lineno, ff.size(), need + 1);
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
  if (!rd.next(b, e)) die("%s", TR("the CSV has no data rows", "CSV にデータ行がありません"));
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
  // Header detection: a header if any field is neither a number, a time nor a missing value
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
    if (!rd.next(b, e)) die("%s", TR("no data rows after the header", "見出しの後にデータ行がありません"));
  }
  split_line(s, b, e, delim, f2, rd.lineno);
  // A row after the header with neither numbers nor times is taken as a unit row (e.g. 'hh:mm:ss.mmm','mV')
  std::vector<std::string> units;
  if (header) {
    bool unit_row = true;
    for (auto& x : f2) {
      const char* p = s.data() + x.first;
      if (x.second == 0 || looks_number(p, x.second, delim) || looks_time(p, x.second)) { unit_row = false; break; }
    }
    if (unit_row) {
      for (auto& x : f2) units.push_back(field_str(s, x.first, x.second));
      if (!rd.next(b, e)) die("%s", TR("no data rows after the unit row", "単位の行の後にデータ行がありません"));
      split_line(s, b, e, delim, f2, rd.lineno);
    }
  }
  // Allow re-reading from the start of the first data row (the row just read). Blank lines from here on count as missing
  out.start.s = &s; out.start.pos = b; out.start.lineno = rd.lineno - 1; out.start.in_data = true;
  const size_t ncol = f2.size();
  auto col_index = [&](const std::string& spec, const char* what) -> size_t {
    for (size_t k = 0; k < names.size(); ++k) if (names[k] == spec) return k;
    char* endp; unsigned long v = std::strtoul(spec.c_str(), &endp, 10);
    if (*endp == 0 && v >= 1 && v <= ncol) return v - 1;
    std::string all;
    for (size_t k = 0; k < names.size(); ++k) { all += k ? ", " : ""; all += names[k]; }
    die(TR("%s \"%s\" not found (%zu columns%s%s)", "%s「%s」が見つかりません（列数 %zu%s%s）"), what, spec.c_str(), ncol, names.empty() ? "" : TR("; header: ", "、見出し: "), all.c_str());
  };
  size_t tcol = SIZE_MAX, vcol = SIZE_MAX;
  if (!A.time_column.empty()) tcol = col_index(A.time_column, TR("time column", "時刻の列"));
  else if (!A.no_time)
    for (size_t k = 0; k < ncol; ++k) if (looks_time(s.data() + f2[k].first, f2[k].second)) { tcol = k; break; }
  if (!A.column.empty()) vcol = col_index(A.column, TR("value column", "値の列"));
  else {
    std::vector<size_t> numeric;
    for (size_t k = 0; k < ncol; ++k)
      if (k != tcol && looks_number(s.data() + f2[k].first, f2[k].second, delim)) numeric.push_back(k);
    if (numeric.empty()) {
      // The first data row may have missing values (empty, NaN, NA): read ahead and take the first such column that has a number
      std::vector<size_t> pend;
      for (size_t k = 0; k < ncol; ++k)
        if (k != tcol && is_missing_token(s.data() + f2[k].first, f2[k].second)) pend.push_back(k);
      if (!pend.empty()) {
        LineReader r = out.start;
        std::vector<std::pair<size_t, size_t>> ff;
        size_t rb, re;
        for (uint64_t rows = 0; numeric.empty() && rows < 1000000 && r.next(rb, re); ++rows) {
          split_line(s, rb, re, delim, ff, r.lineno);
          for (size_t k : pend)
            if (k < ff.size() && looks_number(s.data() + ff[k].first, ff[k].second, delim)) { numeric.push_back(k); break; }
        }
      }
    }
    // A file in which every value is missing (an instrument that stopped) still has a value column: with
    // --allow-missing and exactly one column besides the time column, that column is used without --column.
    if (numeric.empty() && A.allow_missing) {
      if (tcol != SIZE_MAX && ncol == 2) numeric.push_back(tcol == 0 ? 1 : 0);
      else if (tcol == SIZE_MAX && ncol == 1) numeric.push_back(0);
    }
    if (numeric.empty())
      die("%s", TR("no numeric column found (columns that start with missing values are checked further down; a file in which every value is missing needs --column, or --allow-missing with a single value column); choose one with --column",
                   "数値の列が見つかりません（先頭が欠損の列は先まで調べました。全部が欠損のファイルは --column か、値の列が1つなら --allow-missing で通ります）。--column で指定してください"));
    vcol = numeric[0];
    if (numeric.size() > 1 && !A.quiet) {
      std::string others;
      for (size_t k = 1; k < numeric.size(); ++k) { others += k > 1 ? ", " : ""; others += names.empty() ? std::to_string(numeric[k] + 1) : names[numeric[k]]; }
      std::fprintf(stderr, TR("note: using column %s for values (other numeric columns: %s); choose with --column\n", "注意: 値の列は %s を使います（他の数値の列: %s）。--column で選べます\n"),
                   names.empty() ? std::to_string(vcol + 1).c_str() : names[vcol].c_str(), others.c_str());
    }
  }
  if (vcol == tcol) die("%s", TR("the value column and the time column are the same", "値の列と時刻の列が同じです"));
  if (!names.empty()) { out.val_name = names[vcol]; if (tcol != SIZE_MAX) out.time_name = names[tcol]; }
  if (vcol < units.size()) out.val_unit = units[vcol];
  out.time_is_iso = tcol != SIZE_MAX && looks_time(s.data() + f2[tcol].first, f2[tcol].second);
  out.vcol = vcol; out.tcol = tcol;
  return out;
}

// ------------------------------------------------------------------ value conversion
struct Values {
  std::vector<uint32_t> raw;
  DType dt = DType::I32;
  SeriesMeta meta;
  uint64_t first_lossy_line = 0; std::string first_lossy_text, first_lossy_stored;
  uint64_t missing = 0;
  double quantum = 0;   // value resolution of decimal text stored as float32 (10^-digits), 0 if unknown
};
static uint32_t f2u(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

// No per-row intermediate data; the CSV text is scanned a few times (10M rows need only text + 4 B/row values + 16 B/row times)
static Values convert_csv_values(const std::string& s, const CsvData& c, const Args& A) {
  Values V;
  V.meta.src = SrcType::Text;
  char buf[128]; size_t m;
  auto bad = [&](const char* p, size_t len, uint64_t line) {
    die(TR("line %" PRIu64 ": not a number: \"%s\"", "行 %" PRIu64 ": 数値として読めません: \"%s\""), line, quote_field(p, len).c_str());
  };
  // pass 1: point count, missing values, whether the integer path works (all decimal, fraction digits d <= 9)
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
  if (n == 0) die("%s", TR("the CSV has no data rows", "CSV にデータ行がありません"));
  if (V.missing && !A.allow_missing)
    die(TR("%" PRIu64 " missing values (empty, NaN, NA, ...), first at line %" PRIu64 "; --allow-missing stores them as NaN (as float32)", "欠損値（空欄・NaN・NA など）が %" PRIu64 " 点あります（最初は行 %" PRIu64 "）。--allow-missing で NaN として格納できます（float32 になります）"), V.missing, first_miss);
  V.raw.resize(n);
  // pass 2: integer x 10^-d (lossless). Falls back to float if a value does not fit int32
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
  // pass 3: float32. Lossless if the shortest representation equals the original text ("0.5", "1.25e-3", ...)
  V.dt = DType::F32;
  V.meta.scale_exp = 0;
  if (all_dec && d <= 9) V.quantum = std::pow(10.0, -d);   // lower bound for the detector's noise estimate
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

// ------------------------------------------------------------------ time
struct TimeInfo {
  bool ok = false; int64_t start = 0; double period = 0; uint32_t irregular = 0, nonmono = 0;
  int64_t median = 0, first_irr_gap = 0; uint64_t first_irr = 0; bool naive = true; int offset = 0;
  std::vector<std::pair<uint64_t, int64_t>> irr;   // point after each irregular interval and its real time (first 5)
  std::vector<int64_t> t;                          // every point's time (kept for --keep-time / --seal)
};
static TimeInfo convert_times(const std::string& s, const CsvData& c, const Args& A) {
  TimeInfo T;
  if (c.tcol == SIZE_MAX) return T;
  const int unit_shift = A.time_unit == "s" ? 9 : A.time_unit == "ms" ? 6 : A.time_unit == "us" ? 3 : A.time_unit == "ns" ? 0 : -1;
  if (unit_shift < 0) die("%s", TR("--time-unit must be s, ms, us or ns", "--time-unit は s, ms, us, ns のどれかです"));
  std::vector<int64_t> t;
  c.for_each(s, [&](const char*, size_t, const char* p, size_t len, uint64_t line) {
    int64_t v;
    if (c.time_is_iso) {
      bool naive; int off;
      if (!splog_io::parse_iso(p, len, v, naive, off)) die(TR("line %" PRIu64 ": not a time: \"%s\"", "行 %" PRIu64 ": 時刻として読めません: \"%s\""), line, quote_field(p, len).c_str());
      if (t.empty()) { T.naive = naive; T.offset = off; }
    } else {
      Dec d;
      if (!splog_io::parse_decimal(p, len, d)) die(TR("line %" PRIu64 ": not a Unix time: \"%s\"", "行 %" PRIu64 ": Unix 時刻として読めません: \"%s\""), line, quote_field(p, len).c_str());
      const int k = d.exp + unit_shift;
      if (k >= 0) { if (!splog_io::mul_pow10(d.mant, k, v)) die(TR("line %" PRIu64 ": time is too large", "行 %" PRIu64 ": 時刻が大きすぎます"), line); }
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
    if (T.median <= 0 && !A.keep_time && !A.seal) die(TR("time does not increase (median interval %" PRId64 " ns); check the row order", "時刻が増えていません（間隔の中央値 %" PRId64 " ns）。行の順番を確かめてください"), T.median);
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
  if (A.keep_time || A.seal) T.t.swap(t);
  return T;
}

// ------------------------------------------------------------------ output
struct FileOut { FILE* f; };
static bool write_cb(void* u, const void* p, size_t n) { return std::fwrite(p, 1, n, static_cast<FileOut*>(u)->f) == n; }

#ifdef SPLOG_EMBED
int splog_enc_main(int argc, char** argv) {   // encode of the single tool splog (argv[0] is "encode")
#else
int main(int argc0, char** argv0) {
  splog_platform::Args ua; splog_platform::utf8_args(argc0, argv0, ua);   // Windows: arguments as UTF-8
  int argc = ua.argc; char** argv = ua.argv;
#endif
  splog_platform::set_console_utf8();   // so UTF-8 messages read correctly on the console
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
    else if (a == "--detector") {
      const std::string v = val();
      if (v != "1" && v != "2") die("%s", TR("--detector must be 1 or 2", "--detector は 1 か 2 です"));
      A.cfg.sep.det_ver = v[0] - '0';
    }
    else if (a == "--version") { A.version = std::atoi(val().c_str()); A.version_given = true; }
    else if (a == "--level") A.cfg.level = std::atoi(val().c_str());
    else if (a == "--quiet") A.quiet = true;
    else if (a == "--keep-time") A.keep_time = true;
    else if (a == "--seal") A.seal = true;
    else if (a == "--chain") A.chain = true;
    else if (a == "--sign") A.sign = true;
    else if (a == "--key") A.key = val();
    else if (a == "--series") A.series = val();
    else if (a == "--state") A.state = val();
    else if (a.size() > 1 && a[0] == '-' && a[1] == '-') { std::fprintf(stderr, "unknown option %s\n", a.c_str()); usage(); return 2; }
    else pos.push_back(a);
  }
  if (pos.size() != 2) { usage(); return 2; }
  A.in = pos[0]; A.out = pos[1];
  if (A.version < 1 || A.version > 6) die("%s", TR("--version must be 1 to 6", "--version は 1〜6 です"));
  // version 6 (default): hash chain and sealer identity always; 1-5: old formats, written only when asked for
  A.cfg.version = A.version >= 6 ? 4 : A.version;
  if (A.version == 1) A.cfg.checksum = false;
  const bool v6opt = A.chain || A.sign || !A.key.empty() || !A.series.empty();
  if (A.sign) A.seal = true;   // a signature lives in the seal
  if (A.version == 5) {
    if (!(A.keep_time || A.seal) || v6opt) die("%s", TR("--version 5 (the old format, for compatibility) needs --keep-time or --seal, without --chain / --key / --sign / --series",
                                                         "--version 5（互換用の旧形式）は --keep-time か --seal と使い、--chain / --key / --sign / --series とは使えません"));
  } else if (A.version < 5 && (A.keep_time || A.seal || v6opt)) {
    die("%s", TR("--keep-time / --seal / --chain / --key / --sign / --series need format v6; do not combine them with --version 1-4",
                 "--keep-time / --seal / --chain / --key / --sign / --series は形式 v6 で使います。--version 1〜4 とは使えません"));
  }
  if (!A.state.empty() && A.series.empty()) die("%s", TR("--state needs --series", "--state には --series が必要です"));
  if (!A.series.empty()) {
    if (A.series.size() > 63) die("%s", TR("--series is limited to 63 bytes", "--series は 63 バイトまでです"));
    for (unsigned char c : A.series) if (c < 0x20 || c == 0x7F) die("%s", TR("--series must not contain control characters", "--series に制御文字は使えません"));
    if (A.state.empty()) die("%s", TR("--series needs --state FILE (the sealer's counter: the last number used in this series)",
                                      "--series には --state FILE が必要です（シーラー側の連番カウンタ。この系列で最後に使った番号を記録します）"));
  }
  if (A.decimal != "auto" && A.decimal != "float") die("%s", TR("--decimal must be auto or float", "--decimal は auto か float です"));
  if (A.format.empty()) {
    std::string lo = A.in;
    for (auto& ch : lo) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    auto ends = [&](const char* x) { size_t k = std::strlen(x); return lo.size() >= k && lo.compare(lo.size() - k, k, x) == 0; };
    A.format = (ends(".csv") || ends(".tsv") || ends(".txt") || (A.in == "-" && (!A.column.empty() || !A.time_column.empty()))) ? "csv" : "raw";
  }
  if (A.format != "csv" && A.format != "raw") die("%s", TR("--format must be raw or csv", "--format は raw か csv です"));

  // ---- prepare the values (raw i32/f32/i16/u16 are streamed, the rest is read into memory)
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
    if (A.unit.empty() && !c.val_name.empty()) {   // take the unit from headers such as "温度[°C]" or "temp (degC)"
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
      if (text.size() % 8) die(TR("float64 input length (%zu B) is not a multiple of 8", "float64 の入力の長さ（%zu B）が 8 の倍数ではありません"), text.size());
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
    } else die("%s", TR("--type must be i32, f32, i16, u16 or f64", "--type は i32, f32, i16, u16, f64 のどれかです"));
  }
  if (V.meta.lossy && !A.allow_lossy) {
    std::fprintf(stderr,
                 TR("splog_enc: %" PRIu32 " values would change when stored as float32 (e.g. %s%" PRIu64 ": %s -> %s; largest absolute error %.3g).\n"
                    "  Nothing was written. If changed values are acceptable, add --allow-lossy (the file then records how many changed and the largest error).\n",
                    "splog_enc: %" PRIu32 " 点は float32 に入れると値が変わります（例: %s%" PRIu64 " の %s → %s、最大の絶対誤差 %.3g）。\n"
                    "  変換しませんでした。値が変わってよければ --allow-lossy を付けてください（変わった点の数と最大誤差をファイルに記録します）。\n"),
                 V.meta.lossy_count, A.format == "csv" ? TR("line ", "行 ") : "index ", V.first_lossy_line, V.first_lossy_text.c_str(),
                 V.first_lossy_stored.c_str(), V.meta.max_abs_error);
    return 3;
  }
  // ---- time axis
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
    if (!splog_io::parse_iso(A.start.c_str(), A.start.size(), ns, naive, off)) die(TR("--start is not ISO 8601: %s", "--start を ISO 8601 として読めません: %s"), A.start.c_str());
    M.has_start = true; M.start_unix_ns = ns; M.tz_naive = naive; M.tz_offset_min = static_cast<int16_t>(off);
  }
  if (!A.period.empty()) {
    double p;
    if (!splog_io::parse_period(A.period, p)) die(TR("cannot read --period: %s (e.g. 300s, 5min, 360Hz, 2.5ms)", "--period を読めません: %s（例: 300s, 5min, 360Hz, 2.5ms）"), A.period.c_str());
    M.has_period = true; M.period_s = p;
  }
  if (A.unit.size() > 23) die("%s", TR("--unit is limited to 23 bytes", "--unit は 23 バイトまでです"));
  std::snprintf(M.unit, sizeof M.unit, "%s", A.unit.c_str());
  if (A.name.size() > 63) {   // do not cut in the middle of a UTF-8 character
    size_t k = 63;
    while (k > 0 && (static_cast<unsigned char>(A.name[k]) & 0xC0) == 0x80) --k;
    A.name.resize(k);
  }
  std::snprintf(M.name, sizeof M.name, "%s", A.name.c_str());
  A.cfg.sep.dtype = V.dt;
  A.cfg.sep.quantum = V.quantum;
  A.cfg.meta = M;
  // ---- format v5: every point's time, order witness, seal
  splog_io::OrderStats OS;
  const bool with_times = (A.keep_time || A.seal) && T.ok && !T.t.empty();
  if (A.keep_time && !with_times) die("%s", TR("--keep-time needs a time column (CSV input)", "--keep-time には時刻の列が必要です（CSV 入力）"));
  if (with_times) {
    if (T.t.size() != V.raw.size()) die("%s", TR("internal error: time and value counts differ", "内部エラー: 時刻と値の数が違います"));
    OS = splog_io::order_witness(T.t);
    A.cfg.times = T.t.data(); A.cfg.ntimes = T.t.size();
    A.cfg.outliers = OS.outliers.data(); A.cfg.noutliers = OS.outliers.size();
  }
  if (A.seal) {
    A.cfg.seal = true;
    Seal& S = A.cfg.seal_stats;
    S.flags = with_times ? 3 : 0;
    S.k = OS.outliers.size(); S.k_early = OS.k_early; S.max_late_ns = OS.max_late_ns;
    S.backward = OS.backward; S.max_back_ns = OS.max_back_ns; S.t_min = OS.t_min; S.t_max = OS.t_max;
  }

  // ---- format v6: chain, signature, series number
  static splog_sign::SigningKey key;
  std::string key_path;
  bool key_created = false;
  if (A.version >= 6) {
    A.cfg.chain = true;
    std::string err;
    key_path = A.key.empty() ? splog_sign::default_key_path() : A.key;
    if (key_path.empty()) die("%s", TR("cannot find a folder for the default sealer key; give one with --key FILE (made by splog keygen) or set SPLOG_KEY",
                                       "既定のシーラー鍵を置くフォルダが見つかりません。--key FILE（splog keygen で作成）か環境変数 SPLOG_KEY で指定してください"));
    if (A.key.empty() && !splog_platform::u8exists(key_path)) {   // first use: make the default key (like an SSH host key)
      if (!splog_sign::create_key_pair(key_path, err)) die(TR("cannot create the default sealer key %s: %s", "既定のシーラー鍵 %s を作れません: %s"), key_path.c_str(), err.c_str());
      key_created = true;
    }
    if (!key.load(key_path, err)) die(TR("cannot use the sealer key %s: %s", "シーラー鍵 %s を使えません: %s"), key_path.c_str(), err.c_str());
    A.cfg.identity = true;
    std::memcpy(A.cfg.sealer_pk, key.pk, 32);
    if (A.sign) { A.cfg.sign = splog_sign::SigningKey::sign_cb; A.cfg.sign_user = &key; }
    if (key_created)
      std::fprintf(stderr, TR("note: created the default sealer key %s (fingerprint %s). Every file you encode names this key; keep the .key file private and back it up.\n",
                              "注意: 既定のシーラー鍵 %s を作りました（指紋 %s）。encode したファイルにはこの鍵が名乗りとして入ります。.key は他人に渡さず、控えを取ってください。\n"),
                   key_path.c_str(), splog_sign::hex(key.fp, 32).c_str());
  }
  uint64_t series_last = 0;
  if (!A.series.empty()) {
    std::string err;
    if (!read_state(A.state, A.series, series_last, err)) die(TR("cannot use the series state file %s: %s", "連番の状態ファイル %s を使えません: %s"), A.state.c_str(), err.c_str());
    A.cfg.series = true; A.cfg.seq = series_last + 1;
    std::snprintf(A.cfg.series_id, sizeof A.cfg.series_id, "%s", A.series.c_str());
  }
  // the state file moves on only once the file is complete (a failed write uses no number)
  auto commit_series = [&]() {
    if (A.series.empty()) return;
    if (!write_state(A.state, A.series, A.cfg.seq))
      die(TR("cannot update the series state file %s (number %llu was not recorded)", "連番の状態ファイル %s を更新できません（番号 %llu を記録できませんでした）"),
          A.state.c_str(), static_cast<unsigned long long>(A.cfg.seq));
  };

  // ---- write (to a temporary file, then rename)
  FileOut fo{nullptr};
  std::string tmp;
  // Only regular (or new) files use "temporary file -> rename". /dev/null, named pipes etc. are written directly
  const bool direct = A.out != "-" && splog_platform::u8is_special(A.out);
  if (direct) {
    fo.f = splog_platform::u8fopen(A.out, "wb");
    if (!fo.f) die(TR("cannot open output: %s", "出力を開けません: %s"), A.out.c_str());
  } else if (A.out == "-") {
    splog_platform::set_binary_stdout();
    fo.f = stdout;
  } else {
    tmp = A.out + ".tmp";
    fo.f = splog_platform::u8fopen(tmp, "wb");
    if (!fo.f) die(TR("cannot create output: %s", "出力を作れません: %s"), tmp.c_str());
  }
  std::vector<uint64_t> ws(Encoder::zstd_workspace_size(A.cfg.level) / 8 + 1);
  static Encoder enc;
  if (!enc.init(A.cfg, ws.data(), ws.size() * 8, Writer{write_cb, &fo})) die("%s", TR("encoder initialization failed", "エンコーダの初期化に失敗しました"));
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
    if (std::ferror(in)) die("%s", TR("failed to read input", "入力の読み込みに失敗しました"));
    if (carry) die(TR("input length is not a multiple of %d B (%zu trailing bytes)", "入力の長さが %d B の倍数ではありません（末尾 %zu B が余りました）"), in_width, carry);
    if (in != stdin) std::fclose(in);
  } else {
    enc.push(V.raw.data(), V.raw.size());
    npts = V.raw.size();
  }
  bool ok = enc.finish();
  if (direct) {
    if (!(std::fclose(fo.f) == 0 && ok)) die(TR("write failed: %s", "書き出しに失敗しました: %s"), A.out.c_str());
    commit_series();
  } else if (fo.f != stdout) {
    ok = std::fclose(fo.f) == 0 && ok;
    if (!ok) { splog_platform::u8remove(tmp); die(TR("write failed: %s", "書き出しに失敗しました: %s"), A.out.c_str()); }
    if (!A.series.empty() && !write_state(A.state, A.series, A.cfg.seq)) {
      splog_platform::u8remove(tmp);
      die(TR("cannot update the series state file %s; nothing was written", "連番の状態ファイル %s を更新できません。何も書いていません"), A.state.c_str());
    }
    if (!splog_platform::u8replace(tmp, A.out)) {
      splog_platform::u8remove(tmp);
      if (!A.series.empty()) die(TR("cannot rename %s -> %s (series number %llu is now used: it will show as missing)", "名前を変えられません: %s → %s（連番 %llu は使用済みになり、欠番として残ります）"),
                                 tmp.c_str(), A.out.c_str(), static_cast<unsigned long long>(A.cfg.seq));
      die(TR("cannot rename %s -> %s", "名前を変えられません: %s → %s"), tmp.c_str(), A.out.c_str());
    }
  } else {
    std::fflush(stdout);
    if (!ok) die("%s", TR("write failed", "書き出しに失敗しました"));
    commit_series();
  }
  // ---- report (to stderr if the output is stdout)
  if (A.quiet) return 0;
  FILE* rep = A.out == "-" ? stderr : stdout;
  std::fprintf(rep, "%" PRIu64 " points, %llu anomalies, %llu bytes\n", npts, static_cast<unsigned long long>(enc.anomalies()),
               static_cast<unsigned long long>(enc.bytes_written()));
  static const char* srcn[] = {"unknown", "i32", "f32", "i16", "u16", "f64", "text"};
  std::fprintf(rep, TR("  stored: %s (source: %s", "  格納: %s（元: %s"), V.dt == DType::F32 ? "float32" : "int32", srcn[static_cast<int>(M.src)]);
  if (M.scale_exp) std::fprintf(rep, TR(", value = integer x 10^%d", "、値 = 整数 × 10^%d"), M.scale_exp);
  if (M.lossy) std::fprintf(rep, TR(", %" PRIu32 " values changed, largest absolute error %.3g", "、値が変わった点 %" PRIu32 "、最大の絶対誤差 %.3g"), M.lossy_count, M.max_abs_error);
  else std::fprintf(rep, "%s", TR(", lossless", "、無損失"));
  std::fprintf(rep, "%s", TR(")\n", "）\n"));
  if (M.has_start || M.has_period) {
    std::fprintf(rep, "%s", TR("  time axis:", "  時間軸:"));
    if (M.has_start) std::fprintf(rep, TR(" start %s", " 開始 %s"), splog_io::format_iso(M.start_unix_ns, M.tz_offset_min, M.tz_naive, splog_io::frac_digits_for(M.period_s, M.start_unix_ns)).c_str());
    if (M.has_period) std::fprintf(rep, TR(" period %s", " 周期 %s"), splog_io::describe_period(M.period_s).c_str());
    std::fprintf(rep, "\n");
  }
  if (with_times) {
    std::fprintf(rep, TR("  time stream: every point's time is stored (format v%d); order outliers %zu (jumped ahead %" PRIu64 ", late %" PRIu64 ", largest lateness %.6g s), backward steps %" PRIu64 "\n",
                         "  時刻列: 全点の時刻を保存（形式 v%d）。順序の外れ %zu（先走り %" PRIu64 "、遅れ %" PRIu64 "、最大の遅れ %.6g 秒）、時刻が戻った箇所 %" PRIu64 "\n"),
                 enc.version(), OS.outliers.size(), OS.k_early, static_cast<uint64_t>(OS.outliers.size()) - OS.k_early, double(OS.max_late_ns) / 1e9, OS.backward);
  }
  // Addendum 3 (R1/R3): the encode report stays as it was. Nothing about the chain or the key is printed
  // (the default key's fingerprint is printed once, when it is made); only what was asked for explicitly
  // (--series, --seal/--sign) is reported, as the version 5 seal was.
  if (enc.version() >= 6 && !A.series.empty())
    std::fprintf(rep, TR("  series %s, number %llu (state file %s)\n", "  系列 %s、連番 %llu（状態ファイル %s）\n"), A.series.c_str(), static_cast<unsigned long long>(A.cfg.seq), A.state.c_str());
  if ((A.seal || A.sign) && enc.file_sha_ready()) {
    std::fprintf(rep, A.sign ? TR("  sealed and signed (Ed25519). file SHA-256 %s\n", "  封印し、Ed25519 で署名しました。ファイルの SHA-256 %s\n")
                             : TR("  sealed. file SHA-256 %s\n", "  封印しました。ファイルの SHA-256 %s\n"), enc.file_sha_hex().c_str());
    std::fprintf(rep, "%s", TR("        Keep this value somewhere else (signature, timestamp service, ticket, Git); \"splog verify --expect\" checks the file against it.\n",
                               "        この値を別の場所（署名・タイムスタンプ・チケット・Git など）に残してください。\"splog verify --expect\" で照合できます。\n"));
  }
  if (T.ok && T.irregular && !with_times) {
    std::fprintf(rep, TR("  note: %" PRIu32 " intervals differ from the period by 1%% or more (first just before index %" PRIu64 ", interval %+.6g s%s).\n",
                         "  注意: 時刻の間隔が周期から 1%% 以上ずれた箇所が %" PRIu32 " あります（最初は index %" PRIu64 " の直前で、間隔 %+.6g 秒%s）。\n"),
                 T.irregular, T.first_irr, double(T.first_irr_gap) / 1e9, T.nonmono ? TR("; time goes backwards somewhere", "。時刻が戻る箇所があります") : "");
    if (M.first_irregular == 0)
      std::fprintf(rep, "%s", TR("        The real times at those points are recorded in the file, so the times the CLI reports are exact.\n", "        その箇所の実際の時刻をファイルに記録したので、CLI が示す時刻は正確です。\n"));
    else
      std::fprintf(rep, TR("        The real times of the first %d are recorded. From index %" PRIu64 " on, times are approximate (last recorded time + period x points).\n", "        最初の %d 箇所は実際の時刻を記録しました。index %" PRIu64 " から先の時刻は「直前の記録 + 周期 × 点数」の近似です。\n"),
                   SeriesMeta::kAnchors, M.first_irregular);
  }
  return 0;
}
