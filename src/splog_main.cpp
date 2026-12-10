// splog_main.cpp - the single tool splog (every command in one executable)
//   splog encode  <in|-> <out|-> [...]   time series (CSV/TSV/raw) -> splog file (same as splog_enc)
//   splog summary <file> [...]           summary (JSON)
//   splog compare <a> <b> [...]          compare two files (JSON)
//   splog zoom    <file> [...]           values in a range (JSON / CSV)
//   splog decode  <file> [...]           write the values out (CSV / raw)
//   splog info    <file>                 show the file header only (JSON)
//   splog gui     [folder]               local web workbench (splog_gui.cpp)
//   splog version
// Links splog_enc.cpp and splog_cli.cpp built with SPLOG_EMBED.
//
// (日本語)
// splog_main.cpp — 単体ツール splog（1 つの実行ファイルにすべてのコマンド）
//   splog encode  <in|-> <out|-> [...]   時系列（CSV/TSV/raw）を splog ファイルにする（splog_enc と同じ）
//   splog summary <file> [...]           要約（JSON）
//   splog compare <a> <b> [...]          2 ファイルの比較（JSON）
//   splog zoom    <file> [...]           範囲の値（JSON / CSV）
//   splog decode  <file> [...]           値の書き出し（CSV / raw）
//   splog info    <file>                 ファイルヘッダだけを読んで表示（JSON）
//   splog version | help
// splog_enc.cpp と splog_cli.cpp を SPLOG_EMBED 付きでいっしょにリンクする。
#include "splog.hpp"
#include "splog_io.hpp"
#include "splog_platform.hpp"
#include "splog_sign.hpp"

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <string>

#ifndef SPLOG_VERSION
#define SPLOG_VERSION "0.6.0"
#endif

int splog_enc_main(int argc, char** argv);
int splog_cli_main(int argc, char** argv);
int splog_gui_main(int argc, char** argv, const char* argv0);

static void help() {
  std::printf(
      "splog %s - lossless time-series log with an anomaly index\n"
      "\n"
      "usage:\n"
      "  splog encode  <in|-> <out|->  [--format raw|csv] [--type i32|f32|i16|u16|f64] [--column C] [--time-column C]\n"
      "                                [--period 300s|360Hz] [--start ISO8601] [--unit U] [--name N] [--allow-lossy] ...\n"
      "                                [--keep-time] [--seal] [--key KEY.key] [--sign] [--series ID --state FILE] [--version 4]\n"
      "                                (format v6 by default: SHA-256 block chain and the sealer key; --version 4 writes the old format)\n"
      "  splog summary <file>          [--top-events N] [--all-blocks] [--merge-gap n] [--baseline normal.splog] [--plateaus] [--drift] ...\n"
      "  splog compare <a> <b>         [--strict] ...\n"
      "  splog zoom    <file>          (--start i --count n | --center i --window w) [--json|--csv]\n"
      "  splog decode  <file>          [--start i --count n] [--format csv|raw|raw-src] [--out path]\n"
      "  splog verify  <file>          [--expect SHA256] [--anchor RECORD] [--verify-key KEY.pub] [--tolerance 500ms] [--list N]\n"
      "  splog verify  --dir <folder>  [--verify-key KEY.pub]   (every splog file; missing / repeated series numbers)\n"
      "  splog anchor  <file>          one JSON line (file SHA-256 + seal hash) to keep outside: timestamp authority, repository, notebook\n"
      "  splog keygen  <name>          Ed25519 key pair: name.key (secret, never shown) and name.pub\n"
      "  splog info    <file>\n"
      "  splog gui     [folder]        [--port N] [--no-browser]   local workbench in the browser (127.0.0.1 only)\n"
      "  splog version\n"
      "\n"
      "%s",
      SPLOG_VERSION,
      TR("Run 'splog encode' with no arguments for all encode options.\n"
         "Output of summary/compare/zoom is JSON (schema_version 1); see docs/CLI.md.\n"
         "Messages are in English; set SPLOG_LANG=ja for Japanese.\n",
         "encode のすべてのオプションは 'splog encode' を引数なしで実行すると表示されます。\n"
         "summary / compare / zoom の出力は JSON（schema_version 1）です。docs/CLI.md を見てください。\n"
         "メッセージは日本語です。英語にするには SPLOG_LANG=en を設定してください。\n"));
}

