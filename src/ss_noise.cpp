// ss_noise.cpp —— Noise_KKpsk2 握手实现（responder 侧）
//
// 依赖 noise-c 的三个原语（都是它的参考实现，已用 zig cc 验证可交叉编译）：
//   noise_cipherstate_*  → ChaCha20-Poly1305
//   noise_hashstate_*    → SHA-256（外加 reset/update/finalize 拼 HMAC）
//   noise_dhstate_*      → Curve25519
//
// 自己实现的部分（noise-c 缺 psk2 支持，见 ss_noise.h 的说明）：
//   HMAC / HKDF（Noise 要 3 输出，noise-c 的 hkdf 只有 2 输出）
//   SymmetricState：mix_hash / mix_key / mix_key_and_hash / encrypt_and_hash / decrypt_and_hash
//   KKpsk2 的 token 流程
//
// 对拍方法：C++ 侧直接连 MA 的 8927（Python 侧用 tools/sendspin_step2_probe.py 验证同一套密钥）。
#include "ss_noise.h"

#include <noise/protocol.h>

#include <cstdio>
#include <cstring>

namespace ss_noise {
namespace {

constexpr size_t kHashLen = 32;    // SHA-256 输出
constexpr size_t kBlockLen = 64;   // SHA-256 分组长度（HMAC 用）

// Sendspin 固定这个套件名；规范要求 server 两个套件都支持、client 至少支持一个。
// 我们选 ChaChaPoly（纯软件实现，不依赖 ARMv8 AES 扩展）。
constexpr char kProtocol[] = "Noise_KKpsk2_25519_ChaChaPoly_SHA256";

struct Ctx {
  NoiseCipherState *cs = nullptr;
  NoiseHashState *hash = nullptr;
  NoiseDHState *local = nullptr;       // 自己的静态密钥对
  NoiseDHState *remote = nullptr;      // server 的静态公钥
  NoiseDHState *eph = nullptr;         // 自己的临时密钥对
  NoiseDHState *eph_remote = nullptr;  // server 的临时公钥

  uint8_t ck[kKeyLen]{};     // chaining key
  uint8_t h[kHashLen]{};     // handshake hash
  uint8_t psk[kKeyLen]{};    // 32 字节 PSK（Sentinel 或配对 PSK）
  bool has_psk = false;      // listen 模式：init 先放全零占位，set_psk 后才为 true
  bool has_key = false;      // cipherstate 是否已装密钥
  bool split_done = false;
  bool has_fixed_eph = false;   // 调试：是否用固定临时密钥
  uint8_t fixed_eph[kKeyLen]{};
  Keys keys{};

