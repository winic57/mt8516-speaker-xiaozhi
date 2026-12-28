// ss_ws.h —— 极简 WebSocket 客户端 + 服务端（阻塞式，够 Sendspin 用）
//
// 为什么不用现成的库
// ----------------
// 设备上零第三方依赖是既有原则（现有代码只依赖 libc/libc++/ALSA）。
// Sendspin 只需要：握手、文本帧发 JSON、二进制帧发加密消息、收帧。
// 不需要扩展协商、不需要 permessage-deflate、不需要子协议。
//
// 两个连接方向（协议角色不变：设备永远是 Sendspin 的 client 角色）
// ---------------------------------------------------------------
// - connect()：客户端发起模式，设备连 MA（设备是 WS 客户端，发帧带掩码）
// - adopt() + accept_handshake()：服务端发起模式，MA 反连设备
//   （设备是 WS 服务端；MA 发的帧带掩码，我们收帧时自动解掩码）
//
// 设计取舍
// -------
// - **全阻塞**：Step 1 摸底发现空闲时单核已占 35~50%（唤醒引擎是实时音频），
//   所以这里绝不忙等，没数据就 sleep 在 recv 上。超时通过 SO_RCVTIMEO 控制。
// - **客户端固定掩码**：WebSocket 规定客户端发出的帧必须掩码，但掩码值本身
//   不参与安全（对端只用来还原），所以固定 4 字节即可，省一次随机数调用。
// - **支持 continuation 帧**：服务端发大消息时可能分片（opcode 0），
//   这里把后续片段拼到同一条消息上再返回。
// - 不支持：服务端掩码（协议不允许）、扩展、压缩。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ss_ws {

// 收到的帧类型（WebSocket opcode）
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

  // 连接并完成 HTTP Upgrade。path 通常是 "/sendspin"。
  bool connect(const char *host, int port, const char *path, int timeout_ms = 5000);

  // ---- 服务端角色（listen 模式：MA 反连我们，规范 "Server Initiated Connections"）----
  // 接管一个已经 accept() 的 TCP fd（内部设 TCP_NODELAY）。成功后本对象就是这条连接。
  bool adopt(int fd);
  // 服务端握手：读对端的 HTTP Upgrade 请求，校验路径后回 101。
  // expect_path 必须以 '/' 开头（例如 "/sendspin"）。
  bool accept_handshake(const char *expect_path, int timeout_ms = 5000);

  bool send_text(const std::string &s);
  bool send_binary(const uint8_t *data, size_t len);

  // 收一条完整消息（自动合并 continuation 帧、自动回 pong）。
  // 返回 false 表示连接已断或超时。
  bool recv(int *opcode, std::vector<uint8_t> *payload, int timeout_ms = 8000);

  void close();
  bool connected() const { return fd_ >= 0; }
  const char *last_error() const { return err_; }

  // recv() 返回 false 时用它区分两种情况：
  //   true  = 只是"当前没数据"（干净的空闲超时，发生在帧边界），连接仍可用
  //   false = 连接断了 / 读到半帧超时（流已不同步，必须重连）
  // ★ 上层靠这个决定"继续等"还是"重连"，否则空闲会被误判成掉线、无限重连。
  bool timed_out() const { return timed_out_; }

 private:
  bool send_frame(int opcode, const void *data, size_t len);
  bool read_exact(void *buf, size_t n, int timeout_ms, size_t *got = nullptr);
  bool read_exact_deadline(void *buf, size_t n, long long deadline_ms, size_t *got);
  bool write_all(const void *buf, size_t n);

  int fd_ = -1;
  const char *err_ = "";
  std::vector<uint8_t> pending_;  // 分片重组缓冲
  int pending_opcode_ = -1;
  bool timed_out_ = false;
  // recv() 返回 0 = 对端发了 FIN（唯一可能来源；超时是 -1/EAGAIN）。
  // ★ 必须和"空闲"分开：混为一谈会让上层以为只是暂时没数据，一直等下去，
  //   于是死连接永不关闭、accept 循环也永不再跑（2026-11-02 002 实测：
  //   8928 上堆了 3 条 CLOSE_WAIT，日志里 0 次 "MA 反连进来"）。
  bool peer_closed_ = false;
};

}  // namespace ss_ws