// reads only the file header (no blocks), so it is instant even for large files
static int info(const std::string& path) {
  FILE* f = splog_platform::u8fopen(path, "rb");
  if (!f) { std::fprintf(stderr, TR("cannot open %s\n", "開けません: %s\n"), path.c_str()); return 2; }
  uint8_t h[splog::kFileHeaderMax] = {};
  size_t got = std::fread(h, 1, sizeof h, f);
  std::fseek(f, 0, SEEK_END);
  long long size = std::ftell(f);
  std::fclose(f);
  splog::FileInfo fi;
  const uint32_t hl = got >= splog::kFileHeader ? splog::file_header_len(h) : 0;
  if (!hl || got < hl || !splog::parse_file_header(h, fi)) {
    std::printf("{\"schema_version\":1,\"command\":\"info\",\"valid_header\":false}\n");
    return 1;
  }
  static const char* srcn[] = {"unknown", "i32", "f32", "i16", "u16", "f64", "text"};
  std::string o = "{\"schema_version\":1,\"command\":\"info\",\"valid_header\":true";
  char b[256];
  std::snprintf(b, sizeof b, ",\"format_version\":%d,\"dtype\":\"%s\",\"file_bytes\":%lld", fi.version,
                fi.dtype == splog::DType::F32 ? "f32" : "i32", size);
  o += b;
  if (fi.has_config) {
    std::snprintf(b, sizeof b, ",\"detector\":{\"k\":%g,\"adaptive\":%s,\"sigma0_raw\":%.9g,\"M\":%u,\"L\":%u,\"zstd_level\":%d}", fi.k,
                  fi.adaptive ? "true" : "false", fi.sigma0, fi.M, fi.L, fi.level);
    o += b;
  }
  if (fi.has_meta) {
    const splog::SeriesMeta& m = fi.meta;
    std::snprintf(b, sizeof b, ",\"source_type\":\"%s\",\"scale_exp\":%d,\"lossless\":%s", srcn[static_cast<int>(m.src)], m.scale_exp,
                  m.lossy ? "false" : "true");
    o += b;
    auto jstr = [&](const char* k, const char* v) {
      o += ",\""; o += k; o += "\":\"";
      for (const char* p = v; *p; ++p) {
        if (*p == '"' || *p == '\\') { o += '\\'; o += *p; }
        else if (static_cast<unsigned char>(*p) < 0x20) { std::snprintf(b, sizeof b, "\\u%04x", *p); o += b; }
        else o += *p;
      }
      o += "\"";
    };
    jstr("name", m.name);
    jstr("unit", m.unit);
    if (m.has_start) jstr("start", splog_io::format_iso(m.start_unix_ns, m.tz_offset_min, m.tz_naive, splog_io::frac_digits_for(m.has_period ? m.period_s : 1.0, m.start_unix_ns)).c_str());
    if (m.has_period) { std::snprintf(b, sizeof b, ",\"period_s\":%.15g", m.period_s); o += b; jstr("period", splog_io::describe_period(m.period_s).c_str()); }
    if (m.has_period) { std::snprintf(b, sizeof b, ",\"irregular_intervals\":%" PRIu32 ",\"time_jumps_recorded\":%d", m.irregular_count, m.n_anchors); o += b; }
  }
  if (fi.version >= 5) {
    std::snprintf(b, sizeof b, ",\"time_stream\":%s,\"sealed\":%s", fi.has_time_records() ? "true" : "false", fi.sealed() ? "true" : "false");
    o += b;
  }
  o += ",\"sealer\":{\"identity\":";
  o += fi.has_identity() ? "\"present\",\"public_key\":\"" + splog::Sha256::hex(fi.sealer_pk) + "\",\"public_key_fingerprint\":\"" + splog::Sha256::hex(fi.key_fp) + "\""
                         : std::string("\"absent\",\"public_key_fingerprint\":null");
  o += ",\"signature\":"; o += fi.is_signed() ? "\"not_checked\"" : "\"unsigned\"";
  o += "}";
  if (fi.version >= 6) {
    o += ",\"chain\":\"sha256\",\"signed\":"; o += fi.is_signed() ? "true" : "false";
    if (fi.has_series) {
      o += ",\"series_id\":\"";
      for (const char* p = fi.series_id; *p; ++p) {
        if (*p == '"' || *p == '\\') { o += '\\'; o += *p; }
        else if (static_cast<unsigned char>(*p) < 0x20) { std::snprintf(b, sizeof b, "\\u%04x", *p); o += b; }
        else o += *p;
      }
      std::snprintf(b, sizeof b, "\",\"series_number\":%" PRIu64, fi.seq);
      o += b;
    }
  }
  o += ",\"note\":\"header only; run 'splog summary' to read and verify the data\"}\n";
  std::fwrite(o.data(), 1, o.size(), stdout);
  return 0;
}

int main(int argc0, char** argv0) {
  splog_platform::Args ua;
  splog_platform::utf8_args(argc0, argv0, ua);   // Windows: arguments as UTF-8 (non-ASCII paths)
  const int argc = ua.argc;
  char** argv = ua.argv;
  splog_platform::set_binary_stdout();
  splog_platform::set_console_utf8();
  if (argc < 2) { help(); return 2; }
  const std::string cmd = argv[1];
  if (cmd == "encode") return splog_enc_main(argc - 1, argv + 1);
  if (cmd == "summary" || cmd == "compare" || cmd == "zoom" || cmd == "decode" || cmd == "verify" || cmd == "anchor") return splog_cli_main(argc, argv);
  if (cmd == "keygen") {
    if (argc != 3) { std::fprintf(stderr, "%s", TR("usage: splog keygen <name>   (writes name.key and name.pub)\n", "使い方: splog keygen <名前>   （名前.key と 名前.pub を書きます）\n")); return 2; }
    return splog_sign::keygen(argv[2]);
  }
  if (cmd == "gui") return splog_gui_main(argc - 1, argv + 1, argv[0]);
  if (cmd == "info" && argc == 3) return info(argv[2]);
  if (cmd == "version" || cmd == "--version" || cmd == "-V") { std::printf("splog %s (writes format v%d by default, reads v1-v%d; zstd %s)\n", SPLOG_VERSION, splog::kVersionMax, splog::kVersionMax, ZSTD_versionString()); return 0; }
  if (cmd == "help" || cmd == "--help" || cmd == "-h") { help(); return 0; }
  std::fprintf(stderr, TR("unknown command: %s\n\n", "知らないコマンドです: %s\n\n"), cmd.c_str());
  help();
  return 2;
}