  ~Ctx() {
    if (cs) noise_cipherstate_free(cs);
    if (hash) noise_hashstate_free(hash);
    if (local) noise_dhstate_free(local);
    if (remote) noise_dhstate_free(remote);
    if (eph) noise_dhstate_free(eph);
    if (eph_remote) noise_dhstate_free(eph_remote);
  }
};

// ---- HMAC-SHA256 ----
// noise-c 没有公开 HMAC，用它的 hashstate 原语拼（reset/update/finalize 三件套）。
void hmac(NoiseHashState *hs, const uint8_t *key, size_t key_len,
          const uint8_t *data, size_t data_len, uint8_t out[kHashLen]) {
  uint8_t k[kBlockLen] = {0};
  if (key_len > kBlockLen) {
    // 超过分组长度先哈希；注意 hash_one 会重置状态
    noise_hashstate_hash_one(hs, key, key_len, k, kHashLen);
  } else {
    memcpy(k, key, key_len);
  }

  uint8_t ipad[kBlockLen];
  uint8_t opad[kBlockLen];
  for (size_t i = 0; i < kBlockLen; i++) {
    ipad[i] = static_cast<uint8_t>(k[i] ^ 0x36);
    opad[i] = static_cast<uint8_t>(k[i] ^ 0x5c);
  }

  uint8_t inner[kHashLen];
  noise_hashstate_reset(hs);
  noise_hashstate_update(hs, ipad, kBlockLen);
  if (data_len) noise_hashstate_update(hs, data, data_len);
  noise_hashstate_finalize(hs, inner, kHashLen);

  noise_hashstate_reset(hs);
  noise_hashstate_update(hs, opad, kBlockLen);
  noise_hashstate_update(hs, inner, kHashLen);
  noise_hashstate_finalize(hs, out, kHashLen);
}

// ---- HKDF(chaining_key, ikm, n) ----
// Noise §4.2：temp = HMAC(ck, ikm)；out_i = HMAC(temp, out_{i-1} || i)
// noise-c 的 hkdf 只给 2 个输出，mix_key_and_hash 要 3 个，所以自己写。
void hkdf(NoiseHashState *hs, const uint8_t *ck, const uint8_t *ikm, size_t ikm_len,
          uint8_t *out, size_t n) {
  uint8_t temp[kHashLen];
  hmac(hs, ck, kKeyLen, ikm, ikm_len, temp);

  uint8_t prev[kHashLen];
  for (size_t i = 0; i < n; i++) {
    uint8_t buf[kHashLen + 1];
    size_t len = 0;
    if (i > 0) {
      memcpy(buf, prev, kHashLen);
      len = kHashLen;
    }
    buf[len] = static_cast<uint8_t>(i + 1);
    hmac(hs, temp, kHashLen, buf, len + 1, out + i * kHashLen);
    memcpy(prev, out + i * kHashLen, kHashLen);
  }
}

// ---- SymmetricState ----

// MixHash(data): h = HASH(h || data)
void mix_hash(Ctx *c, const uint8_t *data, size_t len) {
  noise_hashstate_reset(c->hash);
  noise_hashstate_update(c->hash, c->h, kHashLen);
  if (len) noise_hashstate_update(c->hash, data, len);
  noise_hashstate_finalize(c->hash, c->h, kHashLen);
}

// MixKey(ikm): (ck, temp_k) = HKDF(ck, ikm, 2); InitializeKey(temp_k)
void mix_key(Ctx *c, const uint8_t *ikm, size_t len) {
  uint8_t out[2 * kHashLen];
  hkdf(c->hash, c->ck, ikm, len, out, 2);
  memcpy(c->ck, out, kHashLen);
  noise_cipherstate_init_key(c->cs, out + kHashLen, kKeyLen);
  c->has_key = true;
}

// MixKeyAndHash(ikm):
//   ck, temp_h, temp_k = HKDF(ck, ikm, 3)
//   MixHash(temp_h); InitializeKey(temp_k)
// ★ 三个输出的顺序是 **ck, temp_h, temp_k**（Noise 规范 §5.2 + noiseprotocol state.py 一致）。
//   最初按 "temp_h, temp_k, ck" 取，三个值全部错位 —— 表现为 msg2 的 payload 密文全错，
//   但 msg1 却完全正常（因为 MixKey 只有两个输出 ck, temp_k，顺序没歧义）。
//   这是本次 Step 3a 最后的一个 bug，靠离线对拍逐轮比 ck 定位。
void mix_key_and_hash(Ctx *c, const uint8_t *ikm, size_t len) {
  uint8_t out[3 * kHashLen];
  hkdf(c->hash, c->ck, ikm, len, out, 3);
  memcpy(c->ck, out, kHashLen);                                       // ck     = output1
  mix_hash(c, out + kHashLen, kHashLen);                              // temp_h = output2
  noise_cipherstate_init_key(c->cs, out + 2 * kHashLen, kKeyLen);     // temp_k = output3
  c->has_key = true;
}

// EncryptAndHash(plain): ct = EncryptWithAd(h, plain); MixHash(ct)
bool encrypt_and_hash(Ctx *c, const uint8_t *pt, size_t len, std::vector<uint8_t> *out) {
  out->resize(len + (c->has_key ? kTagLen : 0));
  if (len) memcpy(out->data(), pt, len);

  if (c->has_key) {
    NoiseBuffer buf;
    buf.data = out->data();
    buf.size = len;
    buf.max_size = out->size();
    if (noise_cipherstate_encrypt_with_ad(c->cs, c->h, kHashLen, &buf) != NOISE_ERROR_NONE) {
      return false;
    }
    out->resize(buf.size);
  }
  mix_hash(c, out->data(), out->size());
  return true;
}

// DecryptAndHash(cipher): plain = DecryptWithAd(h, cipher); MixHash(cipher)
// ★ 注意 mix 的是**密文**，不是明文（Noise 规定）。
bool decrypt_and_hash(Ctx *c, const uint8_t *ct, size_t len, std::vector<uint8_t> *out) {
  if (c->has_key) {
    if (len < kTagLen) return false;
    out->resize(len);
    memcpy(out->data(), ct, len);
    NoiseBuffer buf;
    buf.data = out->data();
    buf.size = len;
    buf.max_size = len;
    if (noise_cipherstate_decrypt_with_ad(c->cs, c->h, kHashLen, &buf) != NOISE_ERROR_NONE) {
      return false;
    }
    out->resize(buf.size);
  } else {
    out->assign(ct, ct + len);
  }
  mix_hash(c, ct, len);
  return true;
}

bool dh(NoiseDHState *priv, NoiseDHState *pub, uint8_t out[kKeyLen]) {
  return noise_dhstate_calculate(priv, pub, out, kKeyLen) == NOISE_ERROR_NONE;
}

// 空输入的占位（HKDF 的 ikm 为空时不能传 nullptr 给 update）
const uint8_t kEmpty[1] = {0};

// 分步快照（只在离线对拍时打开：-DSS_NOISE_TRACE）。
// 目的：和 Python 的 noiseprotocol 逐轮比 h/ck，一眼看出"从哪一步开始分叉"。
void trace(const Ctx *c, const char *tag) {
#ifdef SS_NOISE_TRACE
  static const char kHex[] = "0123456789abcdef";
  char hx[65], cx[65];
  for (int i = 0; i < 32; i++) {
    hx[i * 2] = kHex[c->h[i] >> 4];
    hx[i * 2 + 1] = kHex[c->h[i] & 0xF];
    cx[i * 2] = kHex[c->ck[i] >> 4];
    cx[i * 2 + 1] = kHex[c->ck[i] & 0xF];
  }
  hx[64] = 0;
  cx[64] = 0;
  fprintf(stderr, "  [trace] %-14s h=%s ck=%s\n", tag, hx, cx);
#else
  (void)c;
  (void)tag;
#endif
}

}  // namespace

Handshake::~Handshake() { delete static_cast<Ctx *>(impl_); }

bool public_from_private(const uint8_t priv[kKeyLen], uint8_t pub[kKeyLen]) {
  NoiseDHState *dh = nullptr;
  if (noise_dhstate_new_by_id(&dh, NOISE_DH_CURVE25519) != NOISE_ERROR_NONE) return false;
  bool ok = noise_dhstate_set_keypair_private(dh, priv, kKeyLen) == NOISE_ERROR_NONE &&
            noise_dhstate_get_public_key(dh, pub, kKeyLen) == NOISE_ERROR_NONE;
  noise_dhstate_free(dh);
  return ok;
}

bool sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
  NoiseHashState *hs = nullptr;
  if (noise_hashstate_new_by_id(&hs, NOISE_HASH_SHA256) != NOISE_ERROR_NONE) return false;
  bool ok = noise_hashstate_hash_one(hs, data, len, out, 32) == NOISE_ERROR_NONE;
  noise_hashstate_free(hs);
  return ok;
}

