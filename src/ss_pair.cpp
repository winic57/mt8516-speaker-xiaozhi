// ss_pair.cpp —— 凭据生成与配对码编码
#include "ss_pair.h"
#include "xz_log.h"

#include <cstdio>
#include <cstring>

#include "ss_noise.h"

namespace ss_pair {
namespace {

const char kB32[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

// /dev/urandom 读 32 字节。不能用 rand()/时间戳 —— 配对 PSK 规范要求 CSPRNG。
bool random_bytes(uint8_t *out, size_t n) {
  FILE *f = fopen("/dev/urandom", "rb");
  if (!f) return false;
  size_t got = fread(out, 1, n, f);
  fclose(f);
  return got == n;
}

bool write_file(const std::string &path, const uint8_t *data, size_t n) {
  FILE *f = fopen(path.c_str(), "wb");
  if (!f) return false;
  size_t w = fwrite(data, 1, n, f);
  fclose(f);
  return w == n;
}

}  // namespace

bool load(const std::string &path, uint8_t out[32]) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return false;
  size_t n = fread(out, 1, 32, f);
  fclose(f);
  return n == 32;
}

bool load_or_create(const std::string &path, uint8_t out[32]) {
  if (load(path, out)) return true;
  if (!random_bytes(out, 32)) return false;
  if (!write_file(path, out, 32)) return false;
  xz_log::info("[pair] 已生成新凭据 %s（首次启动，配对后请勿删除）", path.c_str());
  return true;
}

bool random32(uint8_t out[32]) { return random_bytes(out, 32); }

bool save(const std::string &path, const uint8_t data[32]) {
  std::string tmp = path + ".tmp";
  if (!write_file(tmp, data, 32)) return false;
  if (rename(tmp.c_str(), path.c_str()) != 0) {
    remove(tmp.c_str());
    return false;
  }
  return true;
}

std::string base64url(const uint8_t *data, size_t len) {
  static const char kTab[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  out.reserve((len + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 3 <= len; i += 3) {
    uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                 (static_cast<uint32_t>(data[i + 1]) << 8) | data[i + 2];
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    out.push_back(kTab[(v >> 6) & 0x3F]);
    out.push_back(kTab[v & 0x3F]);
  }
  if (i < len) {
    uint32_t v = static_cast<uint32_t>(data[i]) << 16;
    bool two = (i + 1 < len);
    if (two) v |= static_cast<uint32_t>(data[i + 1]) << 8;
    out.push_back(kTab[(v >> 18) & 0x3F]);
    out.push_back(kTab[(v >> 12) & 0x3F]);
    if (two) out.push_back(kTab[(v >> 6) & 0x3F]);
  }
  return out;
}

std::string client_id_from_private(const uint8_t priv[32]) {
  uint8_t pub[32];
  if (!ss_noise::public_from_private(priv, pub)) return std::string();
  return base64url(pub, 32);
}

std::string base32_token_encode(const uint8_t *data, size_t len) {
  std::string out;
  out.reserve((len * 8 + 4) / 5);
  uint32_t buf = 0;
  int bits = 0;
  for (size_t i = 0; i < len; i++) {
    buf = (buf << 8) | data[i];
    bits += 8;
    while (bits >= 5) {
      bits -= 5;
      char c = kB32[(buf >> bits) & 0x1F];
      if (c == '2') c = '9';  // 规范要求：避免 2/Z 混淆
      out.push_back(c);
    }
  }
  if (bits > 0) {
    char c = kB32[(buf << (5 - bits)) & 0x1F];
    if (c == '2') c = '9';
    out.push_back(c);
  }
  return out;  // 不带 '=' 填充
}

std::string pairing_token(const std::string &identity_path,
                          const std::string &pairing_psk_path) {
  uint8_t priv[32], psk[32];
  if (!load_or_create(identity_path, priv)) {
    xz_log::info("[pair] 身份文件不可用: %s", identity_path.c_str());
    return std::string();
  }
  if (!load_or_create(pairing_psk_path, psk)) {
    xz_log::info("[pair] 配对 PSK 不可用: %s", pairing_psk_path.c_str());
    return std::string();
  }
  // 规范：token 里装的是 **client_id 的原始 32 字节公钥**，不是 base64 字符串
  uint8_t pub[32];
  if (!ss_noise::public_from_private(priv, pub)) {
    xz_log::info("[pair] 公钥推导失败");
    return std::string();
  }
  uint8_t payload[64];
  memcpy(payload, pub, 32);
  memcpy(payload + 32, psk, 32);
  return std::string("SP:0") + base32_token_encode(payload, 64);
}

}  // namespace ss_pair
