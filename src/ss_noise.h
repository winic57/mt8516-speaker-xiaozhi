// ss_noise.h —— Sendspin 的 Noise_KKpsk2 握手（我们是 responder）
//
// 为什么不用现成库
// ----------------
// noise-c 只支持 `NoisePSK` 前缀（psk0，psk 在第一条消息开头），而 Sendspin 用 **psk2**
// （psk 在第二条消息末尾）；它还缺 `mix_key_and_hash`、也不暴露 symmetricstate 内部状态。
// noise-star 有现成的 KKpsk2，但依赖 HACL* + KreML 运行时（6000 行生成代码，含 9 个
// EverCrypt 函数），为了一个握手拖进整套验证栈不划算。
//
// 所以：**crypto 原语复用 noise-c**（Curve25519 / ChaChaPoly / SHA256 都是它的参考实现，
// 已实测能用 zig cc 编过），**对称状态与 KKpsk2 流程自己写**（本文件 + .cpp 约 400 行）。
// 正确性靠两端对拍验证：Python 侧用 MA 官方库 aiosendspin（`tools/sendspin_step2_probe.py`），
// C++ 侧直接连 MA 的 8927 端口。
//
// 角色分工（最容易搞反的一点）
// --------------------------
// Sendspin 规定 **server 是 Noise initiator、client 是 responder**，
// 跟我们谁发起 WebSocket 连接无关。我们是 client ⇒ responder：
//
//   msg1（收）: e, es, ss         ← server 发
//   msg2（发）: e, ee, se, psk    ← 我们回
//
// prologue 必须是**实际收发的原始字节**：client/init 原文 || server/init 原文。
// 解析成 JSON 再重新序列化会得到不同字节 ⇒ 握手必然失败。
//
// 密钥归属
// --------
// Split() 给 initiator 的是 (k1, k2)、给 responder 的是 (k2, k1)。
// 我们是 responder ⇒ send_key = k2、recv_key = k1。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ss_noise {

constexpr size_t kKeyLen = 32;   // X25519 密钥 / PSK / chaining key 长度
constexpr size_t kTagLen = 16;   // ChaChaPoly AEAD tag

// 一次性 SHA256（用 noise-c 的 hashstate）。listen 模式下算 psk_id 用：
// psk_id = base64url( SHA256("sendspin-psk-id-v1" || psk) )，算法与 aiosendspin 的
// psk_id_for() 一致（aiosendspin/noise/keys.py）。
bool sha256(const uint8_t *data, size_t len, uint8_t out[32]);

// 从 32 字节 X25519 私钥推导公钥。client_id 就是公钥的 base64url（43 字符无 padding）。
bool public_from_private(const uint8_t priv[kKeyLen], uint8_t pub[kKeyLen]);

// 握手完成后拿到的双向 transport 密钥
struct Keys {
  uint8_t send[kKeyLen];  // 我们发（加密）
  uint8_t recv[kKeyLen];  // 我们收（解密）
};

class Handshake {
 public:
  Handshake() = default;
  ~Handshake();
  Handshake(const Handshake &) = delete;
  Handshake &operator=(const Handshake &) = delete;

  // 初始化（responder 侧）。所有指针参数都是 32 字节。
  //   local_priv       自己的 Curvet25519 私钥（公钥由它推导）
  //   remote_pub       server 的静态公钥（server/init 的 server_id 解码后）
  //   psk              32 字节（Sentinel 或配对 PSK）
  //   prologue         实际收发的 client/init 原文接 server/init 原文
  bool init(const uint8_t local_priv[kKeyLen],
            const uint8_t remote_pub[kKeyLen],
            const uint8_t psk[kKeyLen],
            const uint8_t *prologue, size_t prologue_len);

  // 处理 server 的 msg1、生成我们回的 msg2。
  //   msg1_plain  解密后的内层 payload（Sendspin 在里面放 {"psk_id":...,"psk_category":...}）
  bool read_msg1_write_msg2(const uint8_t *msg1, size_t msg1_len,
                            std::vector<uint8_t> *msg2,
                            std::vector<uint8_t> *msg1_plain);

  // ---- 三步式接口（listen 模式专用；connect 模式用上面的合并版即可）----
  // ★ 为什么必须拆开：psk_id 在 **msg1 解密后的内层 payload** 里（Noise KKpsk2 的
  //   psk 只混入 msg2，msg1 的解密不需要 PSK），所以 responder 只能在解密 msg1
  //   之后才知道该用哪把 PSK。init() 时先放占位 PSK，read_msg1 拿到 psk_id、
  //   上层匹配出真 PSK 后 set_psk()，再 write_msg2()。
  // 第一步：处理 msg1（e, es, ss + 解密内层 payload，不用 PSK）
  bool read_msg1(const uint8_t *msg1, size_t msg1_len, std::vector<uint8_t> *msg1_plain);
  // 第二步：确定 PSK（必须在 write_msg2 之前）
  bool set_psk(const uint8_t psk[kKeyLen]);
  // 第三步：生成 msg2（用 set_psk 的那把 PSK）
  bool write_msg2(std::vector<uint8_t> *msg2);

  // 握手完成后取 transport 密钥
  bool split(Keys *keys);

  bool finished() const { return finished_; }
  const char *last_error() const { return err_; }

  // 调试用：固定临时私钥。正常握手是随机的，导致 msg2 每次都不同、无法逐字节对拍；
  // 固定后就能和 Python 的 noiseprotocol 比 msg2 的每一个字节。生产路径不调用。
  void debug_set_ephemeral(const uint8_t priv[kKeyLen]);

  // 调试用：输出当前 handshake hash 与 chaining key 的 hex。
  // 与 Python 参考实现（noiseprotocol）逐轮对比时，这是唯一能精确定位"哪一步开始不一致"的手段。
  // 生产路径不调用它，但保留在正式代码里 —— 以后接新 server 出问题还得靠它。
  void debug_state(std::string *h_hex, std::string *ck_hex) const;

 private:
  void *impl_ = nullptr;   // 内部状态（不把头文件污染成 noise-c 依赖）
  bool finished_ = false;
  const char *err_ = "";
};

// 单向 transport 加解密（握手完成后用）。
// 内部维护 nonce（每加密/解密一条自增），所以**收发各用一个实例**：
//   send 用 Keys::send，recv 用 Keys::recv，绝不能混用同一个实例。
class Cipher {
 public:
  Cipher() = default;
  ~Cipher();
  Cipher(const Cipher &) = delete;
  Cipher &operator=(const Cipher &) = delete;

  bool init(const uint8_t key[kKeyLen]);

  // 原地加解密。encrypt 要求缓冲区尾部预留 kTagLen 字节；成功时 *len 更新为新长度。
  bool encrypt(uint8_t *buf, size_t *len, size_t cap);
  bool decrypt(uint8_t *buf, size_t *len);

  // 释放内部状态（重连时用）。Cipher 不可拷贝，所以不能靠"赋值一个新对象"清空。
  void reset();

  const char *last_error() const { return err_; }

 private:
  void *impl_ = nullptr;
  const char *err_ = "";
};

}  // namespace ss_noise