bool Handshake::init(const uint8_t local_priv[kKeyLen],
                     const uint8_t remote_pub[kKeyLen],
                     const uint8_t psk[kKeyLen],
                     const uint8_t *prologue, size_t prologue_len) {
  auto *c = new Ctx();
  impl_ = c;

  if (noise_cipherstate_new_by_id(&c->cs, NOISE_CIPHER_CHACHAPOLY) != NOISE_ERROR_NONE) {
    err_ = "创建 ChaChaPoly 失败";
    return false;
  }
  if (noise_hashstate_new_by_id(&c->hash, NOISE_HASH_SHA256) != NOISE_ERROR_NONE) {
    err_ = "创建 SHA256 失败";
    return false;
  }
  for (NoiseDHState **slot : {&c->local, &c->remote, &c->eph, &c->eph_remote}) {
    if (noise_dhstate_new_by_id(slot, NOISE_DH_CURVE25519) != NOISE_ERROR_NONE) {
      err_ = "创建 Curve25519 失败";
      return false;
    }
  }

  if (noise_dhstate_set_keypair_private(c->local, local_priv, kKeyLen) != NOISE_ERROR_NONE) {
    err_ = "设置本地私钥失败";
    return false;
  }
  if (noise_dhstate_set_public_key(c->remote, remote_pub, kKeyLen) != NOISE_ERROR_NONE) {
    err_ = "设置 server 公钥失败";
    return false;
  }
  memcpy(c->psk, psk, kKeyLen);
  // listen 模式 init 时传全零占位（PSK 要等 msg1 解密后按 psk_id 才能确定）；
  // 正常传入的非零 PSK（Sentinel/长期/配对）直接视为已定。
  for (size_t i = 0; i < kKeyLen; i++) {
    if (psk[i] != 0) {
      c->has_psk = true;
      break;
    }
  }

  // InitializeSymmetric(protocol_name)：h = name（不足 32 字节右侧补 0），ck = h
  memset(c->h, 0, kHashLen);
  size_t nlen = strlen(kProtocol);
  if (nlen <= kHashLen) {
    memcpy(c->h, kProtocol, nlen);
  } else {
    noise_hashstate_reset(c->hash);
    noise_hashstate_update(c->hash, reinterpret_cast<const uint8_t *>(kProtocol), nlen);
    noise_hashstate_finalize(c->hash, c->h, kHashLen);
  }
  memcpy(c->ck, c->h, kHashLen);

  // 混入 prologue（必须是实际收发的原始字节）
  if (prologue_len) mix_hash(c, prologue, prologue_len);

  // KK 的 pre-message：先 initiator(server) 的静态公钥，再 responder(我们) 的。
  // 顺序反了 h 就不同，后面全部对不上。
  mix_hash(c, remote_pub, kKeyLen);
  uint8_t local_pub[kKeyLen];
  if (noise_dhstate_get_public_key(c->local, local_pub, kKeyLen) != NOISE_ERROR_NONE) {
    err_ = "取本地公钥失败";
    return false;
  }
  mix_hash(c, local_pub, kKeyLen);
  return true;
}

