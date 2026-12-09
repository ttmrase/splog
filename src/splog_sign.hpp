// splog_sign.hpp - Ed25519 keys and signatures for format v6 (keygen, encode --sign, verify --verify-key).
// Uses Monocypher 4.0.2 (third_party/monocypher, CC0-1.0 / BSD-2-Clause), Ed25519 as in RFC 8032 (SHA-512).
// Key files are text: a first line naming the kind, then 64 hex digits.
//   secret: "splog-ed25519-secret-key 1" + the 32-byte seed (never printed)
//   public: "splog-ed25519-public-key 1" + the 32-byte public key
// The fingerprint written into the file header is SHA-256 of the 32-byte public key.
//
// (日本語)
// splog_sign.hpp — 形式 v6 の Ed25519 鍵と署名（keygen、encode --sign、verify --verify-key）。
// Monocypher 4.0.2（third_party/monocypher、CC0-1.0 / BSD-2-Clause）の Ed25519（RFC 8032、SHA-512）を使う。
// 鍵ファイルはテキスト: 1 行目が種類、2 行目が 64 桁の 16 進（秘密鍵は 32 バイトの seed で、画面には出さない）。
// ファイルヘッダに書く指紋は、32 バイトの公開鍵の SHA-256。
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "monocypher-ed25519.h"
#include "monocypher.h"
#include "splog_platform.hpp"
#include "splog_sha256.hpp"

namespace splog_sign {

constexpr const char* kSecretTag = "splog-ed25519-secret-key 1";
constexpr const char* kPublicTag = "splog-ed25519-public-key 1";

inline std::string hex(const uint8_t* p, size_t n) {
  static const char* x = "0123456789abcdef";
  std::string s(2 * n, '0');
  for (size_t i = 0; i < n; ++i) { s[2 * i] = x[p[i] >> 4]; s[2 * i + 1] = x[p[i] & 15]; }
  return s;
}
inline bool unhex(const std::string& s, uint8_t* out, size_t n) {
  if (s.size() != 2 * n) return false;
  auto v = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i < n; ++i) {
    const int a = v(s[2 * i]), b = v(s[2 * i + 1]);
    if (a < 0 || b < 0) return false;
    out[i] = static_cast<uint8_t>(a * 16 + b);
  }
  return true;
}
inline void fingerprint(const uint8_t pk[32], uint8_t fp[32]) { splog::Sha256 h; h.update(pk, 32); h.final(fp); }

// Reads "tag\nHEX\n" (CRLF allowed). err gets a short reason.
inline bool read_key_file(const std::string& path, const char* tag, uint8_t out[32], std::string& err) {
  FILE* f = splog_platform::u8fopen(path, "rb");
  if (!f) { err = "cannot open"; return false; }
  char buf[512];
  const size_t n = std::fread(buf, 1, sizeof buf - 1, f);
  std::fclose(f);
  buf[n] = 0;
  std::string s(buf, n), l1, l2;
  crypto_wipe(buf, sizeof buf);
  struct Wipe { std::string& a; std::string& b; ~Wipe() { if (!a.empty()) crypto_wipe(&a[0], a.size()); if (!b.empty()) crypto_wipe(&b[0], b.size()); } } wipe{s, l2};
  size_t p = s.find('\n');
  if (p == std::string::npos) { err = "not a splog key file"; return false; }
  l1 = s.substr(0, p);
  size_t q = s.find('\n', p + 1);
  l2 = s.substr(p + 1, q == std::string::npos ? std::string::npos : q - p - 1);
  while (!l1.empty() && (l1.back() == '\r' || l1.back() == ' ')) l1.pop_back();
  while (!l2.empty() && (l2.back() == '\r' || l2.back() == ' ')) l2.pop_back();
  if (l1 != tag) {
    err = std::strcmp(tag, kSecretTag) == 0 && l1 == kPublicTag ? "this is a public key; --sign needs the secret key (.key)"
        : std::strcmp(tag, kPublicTag) == 0 && l1 == kSecretTag ? "this is a secret key; give the public key (.pub)"
        : "not a splog key file";
    return false;
  }
  if (!unhex(l2, out, 32)) { err = "the key is not 64 hex digits"; return false; }
  return true;
}

