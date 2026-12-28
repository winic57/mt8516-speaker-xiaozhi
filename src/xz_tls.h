// xz_tls.h —— TCP / TLS 连接（dlopen libssl，零编译期依赖）
//
// 为什么 dlopen：
//   设备 rootfs 只读，不能装开发包；x1va 用同样方式解决 ALSA 依赖。
//   设备实测（002 2022 / 008 2019）只有 libssl.so.1.0.0 = OpenSSL 1.0.2h，
//   支持 TLS1.2；1.1/3.x 的 TLS_client_method 不存在，故走 SSLv23_client_method
//   分支，并安装 1.0.x 的 CRYPTO 锁回调。
//
// 证书策略（首版，明确记录）：
//   - VERIFY_NONE：不验证链、不验证时间、不验证主机名；
//   - 只开 SNI，保证落到正确虚拟主机；
//   - 这是"加密但不验身份"，与 py-xiaozhi / 100ask 的实测选择一致。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace xz_tls {

// libssl 是否可用（首次调用会尝试加载）
bool available();
const char *lib_version();

class Conn {
 public:
  Conn() = default;
  ~Conn();
  Conn(const Conn &) = delete;
  Conn &operator=(const Conn &) = delete;

  // host 可为域名或 IPv4；use_tls=true 时走 TLS，SNI=host。
  bool connect(const char *host, int port, bool use_tls, int timeout_ms);
  void close();

  bool connected() const { return fd_ >= 0; }
  bool is_tls() const { return ssl_ != nullptr; }
  const char *last_error() const { return err_.c_str(); }

  // 返回值：>0 字节数；0 对端关闭；-1 错误；-2 超时
  int read(void *buf, size_t len, int timeout_ms);
  // 返回值：>0 写入字节数（可能小于 len）；-1 错误；-2 超时
  int write(const void *buf, size_t len, int timeout_ms);

 private:
  bool tcp_connect(const char *host, int port, int timeout_ms);
  bool tls_handshake(const char *host, int timeout_ms);
  void set_err(const char *what);

  int fd_ = -1;
  void *ssl_ = nullptr;
  void *ctx_ = nullptr;
  std::string err_;
};

}  // namespace xz_tls
