// splog_gui.cpp - "splog gui": a local web workbench served by the splog executable itself.
//   splog gui [folder] [--port N] [--no-browser]
// Binds to 127.0.0.1 only, prints a URL with a per-run random token and opens the browser.
// Every result shown in the page comes from the same executable run as a child process
// (splog encode / summary / zoom / info / verify / decode): the GUI has no judgement of its own,
// so the GUI and the CLI cannot disagree. Nothing is sent anywhere except to the local browser.
//
// (日本語)
// splog_gui.cpp — 「splog gui」: splog 本体が配信するローカルの Web 作業台。
//   splog gui [フォルダ] [--port N] [--no-browser]
// 127.0.0.1 にだけ bind し、起動ごとのランダムなトークン付き URL を表示してブラウザを開く。
// 画面に出す結果はすべて、同じ実行ファイルを子プロセスとして動かした CLI（encode / summary / zoom /
// info / verify / decode）の出力そのもの。GUI 独自の判定は持たないので、GUI と CLI は食い違わない。
// ローカルのブラウザ以外へは何も送らない。
#include "httplib.h"   // first: it includes winsock2.h before windows.h

#include "splog.hpp"
#include "splog_platform.hpp"
#include "splog_sign.hpp"
#include "splog_gui_assets.hpp"   // generated from gui/ by scripts/embed_gui.cpp

#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <shellapi.h>
#else
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
extern char** environ;
#endif

#ifndef SPLOG_VERSION
#define SPLOG_VERSION "0.0.0"
#endif

namespace {

// ------------------------------------------------------------------ small helpers
std::string json_str(const std::string& s) {
  std::string o = "\"";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') { o += '\\'; o += static_cast<char>(c); }
    else if (c == '\n') o += "\\n";
    else if (c == '\r') o += "\\r";
    else if (c == '\t') o += "\\t";
    else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
    else o += static_cast<char>(c);
  }
  return o + "\"";
}

bool read_file(const std::string& path, std::string& out, size_t max = SIZE_MAX) {
  FILE* f = splog_platform::u8fopen(path, "rb");
  if (!f) return false;
  out.clear();
  char buf[65536];
  size_t n;
  while (out.size() < max && (n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, std::min(n, max - out.size()));
  std::fclose(f);
  return true;
}

struct FileStat { bool ok = false; long long size = 0; long long mtime = 0; };
FileStat stat_file(const std::string& path) {
  FileStat s;
#if defined(_WIN32)
  struct _stat64 st;
  if (_wstat64(splog_platform::widen(path).c_str(), &st) == 0 && (st.st_mode & _S_IFREG)) { s.ok = true; s.size = st.st_size; s.mtime = st.st_mtime; }
#else
  struct stat st;
  if (::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode)) { s.ok = true; s.size = st.st_size; s.mtime = st.st_mtime; }
#endif
  return s;
}

