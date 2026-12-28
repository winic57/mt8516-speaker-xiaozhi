// ss_proto.h —— Sendspin 协议状态机（连接 + Noise 握手 + hello/activate）
//
// 覆盖的阶段
// ---------
//   WebSocket 连接 → client/init → server/init → noise msg1/msg2 → 密封通道
//   → server/hello → client/hello → server/activate
// 之后的消息（stream/start、player 状态等）由 Step 3c 的 ss_player 处理。
//
// 两个容易搞混的点（都是实测踩过的）
// -------------------------------
// 1. **所有 Sendspin 连接都必须 Noise 加密**。明文发 client/hello 会被 server 直接
//    close(1000)。握手前四步是明文 text 帧，之后全部是加密的 binary 帧。
// 2. 加密帧的明文**首字节是消息类型**：0 = JSON，1 = 分片，4~7 = player 角色数据。
//    只处理 0 的帧日志里会看到别的类型 —— 那是正常的（比如 stream/start 走 player 通道）。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "ss_noise.h"
#include "ss_ws.h"

namespace ss_proto {

struct Config {
  const char *host = nullptr;
  int port = 8927;
  std::string path = "/sendspin";
  uint8_t client_priv[ss_noise::kKeyLen]{};  // 32 字节 X25519 私钥（持久化）
  uint8_t psk[ss_noise::kKeyLen]{};          // Sentinel 或配对后的长期 PSK
  // ---- listen 模式专用：按 MA 发来的 psk_id 匹配本地 PSK ----
  // MA 是 Noise initiator，msg1 里带 psk_id；设备（responder）必须用对应的那把 PSK。
  // 上层把全部候选（长期 PSK / 配对 PSK / Sentinel）填进来，握手时逐个算
  // psk_id = base64url(SHA256("sendspin-psk-id-v1"||key)) 去匹配。
  struct PskEntry {
    uint8_t key[ss_noise::kKeyLen]{};
    const char *label = "";  // 日志用（"长期PSK"/"配对PSK"/"Sentinel"）
  };
  std::vector<PskEntry> psk_entries;
  std::string client_name = "X1 Voice Assistant";
  std::string product_name = "X1";
  std::string manufacturer = "DIY";
  std::string software_version = "0.0.0";
  // 音频格式：设备 ALSA 是 44100/2ch/S32，所以只声明 PCM 44100/16bit，
  // 实测 MA 会按客户端声明的格式重采样后发送（不需要我们做 48k→44.1k）
  int sample_rate = 44100;
  int channels = 2;
  int bit_depth = 16;
  // 客户端"还没播的音频"字节上限（规范：compressed audio messages not yet played）。
  // MA 会按这个值把发送提前量灌满：原来给 2 秒 → 实测 lead 1.94 秒，
  // 按播放要等 2 秒才出声、暂停也有 2 秒尾巴。给 0.5 秒后 lead 跟着降。
  int buffer_capacity = 44100 * 2 * 2 / 2;  // 0.5 秒 @16bit/2ch/44.1k = 88200 字节
};

struct ServerInfo {
  std::string server_id;
  std::string name;
  std::vector<std::string> languages;
  bool pcm = false;
  bool flac = false;
  bool opus = false;
};

class Session {
 public:
  Session() = default;
  ~Session();
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;

  // 全同步：连接 + Noise + hello + activate。返回 true 表示已拿到 server/activate。
  bool connect(const Config &cfg);

  // listen 模式：fd 是已经 accept() 的 TCP 连接（MA 反连进来的）。
  // 本函数完成 WS 服务端握手 + 与 connect() 相同的协议握手。
  // ★ 协议消息顺序与连接方向无关（aiosendspin 源码确认）：设备仍先发 client/init、
  //   仍是 Noise responder。PSK 按 msg1 的 psk_id 从 cfg.psk_entries 匹配。
  bool connect_accepted(int fd, const Config &cfg);

  void close();

  bool ready() const { return ready_; }
  const ServerInfo &server() const { return server_; }
  const std::vector<std::string> &active_roles() const { return active_roles_; }
  // 服务器要我们做的活动（"playback" / "pairing" …）。
  // ★ 出现 "pairing" 就代表操作员在 MA 里提交了配对码，此时要立刻走配对报文交换。
  const std::vector<std::string> &activities() const { return activities_; }
  const char *client_id() const { return client_id_.c_str(); }
  const char *last_error() const { return err_; }
  // listen 模式下本次握手实际匹配到的 PSK 候选名（"长期PSK"/"配对PSK"/"Sentinel"）。
  // 判"长期 PSK 是否已被 MA 遗忘"要用：MA 改用 Sentinel 握手 = 它把我们忘了。
  const char *used_psk_label() const { return used_psk_label_.c_str(); }

  // ---- 以下给 Step 3c 用 ----
  // 收一帧并分发；返回 false 表示连接断了。
  // json_out 非空表示收到一条 JSON 消息（调用方自己解析 type）。
  bool poll_json(std::string *json_out, int timeout_ms = 5000);

  // 收一帧并解密，不关心类型（首字节由调用方判断：0=JSON，4=音频）
  bool recv_raw(std::vector<uint8_t> *plain, int timeout_ms = 5000);

  // 上一次 recv_raw 返回 false 是否只是"空闲没数据"（连接仍可用）。
  // 上层靠它区分"继续等"和"必须重连"。
  bool idle() const { return ws_.timed_out(); }

  // 发一条加密的 JSON 消息
  bool send_json(const std::string &json);

 private:
  bool recv_encrypted(std::string *json, int timeout_ms);
  bool handshake(const Config &cfg);

  ss_ws::Client ws_;
  ss_noise::Handshake hs_;
  ss_noise::Cipher tx_;
  ss_noise::Cipher rx_;
  ServerInfo server_;
  std::vector<std::string> active_roles_;
  std::vector<std::string> activities_;
  std::string client_id_;
  std::string used_psk_label_;
  bool ready_ = false;
  const char *err_ = "";
};

}  // namespace ss_proto