bool Handshake::read_msg1_write_msg2(const uint8_t *msg1, size_t msg1_len,
                                     std::vector<uint8_t> *msg2,
                                     std::vector<uint8_t> *msg1_plain) {
  // 合并版：connect 模式用（PSK 在 init 时已确定）。
  if (!read_msg1(msg1, msg1_len, msg1_plain)) return false;
  return write_msg2(msg2);
}

bool Handshake::read_msg1(const uint8_t *msg1, size_t msg1_len,
                          std::vector<uint8_t> *msg1_plain) {
  auto *c = static_cast<Ctx *>(impl_);
  if (!c) {
    err_ = "未初始化";
    return false;
  }
  if (!msg1 || msg1_len < kKeyLen) {
    err_ = "msg1 太短";
    return false;
  }

  // ---- 读 msg1: e, es, ss, payload ----
  const uint8_t *e_pub = msg1;  // 前 32 字节是 server 的临时公钥
  // ★★ PSK 握手的关键差异（Noise 规范 §9.2）：
  //    普通握手里 e token 只需 MixHash(e.public_key)，**PSK 模式下还要紧跟一次
  //    MixKey(e.public_key)**。漏了这一步，chaining key 就和 server 不一致，
  //    表现是"msg1 payload 解密失败"（第一次实跑就踩了这个）。
  mix_hash(c, e_pub, kKeyLen);
  mix_key(c, e_pub, kKeyLen);
  trace(c, "msg1:e");
  if (noise_dhstate_set_public_key(c->eph_remote, e_pub, kKeyLen) != NOISE_ERROR_NONE) {
    err_ = "server 临时公钥非法";
    return false;
  }

  uint8_t tmp[kKeyLen];
  if (!dh(c->local, c->eph_remote, tmp)) {
    err_ = "es 计算失败";
    return false;
  }
  mix_key(c, tmp, kKeyLen);
  trace(c, "msg1:es");

  if (!dh(c->local, c->remote, tmp)) {
    err_ = "ss 计算失败";
    return false;
  }
  mix_key(c, tmp, kKeyLen);
  trace(c, "msg1:ss");

  msg1_plain->clear();
  if (msg1_len > kKeyLen) {
    if (!decrypt_and_hash(c, msg1 + kKeyLen, msg1_len - kKeyLen, msg1_plain)) {
      err_ = "msg1 payload 解密失败（PSK 不对？prologue 不对？）";
      return false;
    }
  }
  trace(c, "msg1:done");
  return true;
}