bool is_dir(const std::string& path) {
#if defined(_WIN32)
  const DWORD a = GetFileAttributesW(splog_platform::widen(path).c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
  struct stat st;
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

std::string absolute(const std::string& p) {
#if defined(_WIN32)
  wchar_t buf[4096];
  const DWORD n = GetFullPathNameW(splog_platform::widen(p).c_str(), 4096, buf, nullptr);
  return n > 0 && n < 4096 ? splog_platform::narrow(buf) : p;
#else
  char buf[4096];
  return ::realpath(p.c_str(), buf) ? std::string(buf) : p;
#endif
}

// A plain file name: no folder parts, nothing hidden, no control characters
bool plain_name(const std::string& n) {
  if (n.empty() || n.size() > 255 || n[0] == '.') return false;
  for (unsigned char c : n) if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') return false;
  return true;
}

bool ends_with_ci(const std::string& s, const char* suf) {
  const size_t k = std::strlen(suf);
  if (s.size() < k) return false;
  for (size_t i = 0; i < k; ++i) if (std::tolower(static_cast<unsigned char>(s[s.size() - k + i])) != suf[i]) return false;
  return true;
}
bool is_splog_name(const std::string& n) { return ends_with_ci(n, ".splg") || ends_with_ci(n, ".splog"); }

std::string random_hex(size_t bytes) {
  std::vector<uint8_t> b(bytes);
  if (!splog_platform::os_random(b.data(), b.size())) {
    // OS random is always there in practice; fall back to the clock rather than refuse to start
    uint64_t t = static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count());
    for (size_t i = 0; i < bytes; ++i) { t = t * 6364136223846793005ULL + 1442695040888963407ULL; b[i] = static_cast<uint8_t>(t >> 56); }
  }
  return splog_sign::hex(b.data(), b.size());
}

bool all_digits(const std::string& s, size_t maxlen = 18) {
  if (s.empty() || s.size() > maxlen) return false;
  for (char c : s) if (c < '0' || c > '9') return false;
  return true;
}
bool hex64(const std::string& s) {
  if (s.size() != 64) return false;
  for (char c : s) if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
  return true;
}

// ------------------------------------------------------------------ the executable itself, run as a child
std::string self_path(const char* argv0) {
#if defined(_WIN32)
  wchar_t buf[32768];
  const DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
  if (n > 0 && n < 32768) return splog_platform::narrow(buf);
#elif defined(__APPLE__)
  char buf[4096];
  uint32_t sz = sizeof buf;
  if (_NSGetExecutablePath(buf, &sz) == 0) return absolute(buf);
#else
  char buf[4096];
  const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
  if (n > 0) { buf[n] = 0; return buf; }
#endif
  return absolute(argv0);
}

std::string make_temp_dir() {
#if defined(_WIN32)
  wchar_t tp[MAX_PATH + 1];
  const DWORD n = GetTempPathW(MAX_PATH + 1, tp);
  const std::string base = n ? splog_platform::narrow(tp) : std::string(".\\");
  for (int i = 0; i < 16; ++i) {
    const std::string d = splog_platform::path_join(base, "splog-gui-" + random_hex(6));
    if (CreateDirectoryW(splog_platform::widen(d).c_str(), nullptr)) return d;
  }
  return "";
#else
  const char* t = std::getenv("TMPDIR");
  std::string tmpl = std::string(t && *t ? t : "/tmp") + "/splog-gui-XXXXXX";
  std::vector<char> b(tmpl.begin(), tmpl.end());
  b.push_back(0);
  return ::mkdtemp(b.data()) ? std::string(b.data()) : std::string();
#endif
}

bool make_dir(const std::string& d) {
#if defined(_WIN32)
  return CreateDirectoryW(splog_platform::widen(d).c_str(), nullptr) != 0;
#else
  return ::mkdir(d.c_str(), 0700) == 0;
#endif
}
void remove_dir(const std::string& d) {
#if defined(_WIN32)
  RemoveDirectoryW(splog_platform::widen(d).c_str());
#else
  ::rmdir(d.c_str());
#endif
}
// Removes the files directly in d (we never create deeper folders inside one), then d
void remove_tree(const std::string& d) {
  std::vector<std::string> names;
  if (splog_platform::list_files(d, names))
    for (const auto& n : names) splog_platform::u8remove(splog_platform::path_join(d, n));
  // one level of sub-folders (verify --dir copies)
#if defined(_WIN32)
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(splog_platform::widen(d + "\\*").c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      const std::string n = splog_platform::narrow(fd.cFileName);
      if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && n != "." && n != "..") {
        const std::string sub = splog_platform::path_join(d, n);
        std::vector<std::string> sn;
        if (splog_platform::list_files(sub, sn)) for (const auto& x : sn) splog_platform::u8remove(splog_platform::path_join(sub, x));
        remove_dir(sub);
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
#else
  if (DIR* dd = ::opendir(d.c_str())) {
    while (dirent* e = ::readdir(dd)) {
      const std::string n = e->d_name;
      if (n == "." || n == "..") continue;
      const std::string sub = d + "/" + n;
      if (is_dir(sub)) {
        std::vector<std::string> sn;
        if (splog_platform::list_files(sub, sn)) for (const auto& x : sn) splog_platform::u8remove(splog_platform::path_join(sub, x));
        remove_dir(sub);
      }
    }
    ::closedir(dd);
  }
#endif
  remove_dir(d);
}

#if defined(_WIN32)
// Quotes one argument the way CommandLineToArgvW reads it back
std::wstring win_quote(const std::wstring& a) {
  if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
  std::wstring o = L"\"";
  for (size_t i = 0;; ++i) {
    size_t bs = 0;
    while (i < a.size() && a[i] == L'\\') { ++i; ++bs; }
    if (i == a.size()) { o.append(bs * 2, L'\\'); break; }
    if (a[i] == L'"') { o.append(bs * 2 + 1, L'\\'); o += L'"'; }
    else { o.append(bs, L'\\'); o += a[i]; }
  }
  return o + L"\"";
}
#endif

struct RunResult { int code = -1; std::string out, err; };

class Runner {
 public:
  std::string exe, tmp;
  std::atomic<uint64_t> seq{0};

  std::string tmp_name(const char* stem, const char* ext) { return splog_platform::path_join(tmp, std::string(stem) + std::to_string(++seq) + ext); }

  // Runs `exe args...` with stdout and stderr in temporary files, waits, returns both and the exit code.
  RunResult run(const std::vector<std::string>& args) {
    RunResult r;
    const std::string fo = tmp_name("run", ".out"), fe = tmp_name("run", ".err");
#if defined(_WIN32)
    std::wstring cmd = win_quote(splog_platform::widen(exe));
    for (const auto& a : args) { cmd += L' '; cmd += win_quote(splog_platform::widen(a)); }
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE ho = CreateFileW(splog_platform::widen(fo).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    HANDLE he = CreateFileW(splog_platform::widen(fe).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    HANDLE hi = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = hi; si.hStdOutput = ho; si.hStdError = he;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> cl(cmd.begin(), cmd.end());
    cl.push_back(0);
    const BOOL ok = ho != INVALID_HANDLE_VALUE && he != INVALID_HANDLE_VALUE &&
                    CreateProcessW(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    if (ho != INVALID_HANDLE_VALUE) CloseHandle(ho);
    if (he != INVALID_HANDLE_VALUE) CloseHandle(he);
    if (hi != INVALID_HANDLE_VALUE) CloseHandle(hi);
    if (ok) {
      WaitForSingleObject(pi.hProcess, INFINITE);
      DWORD code = 1;
      GetExitCodeProcess(pi.hProcess, &code);
      r.code = static_cast<int>(code);
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
    } else {
      r.err = "cannot start " + exe;
    }
#else
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, fo.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_addopen(&fa, 2, fe.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    std::vector<char*> av;
    av.push_back(const_cast<char*>(exe.c_str()));
    for (const auto& a : args) av.push_back(const_cast<char*>(a.c_str()));
    av.push_back(nullptr);
    pid_t pid;
    const int rc = posix_spawn(&pid, exe.c_str(), &fa, nullptr, av.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc == 0) {
      int st = 0;
      while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
      r.code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
    } else {
      r.err = "cannot start " + exe + ": " + std::strerror(rc);
    }
#endif
    std::string e;
    read_file(fo, r.out);
    if (read_file(fe, e)) r.err += e;
    splog_platform::u8remove(fo);
    splog_platform::u8remove(fe);
    return r;
  }
};

// JSON envelope: {"exit":N,"stderr":"...","result":<stdout if it is a JSON document, else null>, ...extra}
std::string envelope(const RunResult& r, const std::string& extra = "") {
  size_t a = 0;
  while (a < r.out.size() && std::isspace(static_cast<unsigned char>(r.out[a]))) ++a;
  size_t b = r.out.size();
  while (b > a && std::isspace(static_cast<unsigned char>(r.out[b - 1]))) --b;
  const bool js = b > a && r.out[a] == '{' && r.out[b - 1] == '}';
  std::string o = "{\"exit\":" + std::to_string(r.code) + ",\"stderr\":" + json_str(r.err) + ",\"result\":";
  o += js ? r.out.substr(a, b - a) : std::string("null");
  if (!js && b > a) o += ",\"stdout\":" + json_str(r.out.substr(a, b - a));
  return o + extra + "}";
}

// ------------------------------------------------------------------ server state
struct Upload { std::string path, name; long long size = 0; };

struct Gui {
  std::string workdir, token;
  int port = 0;
  Runner run;
  std::mutex mu;
  std::map<std::string, Upload> uploads;   // id -> temp file
  std::map<std::string, std::string> cache;   // command line + file stamp -> envelope (summary, info)

  std::string work_path(const std::string& name) const { return splog_platform::path_join(workdir, name); }

  // A free output name in the work folder: "stem.splg", then "stem (2).splg", ...
  std::string free_output_name(const std::string& source_name) {
    std::string stem = source_name;
    const size_t slash = stem.find_last_of("/\\");
    if (slash != std::string::npos) stem = stem.substr(slash + 1);
    const size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos && dot > 0) stem = stem.substr(0, dot);
    std::string clean;
    for (unsigned char c : stem) clean += (c < 0x20 || std::strchr("/\\:*?\"<>|", c)) ? '_' : static_cast<char>(c);
    while (!clean.empty() && clean[0] == '.') clean.erase(0, 1);
    if (clean.empty()) clean = "data";
    for (int i = 1; i < 100000; ++i) {
      const std::string n = clean + (i == 1 ? std::string() : " (" + std::to_string(i) + ")") + ".splg";
      if (!splog_platform::u8exists(work_path(n))) return n;
    }
    return "";
  }

  bool get_upload(const std::string& id, Upload& u) {
    std::lock_guard<std::mutex> g(mu);
    auto it = uploads.find(id);
    if (it == uploads.end()) return false;
    u = it->second;
    return true;
  }

  // Runs a read-only command on a work-folder file, cached by the file's size and time
  std::string cached_run(const std::vector<std::string>& args, const std::string& path, const std::string& extra_stamp = "") {
    const FileStat s = stat_file(path);
    std::string key;
    for (const auto& a : args) { key += a; key += '\x1f'; }
    key += std::to_string(s.size) + ":" + std::to_string(s.mtime) + extra_stamp;
    {
      std::lock_guard<std::mutex> g(mu);
      auto it = cache.find(key);
      if (it != cache.end()) return it->second;
    }
    const std::string env = envelope(run.run(args));
    std::lock_guard<std::mutex> g(mu);
    if (cache.size() > 2000) cache.clear();
    cache[key] = env;
    return env;
  }
};

Gui* g_gui = nullptr;
httplib::Server* g_server = nullptr;

void on_signal(int) {
  if (g_server) g_server->stop();
}

void open_browser(const std::string& url) {
#if defined(_WIN32)
  ShellExecuteW(nullptr, L"open", splog_platform::widen(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
#if defined(__APPLE__)
  const char* opener = "open";
#else
  const char* opener = "xdg-open";
#endif
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
  char* av[] = {const_cast<char*>(opener), const_cast<char*>(url.c_str()), nullptr};
  pid_t pid;
  if (posix_spawnp(&pid, opener, &fa, nullptr, av, environ) == 0) {
    // reap it in the background so it does not stay a zombie
    std::thread([pid] { int st; ::waitpid(pid, &st, 0); }).detach();
  }
  posix_spawn_file_actions_destroy(&fa);
#endif
}

void send_json(httplib::Response& res, const std::string& body, int status = 200) {
  res.status = status;
  res.set_header("Cache-Control", "no-store");
  res.set_content(body, "application/json; charset=utf-8");
}
void send_error(httplib::Response& res, int status, const std::string& msg) {
  send_json(res, "{\"error\":" + json_str(msg) + "}", status);
}

std::string param(const httplib::Request& req, const char* k) { return req.has_param(k) ? req.get_param_value(k) : std::string(); }
bool flag(const httplib::Request& req, const char* k) { const std::string v = param(req, k); return v == "1" || v == "true"; }

// A work-folder splog file named by the request (plain name, exists)
bool work_file(const httplib::Request& req, httplib::Response& res, const char* key, std::string& path, std::string* name_out = nullptr) {
  const std::string n = param(req, key);
  if (!plain_name(n) || !is_splog_name(n)) { send_error(res, 400, "bad file name"); return false; }
  path = g_gui->work_path(n);
  if (!stat_file(path).ok) { send_error(res, 404, "no such file in the work folder: " + n); return false; }
  if (name_out) *name_out = n;
  return true;
}

void serve_asset(httplib::Response& res, const unsigned char* data, size_t n, const char* type) {
  res.set_header("Cache-Control", "no-store");
  res.set_header("X-Content-Type-Options", "nosniff");
  res.set_content(reinterpret_cast<const char*>(data), n, type);
}

void setup_routes(httplib::Server& svr) {
  Gui& G = *g_gui;

  // Every request: the Host must be ours (no DNS rebinding); /api and downloads need the token.
  svr.set_pre_routing_handler([&G](const httplib::Request& req, httplib::Response& res) {
    const std::string host = req.get_header_value("Host");
    const std::string p = std::to_string(G.port);
    if (host != "127.0.0.1:" + p && host != "localhost:" + p) {
      res.status = 403;
      res.set_content("forbidden host", "text/plain");
      return httplib::Server::HandlerResponse::Handled;
    }
    const bool needs_token = req.path.rfind("/api/", 0) == 0 || req.path == "/";
    if (needs_token) {
      const std::string t = req.has_header("X-Splog-Token") ? req.get_header_value("X-Splog-Token") : param(req, "t");
      if (t != G.token) {
        res.status = 403;
        if (req.path == "/")
          res.set_content(TR("splog gui: open the address printed in the terminal (it carries the access token).\n",
                             "splog gui: 端末に表示されたアドレス（アクセス用トークン付き）を開いてください。\n"),
                          "text/plain; charset=utf-8");
        else
          res.set_content("{\"error\":\"bad token\"}", "application/json");
        return httplib::Server::HandlerResponse::Handled;
      }
    }
    res.set_header("Referrer-Policy", "no-referrer");
    return httplib::Server::HandlerResponse::Unhandled;
  });

  svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
    res.set_header("Content-Security-Policy", "default-src 'self'; img-src 'self' data:; style-src 'self'; script-src 'self'; connect-src 'self'");
    serve_asset(res, splog_gui_assets::index_html, sizeof splog_gui_assets::index_html, "text/html; charset=utf-8");
  });
  svr.Get("/app.js", [](const httplib::Request&, httplib::Response& res) {
    serve_asset(res, splog_gui_assets::app_js, sizeof splog_gui_assets::app_js, "text/javascript; charset=utf-8");
  });
  svr.Get("/app.css", [](const httplib::Request&, httplib::Response& res) {
    serve_asset(res, splog_gui_assets::app_css, sizeof splog_gui_assets::app_css, "text/css; charset=utf-8");
  });

  svr.Get("/api/state", [&G](const httplib::Request&, httplib::Response& res) {
    send_json(res, std::string("{\"version\":\"") + SPLOG_VERSION + "\",\"workdir\":" + json_str(G.workdir) +
                       ",\"lang\":\"" + (splog_platform::lang_ja() ? "ja" : "en") + "\"}");
  });

  // G6: the default sealer key's fingerprint (read from the .pub; the secret key is never opened)
  svr.Get("/api/settings", [](const httplib::Request&, httplib::Response& res) {
    const std::string kp = splog_sign::default_key_path();
    std::string o = "{\"default_key\":" + json_str(kp);
    if (kp.empty()) { send_json(res, o + ",\"exists\":false}"); return; }
    const std::string pub = splog_sign::pub_path_for(kp);
    uint8_t pk[32], fp[32];
    std::string err;
    if (splog_platform::u8exists(pub) && splog_sign::read_key_file(pub, splog_sign::kPublicTag, pk, err)) {
      splog_sign::fingerprint(pk, fp);
      o += ",\"exists\":true,\"public_key_file\":" + json_str(pub) + ",\"fingerprint\":\"" + splog_sign::hex(fp, 32) + "\"}";
    } else {
      o += ",\"exists\":" + std::string(splog_platform::u8exists(kp) ? "true" : "false") + ",\"public_key_file\":" + json_str(pub) + ",\"fingerprint\":null}";
    }
    send_json(res, o);
  });

  // ---- uploads (CSV for encode, splog files and keys for verify): the body is the file
  svr.Post("/api/upload", [&G](const httplib::Request& req, httplib::Response& res, const httplib::ContentReader& reader) {
    std::string name = param(req, "name");
    if (name.empty() || name.size() > 1024) { send_error(res, 400, "missing name"); return; }
    const std::string id = random_hex(8);
    const std::string path = G.run.tmp_name(("up_" + id + "_").c_str(), ".bin");
    FILE* f = splog_platform::u8fopen(path, "wb");
    if (!f) { send_error(res, 500, "cannot create a temporary file"); return; }
    long long total = 0;
    bool ok = true;
    reader([&](const char* data, size_t n) {
      if (std::fwrite(data, 1, n, f) != n) { ok = false; return false; }
      total += static_cast<long long>(n);
      return true;
    });
    if (std::fclose(f) != 0) ok = false;
    if (!ok) { splog_platform::u8remove(path); send_error(res, 500, "cannot write the temporary file"); return; }
    {
      std::lock_guard<std::mutex> g(G.mu);
      G.uploads[id] = Upload{path, name, total};
    }
    send_json(res, "{\"id\":\"" + id + "\",\"size\":" + std::to_string(total) + "}");
  });

  svr.Post("/api/discard", [&G](const httplib::Request& req, httplib::Response& res) {
    const std::string id = param(req, "id");
    std::lock_guard<std::mutex> g(G.mu);
    auto it = G.uploads.find(id);
    if (it != G.uploads.end()) { splog_platform::u8remove(it->second.path); G.uploads.erase(it); }
    send_json(res, "{\"ok\":true}");
  });

  // First lines of an uploaded CSV, for the column chooser (shown as text; the page only lists the header names)
  svr.Get("/api/head", [&G](const httplib::Request& req, httplib::Response& res) {
    Upload u;
    if (!G.get_upload(param(req, "id"), u)) { send_error(res, 404, "no such upload"); return; }
    std::string s;
    read_file(u.path, s, 64 * 1024);
    size_t lines = 0, cut = s.size();
    for (size_t i = 0; i < s.size(); ++i) if (s[i] == '\n' && ++lines == 40) { cut = i + 1; break; }
    s.resize(cut);
    send_json(res, "{\"text\":" + json_str(s) + "}");
  });

  // ---- G1: encode one uploaded file into the work folder (same defaults as the CLI; options only when asked)
  svr.Post("/api/encode", [&G](const httplib::Request& req, httplib::Response& res) {
    Upload u;
    if (!G.get_upload(param(req, "id"), u)) { send_error(res, 404, "no such upload"); return; }
    std::vector<std::string> args = {"encode", u.path};
    // the CLI picks csv for .csv/.tsv/.txt by the extension; the temporary file has none, so say it
    args.push_back("--format");
    args.push_back("csv");
    const std::string col = param(req, "column"), tcol = param(req, "time_column");
    if (!col.empty()) { if (col.size() > 256) { send_error(res, 400, "bad column"); return; } args.push_back("--column"); args.push_back(col); }
    if (flag(req, "no_time")) args.push_back("--no-time");
    else if (!tcol.empty()) { if (tcol.size() > 256) { send_error(res, 400, "bad column"); return; } args.push_back("--time-column"); args.push_back(tcol); }
    if (flag(req, "allow_lossy")) args.push_back("--allow-lossy");
    if (flag(req, "allow_missing")) args.push_back("--allow-missing");
    std::string out;
    {
      std::lock_guard<std::mutex> g(G.mu);   // choose the name and reserve it under the lock
      out = G.free_output_name(u.name);
      if (out.empty()) { send_error(res, 500, "no free output name"); return; }
      FILE* f = splog_platform::u8fopen(G.work_path(out), "wb");   // placeholder so a parallel encode picks another name
      if (f) std::fclose(f);
    }
    // encode writes to a temporary name and renames, so a failure leaves nothing behind
    // (in the work folder itself, so the rename never crosses file systems; names starting with '.' are not listed)
    const std::string tmp_out = G.work_path(".splog-gui-" + std::to_string(++G.run.seq) + "-" + random_hex(4) + ".tmp");
    args.insert(args.begin() + 2, tmp_out);
    RunResult r = G.run.run(args);
    std::string extra = ",\"source\":" + json_str(u.name);
    // The first encode without --key creates the default sealer key and says so once on stderr. That line is about
    // the key, so it is shown in the settings screen instead of the import screen (addendum 3, R3).
    const std::string kp = splog_sign::default_key_path();
    if (!kp.empty() && r.err.find(kp) != std::string::npos) {
      std::string kept, line;
      size_t a = 0;
      while (a < r.err.size()) {
        size_t b = r.err.find('\n', a);
        if (b == std::string::npos) b = r.err.size();
        line = r.err.substr(a, b - a);
        if (line.find(kp) == std::string::npos) { kept += line; kept += '\n'; }
        a = b + 1;
      }
      r.err = kept;
      extra += ",\"default_key_created\":true";
    }
    if (r.code == 0 && splog_platform::u8replace(tmp_out, G.work_path(out))) {
      extra += ",\"output\":" + json_str(out);
    } else {
      splog_platform::u8remove(tmp_out);
      splog_platform::u8remove(G.work_path(out));
      extra += ",\"output\":null";
    }
    std::string a;
    for (size_t i = 2; i < args.size(); ++i) if (args[i] != u.path && args[i] != tmp_out) { a += ' '; a += args[i]; }
    // the options in CLI form, for the record (paths left out)
    extra += ",\"options\":" + json_str(a);
    send_json(res, envelope(r, extra));
  });

  // ---- G2: the work folder
  svr.Get("/api/library", [&G](const httplib::Request&, httplib::Response& res) {
    std::vector<std::string> names;
    splog_platform::list_files(G.workdir, names);
    std::string o = "{\"workdir\":" + json_str(G.workdir) + ",\"files\":[";
    bool first = true;
    for (const auto& n : names) {
      if (!is_splog_name(n) || !plain_name(n)) continue;
      const FileStat s = stat_file(G.work_path(n));
      if (!s.ok || s.size == 0) continue;   // a 0-byte file is a name being reserved by a running encode
      if (!first) o += ",";
      first = false;
      o += "{\"name\":" + json_str(n) + ",\"bytes\":" + std::to_string(s.size) + ",\"mtime\":" + std::to_string(s.mtime) + "}";
    }
    send_json(res, o + "]}");
  });

  // summary / info / zoom on a work-folder file; options are whitelisted
  svr.Get("/api/summary", [&G](const httplib::Request& req, httplib::Response& res) {
    std::string path;
    if (!work_file(req, res, "f", path)) return;
    std::vector<std::string> args = {"summary", path};
    std::string stamp;
    const std::string te = param(req, "top_events");
    if (!te.empty()) { if (!all_digits(te, 5)) { send_error(res, 400, "bad top_events"); return; } args.push_back("--top-events"); args.push_back(te); }
    if (flag(req, "all_blocks")) args.push_back("--all-blocks");
    if (flag(req, "all_events")) args.push_back("--all-events");
    if (req.has_param("baseline")) {
      std::string bp;
      if (!work_file(req, res, "baseline", bp)) return;
      args.push_back("--baseline");
      args.push_back(bp);
      const FileStat bs = stat_file(bp);
      stamp = "|" + std::to_string(bs.size) + ":" + std::to_string(bs.mtime);
    }
    if (flag(req, "plateaus")) args.push_back("--plateaus");
    if (flag(req, "drift")) args.push_back("--drift");
    send_json(res, G.cached_run(args, path, stamp));
  });

  svr.Get("/api/info", [&G](const httplib::Request& req, httplib::Response& res) {
    std::string path;
    if (!work_file(req, res, "f", path)) return;
    send_json(res, G.cached_run({"info", path}, path));
  });

  svr.Get("/api/zoom", [&G](const httplib::Request& req, httplib::Response& res) {
    std::string path;
    if (!work_file(req, res, "f", path)) return;
    const std::string s = param(req, "start"), c = param(req, "count");
    if (!all_digits(s) || !all_digits(c, 7)) { send_error(res, 400, "bad range"); return; }
    send_json(res, envelope(G.run.run({"zoom", path, "--start", s, "--count", c, "--json"})));
  });

  // ---- G4: decode to CSV, sent as a download (whole file or a range)
  svr.Get("/api/decode", [&G](const httplib::Request& req, httplib::Response& res) {
    std::string path, name;
    if (!work_file(req, res, "f", path, &name)) return;
    std::vector<std::string> args = {"decode", path, "--format", "csv"};
    const std::string s = param(req, "start"), c = param(req, "count");
    std::string suffix;
    if (!s.empty() || !c.empty()) {
      if (!all_digits(s) || !all_digits(c)) { send_error(res, 400, "bad range"); return; }
      args.insert(args.end(), {"--start", s, "--count", c});
      suffix = "_" + s + "-" + std::to_string(std::stoll(s) + std::stoll(c));
    }
    const std::string out = G.run.tmp_name("dec", ".csv");
    args.insert(args.end(), {"--out", out});
    const RunResult r = G.run.run(args);
    const FileStat fs = stat_file(out);
    if (!fs.ok) { send_json(res, envelope(r), 500); return; }
    std::string stem = name.substr(0, name.find_last_of('.'));
    const std::string fname = stem + suffix + ".csv";
    // RFC 5987 file name (UTF-8) plus an ASCII fallback
    std::string enc, ascii;
    for (unsigned char ch : fname) {
      if (std::isalnum(ch) || std::strchr("-._~()", ch)) { enc += static_cast<char>(ch); ascii += static_cast<char>(ch); }
      else { char b[4]; std::snprintf(b, sizeof b, "%%%02X", ch); enc += b; ascii += '_'; }
    }
    res.set_header("Content-Disposition", "attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" + enc);
    if (!r.err.empty()) {   // corrupt blocks skipped: decode reports them on stderr; pass a one-line form along
      std::string e = r.err;
      for (char& ch : e) if (ch == '\n' || ch == '\r' || static_cast<unsigned char>(ch) < 0x20) ch = ' ';
      std::string ea;
      for (unsigned char ch : e) ea += ch < 0x80 ? static_cast<char>(ch) : '?';
      res.set_header("X-Splog-Stderr", ea.substr(0, 500));
    }
    res.set_header("X-Splog-Exit", std::to_string(r.code));
    const std::string outp = out;
    struct Src { FILE* f = nullptr; };
    auto src = std::make_shared<Src>();
    src->f = splog_platform::u8fopen(outp, "rb");
    res.set_content_provider(
        static_cast<size_t>(fs.size), "text/csv; charset=utf-8",
        [src](size_t, size_t length, httplib::DataSink& sink) {   // offsets come in order: read sequentially
          if (!src->f) return false;
          std::vector<char> buf(std::min<size_t>(length, 1 << 20));
          const size_t n = std::fread(buf.data(), 1, buf.size(), src->f);
          if (n == 0) return false;
          sink.write(buf.data(), n);
          return true;
        },
        [src, outp](bool) {
          if (src->f) std::fclose(src->f);
          splog_platform::u8remove(outp);
        });
  });

  // ---- G5: verify. One file (work folder or upload), or a folder of uploads / the work folder (--dir)
  svr.Post("/api/verify", [&G](const httplib::Request& req, httplib::Response& res) {
    std::vector<std::string> args = {"verify"};
    std::string shown;
    if (req.has_param("f")) {
      std::string path;
      if (!work_file(req, res, "f", path, &shown)) return;
      args.push_back(path);
    } else {
      Upload u;
      if (!G.get_upload(param(req, "id"), u)) { send_error(res, 404, "no such upload"); return; }
      args.push_back(u.path);
      shown = u.name;
    }
    const std::string ex = param(req, "expect");
    if (!ex.empty()) { if (!hex64(ex)) { send_error(res, 400, "expect must be 64 hex digits (SHA-256)"); return; } args.push_back("--expect"); args.push_back(ex); }
    if (req.has_param("key")) {
      Upload k;
      if (!G.get_upload(param(req, "key"), k)) { send_error(res, 404, "no such key upload"); return; }
      args.push_back("--verify-key");
      args.push_back(k.path);
    }
    send_json(res, envelope(G.run.run(args), ",\"file\":" + json_str(shown)));
  });

  // ids=a,b,c (uploads, copied into one temporary folder under their own names) or workdir=1
  svr.Post("/api/verify_dir", [&G](const httplib::Request& req, httplib::Response& res) {
    std::vector<std::string> args = {"verify", "--dir"};
    std::string dir, shown;
    bool temp = false;
    std::map<std::string, std::string> names;   // temp file name -> name shown
    if (flag(req, "workdir")) {
      dir = G.workdir;
      shown = G.workdir;
    } else {
      const std::string ids = param(req, "ids");
      dir = G.run.tmp_name("vdir", "");
      if (!make_dir(dir)) { send_error(res, 500, "cannot create a temporary folder"); return; }
      temp = true;
      size_t a = 0;
      while (a <= ids.size()) {
        size_t b = ids.find(',', a);
        if (b == std::string::npos) b = ids.size();
        const std::string id = ids.substr(a, b - a);
        a = b + 1;
        if (id.empty()) continue;
        Upload u;
        if (!G.get_upload(id, u)) { remove_tree(dir); send_error(res, 404, "no such upload"); return; }
        std::string base = u.name;
        const size_t sl = base.find_last_of("/\\");
        if (sl != std::string::npos) base = base.substr(sl + 1);
        if (!plain_name(base)) base = "file_" + id + ".splg";
        std::string target = splog_platform::path_join(dir, base);
        for (int i = 2; splog_platform::u8exists(target); ++i) target = splog_platform::path_join(dir, std::to_string(i) + "_" + base);
        std::string data;
        if (!read_file(u.path, data)) { remove_tree(dir); send_error(res, 500, "cannot read an upload"); return; }
        FILE* f = splog_platform::u8fopen(target, "wb");
        if (!f || std::fwrite(data.data(), 1, data.size(), f) != data.size()) { if (f) std::fclose(f); remove_tree(dir); send_error(res, 500, "cannot copy an upload"); return; }
        std::fclose(f);
        names[target] = u.name;
      }
      shown = "";
    }
    args.push_back(dir);
    if (req.has_param("key")) {
      Upload k;
      if (!G.get_upload(param(req, "key"), k)) { if (temp) remove_tree(dir); send_error(res, 404, "no such key upload"); return; }
      args.push_back("--verify-key");
      args.push_back(k.path);
    }
    const RunResult r = G.run.run(args);
    std::string extra = ",\"folder\":" + json_str(shown) + ",\"temp_folder\":" + json_str(temp ? dir : "") + ",\"names\":{";
    bool first = true;
    for (const auto& kv : names) {
      if (!first) extra += ",";
      first = false;
      extra += json_str(kv.first) + ":" + json_str(kv.second);
    }
    extra += "}";
    if (temp) remove_tree(dir);
    send_json(res, envelope(r, extra));
  });
}

void usage() {
  std::fprintf(stderr, "%s",
               TR("usage: splog gui [folder] [--port N] [--no-browser]\n"
                  "  Serves a local workbench on 127.0.0.1 and opens it in the browser. folder: the work folder\n"
                  "  (default: the current folder); encoded files are written there. Nothing leaves this computer.\n",
                  "使い方: splog gui [フォルダ] [--port N] [--no-browser]\n"
                  "  127.0.0.1 でローカルの作業台を配信し、ブラウザで開きます。フォルダ: 作業フォルダ\n"
                  "  （省略時はカレントフォルダ）。encode したファイルはここに書きます。外部へは何も送りません。\n"));
}

}  // namespace

int splog_gui_main(int argc, char** argv, const char* argv0) {
  std::string folder = ".";
  int port = 0;
  bool browser = true, folder_set = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--port" && i + 1 < argc) {
      const std::string v = argv[++i];
      if (!all_digits(v, 5) || std::stoi(v) > 65535) { usage(); return 2; }
      port = std::stoi(v);
    } else if (a == "--no-browser") browser = false;
    else if (a == "-h" || a == "--help") { usage(); return 0; }
    else if (!a.empty() && a[0] != '-' && !folder_set) { folder = a; folder_set = true; }
    else { usage(); return 2; }
  }
  if (!is_dir(folder)) { std::fprintf(stderr, TR("not a folder: %s\n", "フォルダではありません: %s\n"), folder.c_str()); return 2; }

  Gui G;
  G.workdir = absolute(folder);
  G.token = random_hex(16);
  G.run.exe = self_path(argv0);
  G.run.tmp = make_temp_dir();
  if (G.run.tmp.empty()) { std::fprintf(stderr, "%s", TR("cannot create a temporary folder\n", "一時フォルダを作れません\n")); return 2; }
  g_gui = &G;

  httplib::Server svr;
  g_server = &svr;
  svr.set_payload_max_length(static_cast<size_t>(64) << 30);   // uploads of big CSV files (streamed to disk)
  svr.set_read_timeout(300, 0);
  svr.set_write_timeout(300, 0);
  setup_routes(svr);

  if (port == 0) port = svr.bind_to_any_port("127.0.0.1");
  else if (!svr.bind_to_port("127.0.0.1", port)) port = -1;
  if (port <= 0) {
    std::fprintf(stderr, TR("cannot listen on 127.0.0.1:%d\n", "127.0.0.1:%d で待ち受けできません\n"), port);
    remove_tree(G.run.tmp);
    return 2;
  }
  G.port = port;
  const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/?t=" + G.token;
  std::printf(TR("splog gui %s\n  work folder: %s\n  open: %s\n  (local only; press Ctrl+C to stop)\n",
                 "splog gui %s\n  作業フォルダ: %s\n  開く: %s\n  （このPCの中だけ。止めるには Ctrl+C）\n"),
              SPLOG_VERSION, G.workdir.c_str(), url.c_str());
  std::fflush(stdout);
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  if (browser) open_browser(url);
  svr.listen_after_bind();
  {
    std::lock_guard<std::mutex> g(G.mu);
    for (auto& kv : G.uploads) splog_platform::u8remove(kv.second.path);
    G.uploads.clear();
  }
  remove_tree(G.run.tmp);
  g_server = nullptr;
  g_gui = nullptr;
  return 0;
}