// Secret key ready for signing (Monocypher's 64-byte form: seed + public key)
struct SigningKey {
  uint8_t sk[64] = {};
  uint8_t pk[32] = {};
  uint8_t fp[32] = {};
  ~SigningKey() { crypto_wipe(sk, sizeof sk); }
  bool load(const std::string& path, std::string& err) {
    uint8_t seed[32];
    if (!read_key_file(path, kSecretTag, seed, err)) return false;
    crypto_ed25519_key_pair(sk, pk, seed);   // wipes seed
    fingerprint(pk, fp);
    return true;
  }
  // EncConfig::sign callback
  static bool sign_cb(void* user, const uint8_t msg[32], uint8_t sig[64]) {
    const SigningKey* k = static_cast<const SigningKey*>(user);
    crypto_ed25519_sign(sig, k->sk, msg, 32);
    return true;
  }
};

inline bool check(const uint8_t sig[64], const uint8_t pk[32], const uint8_t msg[32]) {
  return crypto_ed25519_check(sig, pk, msg, 32) == 0;
}

// Writes a new key pair: key_path (secret, 0600, must not exist) and the same name with .pub instead of .key
// (or with .pub appended). err gets a short reason.
inline std::string pub_path_for(const std::string& key_path) {
  if (key_path.size() > 4 && key_path.compare(key_path.size() - 4, 4, ".key") == 0) return key_path.substr(0, key_path.size() - 4) + ".pub";
  return key_path + ".pub";
}
inline bool create_key_pair(const std::string& kpath, std::string& err, uint8_t fp_out[32] = nullptr) {
  const std::string ppath = pub_path_for(kpath);
  if (splog_platform::u8exists(kpath) || splog_platform::u8exists(ppath)) { err = kpath + " or " + ppath + " already exists"; return false; }
  const size_t k = kpath.find_last_of("/\\");
  if (k != std::string::npos && k > 0 && !splog_platform::u8mkdirs(kpath.substr(0, k))) { err = "cannot create the folder"; return false; }
  uint8_t seed[32], sk[64], pk[32], fp[32];
  if (!splog_platform::os_random(seed, sizeof seed)) { err = "cannot get random bytes from the OS"; return false; }
  std::string sec = std::string(kSecretTag) + "\n" + hex(seed, 32) + "\n";
  crypto_ed25519_key_pair(sk, pk, seed);   // wipes seed
  crypto_wipe(sk, sizeof sk);
  fingerprint(pk, fp);
  const bool ok = splog_platform::u8write_new_private(kpath, sec);
  crypto_wipe(&sec[0], sec.size());
  if (!ok) { err = "cannot create " + kpath; return false; }
  const std::string pub = std::string(kPublicTag) + "\n" + hex(pk, 32) + "\n";
  FILE* f = splog_platform::u8fopen(ppath, "wb");
  if (!f || std::fwrite(pub.data(), 1, pub.size(), f) != pub.size() || std::fclose(f) != 0) { err = "cannot write " + ppath; return false; }
  if (fp_out) std::memcpy(fp_out, fp, 32);
  return true;
}
// The default sealer key: $SPLOG_KEY, else <config folder>/sealer.key. Empty if there is no config folder.
inline std::string default_key_path() {
  const std::string e = splog_platform::u8getenv("SPLOG_KEY");
  if (!e.empty()) return e;
  const std::string d = splog_platform::config_dir();
  return d.empty() ? std::string() : splog_platform::path_join(d, "sealer.key");
}

// splog keygen NAME: NAME.key (secret, 0600, must not exist) and NAME.pub
inline int keygen(const std::string& name) {
  const std::string kpath = name + ".key";
  std::string err;
  uint8_t fp[32];
  if (!create_key_pair(kpath, err, fp)) {
    std::fprintf(stderr, TR("%s; nothing new was written\n", "%s。新しく書いたものはありません\n"), err.c_str());
    return 2;
  }
  std::printf(TR("secret key: %s (keep it private; it is not shown)\npublic key: %s\nfingerprint: %s\n",
                 "秘密鍵: %s（他人に渡さないこと。値は表示しません）\n公開鍵: %s\n指紋: %s\n"),
              kpath.c_str(), pub_path_for(kpath).c_str(), hex(fp, 32).c_str());
  return 0;
}

}  // namespace splog_sign