bool Handshake::set_psk(const uint8_t psk[kKeyLen]) {
  auto *c = static_cast<Ctx *>(impl_);
  if (!c) {
    err_ = "未初始化";
    return false;
  }
  memcpy(c->psk, psk, kKeyLen);
  c->has_psk = true;
  return true;
}

bool Handshake::write_msg2(std::vector<uint8_t> *msg2) {
  auto *c = static_cast<Ctx *>(impl_);
  if (!c) {
    err_ = "未初始化";
    return false;
  }
  if (!c->has_psk) {
    err_ = "PSK 未确定（listen 模式必须先 set_psk 再 write_msg2）";
    return false;
  }

  // ---- 写 msg2: e, ee, se, psk, payload ----
  uint8_t tmp[kKeyLen];
  msg2->clear();
  if (c->has_fixed_eph) {
    // 调试对拍：用固定临时私钥，保证和 Python 侧 msg2 完全一致
    if (noise_dhstate_set_keypair_private(c->eph, c->fixed_eph, kKeyLen) != NOISE_ERROR_NONE) {
      err_ = "设置固定临时密钥失败";
      return false;
    }
  } else if (noise_dhstate_generate_keypair(c->eph) != NOISE_ERROR_NONE) {
    err_ = "生成临时密钥失败";
    return false;
  }
  uint8_t my_e[kKeyLen];
  if (noise_dhstate_get_public_key(c->eph, my_e, kKeyLen) != NOISE_ERROR_NONE) {
    err_ = "取临时公钥失败";
    return false;
  }
  msg2->insert(msg2->end(), my_e, my_e + kKeyLen);
  mix_hash(c, my_e, kKeyLen);
  mix_key(c, my_e, kKeyLen);   // PSK 模式：e 之后额外 MixKey，见上面 msg1 的说明
  trace(c, "msg2:e");

  if (!dh(c->eph, c->eph_remote, tmp)) {
    err_ = "ee 计算失败";
    return false;
  }
  mix_key(c, tmp, kKeyLen);
  trace(c, "msg2:ee");

  // ★ se = DH(initiator_static, responder_ephemeral)
  //   对 responder 就是 DH(自己的临时私钥, server 的静态公钥)。
  //   最初写成了 DH(自己静态, server 临时) —— 那是 es 的算法，不是 se，
  //   结果 ck 从这里开始和 server 分叉，msg2 的 payload 密文全部对不上
  //   （离线对拍里表现为 msg2 第 32 字节起不同）。
  if (!dh(c->eph, c->remote, tmp)) {
    err_ = "se 计算失败";
    return false;
  }
  mix_key(c, tmp, kKeyLen);
  trace(c, "msg2:se");

  // ★ psk 混入点（psk2 = 第二条消息末尾）
  mix_key_and_hash(c, c->psk, kKeyLen);
  trace(c, "msg2:psk");

  // Sendspin 规定 msg2 的 payload 是**字面两字节 `{}`**，不是空 payload
  static const uint8_t kEmptyObj[2] = {'{', '}'};
  std::vector<uint8_t> enc;
  if (!encrypt_and_hash(c, kEmptyObj, sizeof(kEmptyObj), &enc)) {
    err_ = "msg2 payload 加密失败";
    return false;
  }
  msg2->insert(msg2->end(), enc.begin(), enc.end());

  // ---- Split：responder 拿 (k2, k1) ----
  uint8_t out[2 * kHashLen];
  hkdf(c->hash, c->ck, kEmpty, 0, out, 2);
  memcpy(c->keys.recv, out, kKeyLen);              // k1 给 initiator 发、我们收
  memcpy(c->keys.send, out + kHashLen, kKeyLen);   // k2 给我们发、initiator 收
  c->split_done = true;

  finished_ = true;
  return true;
}

