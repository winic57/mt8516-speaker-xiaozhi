// xz_ws.h —— 小智用的 WebSocket 客户端（文本 + 二进制 + TLS）
//
// 由 x1va 的 ss_ws 改造而来，差别只有三点：
//   1. 传输层换成 xz_tls::Conn（支持 ws:// 与 wss://）；
//   2. connect 支持自定义 HTTP header（Authorization / Protocol-Version / Device-Id / Client-Id）；
//   3. 校验 Sec-WebSocket-Accept。
// 帧逻辑（掩码、continuation、pong、空闲超时）保持与 ss_ws 一致。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "xz_tls.h"

namespace xz_ws {

enum Opcode {
  kContinuation = 0x0,
  kText = 0x1,
  kBinary = 0x2,
  kClose = 0x8,
  kPing = 0x9,
  kPong = 0xA,
};

class Client {
 public:
  Client() = default;
  ~Client();
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  bool connect(const char *host, int port, const char *path,
               const std::vector<std::pair<std::string, std::string>> &headers,
               bool use_tls, int timeout_ms = 5000);

  bool send_text(const std::string &s);
  bool send_binary(const uint8_t *data, size_t len);

  // 收一条完整消息。false 时用 timed_out() 区分"空闲"与"断线"。
  bool recv(int *opcode, std::vector<uint8_t> *payload, int timeout_ms = 8000);

  void close();
  bool connected() const { return conn_.connected(); }
  const char *last_error() const { return err_.c_str(); }
  bool timed_out() const { return timed_out_; }

 private:
  bool send_frame(int opcode, const void *data, size_t len);
  bool read_exact(void *buf, size_t n, int timeout_ms, size_t *got = nullptr);
  bool write_all(const void *buf, size_t n);

  xz_tls::Conn conn_;
  std::string err_;
  std::vector<uint8_t> pending_;
  int pending_opcode_ = -1;
  bool timed_out_ = false;
  bool peer_closed_ = false;
};

}  // namespace xz_ws
