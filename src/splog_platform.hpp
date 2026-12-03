// splog_platform.hpp - small helpers that hide OS differences (shared by the encoder and the CLI).
// On Windows, command-line arguments and file names are handled as UTF-8 (so non-ASCII paths open).
//   - utf8_args(): re-reads the arguments as UTF-16 and converts them to UTF-8 (unchanged elsewhere)
//   - u8fopen / u8remove / u8replace / u8is_special: take UTF-8 paths (passed to _wfopen etc. on Windows)
//   - set_binary_stdout / set_binary_stdin / set_console_utf8, lang_ja / TR (message language)
//
// (日本語)
// splog_platform.hpp — OS ごとの違いを吸収する小さな部品（エンコーダと CLI で共有）。
// Windows では、コマンドライン引数とファイル名を UTF-8 で扱う（日本語のパスを開けるように）。
//   - utf8_args(): 引数を UTF-16 で受け取り直し、UTF-8 に変換する（Windows 以外はそのまま）
//   - u8fopen / u8remove / u8replace / u8is_special: UTF-8 のパスを受け取る（Windows は _wfopen などに渡す）
//   - set_binary_stdout / set_binary_stdin / set_console_utf8、lang_ja / TR（メッセージの言語）
#pragma once
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <sys/stat.h>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#if defined(_MSC_VER) || defined(__clang__)
#pragma comment(lib, "shell32.lib")   // CommandLineToArgvW
#endif
#endif

namespace splog_platform {

#if defined(_WIN32)
inline std::wstring widen(const std::string& s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(static_cast<size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
  return w;
}
inline std::string narrow(const wchar_t* w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 1) return std::string();
  std::string s(static_cast<size_t>(n - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
  return s;
}
#endif

// arguments held as UTF-8 (on Windows main's argv is ANSI, so re-read them as UTF-16)
struct Args {
  std::vector<std::string> store;
  std::vector<char*> ptrs;
  int argc = 0;
  char** argv = nullptr;
};
inline void utf8_args(int argc, char** argv, Args& a) {
#if defined(_WIN32)
  int n = 0;
  LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n);
  if (w) {
    for (int i = 0; i < n; ++i) a.store.push_back(narrow(w[i]));
    LocalFree(w);
  } else {
    for (int i = 0; i < argc; ++i) a.store.push_back(argv[i]);
  }
#else
  for (int i = 0; i < argc; ++i) a.store.push_back(argv[i]);
#endif
  for (auto& s : a.store) a.ptrs.push_back(&s[0]);
  a.ptrs.push_back(nullptr);
  a.argc = static_cast<int>(a.store.size());
  a.argv = a.ptrs.data();
}

inline FILE* u8fopen(const std::string& path, const char* mode) {
#if defined(_WIN32)
  return _wfopen(widen(path).c_str(), widen(mode).c_str());
#else
  return std::fopen(path.c_str(), mode);
#endif
}
inline int u8remove(const std::string& path) {
#if defined(_WIN32)
  return _wremove(widen(path).c_str());
#else
  return std::remove(path.c_str());
#endif
}
// replace to with from (even if to exists). true on success
inline bool u8replace(const std::string& from, const std::string& to) {
#if defined(_WIN32)
  return MoveFileExW(widen(from).c_str(), widen(to).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
  return std::rename(from.c_str(), to.c_str()) == 0;   // POSIX rename replaces
#endif
}
// exists and is not a regular file (device, named pipe, ...). Includes NUL
inline bool u8is_special(const std::string& path) {
#if defined(_WIN32)
  std::string up;
  for (char c : path) up += (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : c;
  if (up == "NUL" || up == "CON" || up == "\\\\.\\NUL") return true;
  struct _stat64 st;
  return _wstat64(widen(path).c_str(), &st) == 0 && (st.st_mode & _S_IFMT) != _S_IFREG;
#else
  struct stat st;
  return stat(path.c_str(), &st) == 0 && (st.st_mode & S_IFMT) != S_IFREG;
#endif
}
inline void set_binary_stdout() {
#if defined(_WIN32)
  _setmode(_fileno(stdout), _O_BINARY);
#endif
}
inline void set_binary_stdin() {
#if defined(_WIN32)
  _setmode(_fileno(stdin), _O_BINARY);
#endif
}
inline void set_console_utf8() {
#if defined(_WIN32)
  SetConsoleOutputCP(CP_UTF8);
#endif
}

// Message language. English by default; Japanese when SPLOG_LANG=ja, or when SPLOG_LANG is unset and
// the locale is Japanese (LC_ALL / LC_MESSAGES / LANG starting with "ja", or a Japanese Windows UI).
// SPLOG_LANG=en forces English. JSON output is never translated.
// メッセージの言語。既定は英語。SPLOG_LANG=ja か、未設定でロケールが日本語なら日本語。SPLOG_LANG=en で英語に固定。
inline bool lang_ja() {
  static int v = -1;
  if (v < 0) {
    auto starts_ja = [](const char* s) { return s && (s[0] == 'j' || s[0] == 'J') && (s[1] == 'a' || s[1] == 'A'); };
    const char* f = std::getenv("SPLOG_LANG");
    if (f && *f) v = starts_ja(f) ? 1 : 0;
    else {
      v = 0;
      const char* names[] = {"LC_ALL", "LC_MESSAGES", "LANG"};
      bool found = false;
      for (const char* n : names) {
        const char* e = std::getenv(n);
        if (e && *e) { v = starts_ja(e) ? 1 : 0; found = true; break; }
      }
#if defined(_WIN32)
      if (!found) v = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_JAPANESE ? 1 : 0;
#else
      (void)found;
#endif
    }
  }
  return v == 1;
}

}  // namespace splog_platform

// TR("English", "日本語"): pick the message for the current language. Both arms are literals, so
// printf-format checking still covers them.
#define TR(en, ja) (splog_platform::lang_ja() ? (ja) : (en))