void Handshake::debug_set_ephemeral(const uint8_t priv[kKeyLen]) {
  auto *c = static_cast<Ctx *>(impl_);
  if (!c) return;
  memcpy(c->fixed_eph, priv, kKeyLen);
  c->has_fixed_eph = true;
}

void Handshake::debug_state(std::string *h_hex, std::string *ck_hex) const {
  auto *c = static_cast<const Ctx *>(impl_);
  if (!c) {
    h_hex->clear();
    ck_hex->clear();
    return;
  }
  static const char kHex[] = "0123456789abcdef";
  auto enc = [](const uint8_t *d, size_t n) {
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; i++) {
      out.push_back(kHex[d[i] >> 4]);
      out.push_back(kHex[d[i] & 0xF]);
    }
    return out;
  };
  *h_hex = enc(c->h, kHashLen);
  *ck_hex = enc(c->ck, kHashLen);
}

bool Handshake::split(Keys *keys) {
  auto *c = static_cast<Ctx *>(impl_);
  if (!c || !c->split_done) {
    err_ = "握手未完成";
    return false;
  }
  *keys = c->keys;
  return true;
}

// ---- Cipher（transport）----

Cipher::~Cipher() {
  if (impl_) noise_cipherstate_free(static_cast<NoiseCipherState *>(impl_));
}

void Cipher::reset() {
  if (impl_) {
    noise_cipherstate_free(static_cast<NoiseCipherState *>(impl_));
    impl_ = nullptr;
  }
}

bool Cipher::init(const uint8_t key[kKeyLen]) {
  auto *cs = static_cast<NoiseCipherState *>(impl_);
  if (!cs) {
    if (noise_cipherstate_new_by_id(&cs, NOISE_CIPHER_CHACHAPOLY) != NOISE_ERROR_NONE) {
      err_ = "创建 ChaChaPoly 失败";
      return false;
    }
    impl_ = cs;
  }
  if (noise_cipherstate_init_key(cs, key, kKeyLen) != NOISE_ERROR_NONE) {
    err_ = "装载密钥失败";
    return false;
  }
  return true;
}

bool Cipher::encrypt(uint8_t *buf, size_t *len, size_t cap) {
  auto *cs = static_cast<NoiseCipherState *>(impl_);
  if (!cs || !buf || !len) {
    err_ = "未初始化";
    return false;
  }
  if (cap < *len + kTagLen) {
    err_ = "缓冲区不足（需预留 16 字节 tag）";
    return false;
  }
  NoiseBuffer b;
  b.data = buf;
  b.size = *len;
  b.max_size = cap;
  if (noise_cipherstate_encrypt(cs, &b) != NOISE_ERROR_NONE) {
    err_ = "加密失败";
    return false;
  }
  *len = b.size;
  return true;
}

bool Cipher::decrypt(uint8_t *buf, size_t *len) {
  auto *cs = static_cast<NoiseCipherState *>(impl_);
  if (!cs || !buf || !len) {
    err_ = "未初始化";
    return false;
  }
  if (*len < kTagLen) {
    err_ = "密文太短";
    return false;
  }
  NoiseBuffer b;
  b.data = buf;
  b.size = *len;
  b.max_size = *len;
  if (noise_cipherstate_decrypt(cs, &b) != NOISE_ERROR_NONE) {
    err_ = "解密失败（密钥不对或数据损坏）";
    return false;
  }
  *len = b.size;
  return true;
}

}  // namespace ss_noise
