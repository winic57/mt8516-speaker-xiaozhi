#include "xz_tls.h"

#include "xz_log.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace xz_tls {
namespace {

// ---- OpenSSL 常量（不 include 头文件，按公开 ABI 固定值）----
constexpr int SSL_VERIFY_NONE_ = 0;
constexpr int SSL_CTRL_SET_TLSEXT_HOSTNAME_ = 55;
constexpr long TLSEXT_NAMETYPE_HOST_NAME_ = 0;
constexpr int SSL_ERROR_WANT_READ_ = 2;
constexpr int SSL_ERROR_WANT_WRITE_ = 3;
constexpr int SSL_ERROR_SYSCALL_ = 5;
constexpr int SSL_ERROR_ZERO_RETURN_ = 6;
// OpenSSL 1.0.x：CRYPTO_LOCK 位。1.1 起不再需要锁回调。
constexpr int CRYPTO_LOCK_ = 0x1;

// 设备实测：002（2022）/ 008（2019）都只有 libssl.so.1.0.0 = OpenSSL 1.0.2h。
// 1.0.2h 支持 TLS1.2 + ECDHE-RSA-AES128-GCM-SHA256（curl 实测与该端点握手成功），
// 但没有 TLS_client_method / OPENSSL_init_ssl —— 那是 1.1.0+ 的入口。
// 因此这里同时支持两代 API，按符号存在性选择，不按版本号猜。
struct Lib {
  void *ssl = nullptr;
  void *crypto = nullptr;

  const void *(*TLS_client_method)() = nullptr;      // 1.1 / 3.x
  const void *(*SSLv23_client_method)() = nullptr;   // 1.0.x（也可用于 1.1+）
  const void *method = nullptr;                      // 实际选中的 method

  void *(*SSL_CTX_new)(const void *) = nullptr;
  void (*SSL_CTX_free)(void *) = nullptr;
  void (*SSL_CTX_set_verify)(void *, int, int (*)(int, void *)) = nullptr;
  void *(*SSL_new)(void *) = nullptr;
  void (*SSL_free)(void *) = nullptr;
  int (*SSL_set_fd)(void *, int) = nullptr;
  long (*SSL_ctrl)(void *, int, long, void *) = nullptr;
  int (*SSL_connect)(void *) = nullptr;
  int (*SSL_read)(void *, void *, int) = nullptr;
  int (*SSL_write)(void *, const void *, int) = nullptr;
  int (*SSL_get_error)(const void *, int) = nullptr;
  int (*SSL_shutdown)(void *) = nullptr;

  // 初始化：1.1+ 用 OPENSSL_init_ssl；1.0.x 用 SSL_library_init
  int (*OPENSSL_init_ssl)(uint64_t, const void *) = nullptr;
  int (*SSL_library_init)() = nullptr;
  void (*SSL_load_error_strings)() = nullptr;

  // 1.0.x 多线程必须装锁回调，否则 OpenSSL 内部状态不可重入。
  int (*CRYPTO_num_locks)() = nullptr;
  void (*CRYPTO_set_locking_callback)(void (*)(int, int, const char *, int)) = nullptr;
  void (*CRYPTO_set_id_callback)(unsigned long (*)()) = nullptr;
};

Lib g_lib;
bool g_tried = false;
bool g_ok = false;
std::mutex g_mu;

// 1.0.x 锁表：条目数由 CRYPTO_num_locks() 给出（1.0.2h 实测 41 个）。
std::mutex *g_locks = nullptr;
int g_nlocks = 0;

void ssl_locking_cb(int mode, int n, const char *, int) {
  if (g_locks == nullptr || n < 0 || n >= g_nlocks) return;
  if ((mode & CRYPTO_LOCK_) != 0) {
    g_locks[n].lock();
  } else {
    g_locks[n].unlock();
  }
}

unsigned long ssl_id_cb() {
  // glibc 的 pthread_t 是 unsigned long；这里只需要一个稳定的线程标识。
  return static_cast<unsigned long>(::pthread_self());
}

template <typename Fn>
bool load_sym(void *handle, const char *name, Fn *out) {
  void *p = ::dlsym(handle, name);
  if (p == nullptr) return false;
  *out = reinterpret_cast<Fn>(p);
  return true;
}

bool load_lib() {
  if (g_tried) return g_ok;
  g_tried = true;

  // 1.0.2h 的 SONAME 就是 libssl.so.1.0.0（不是 .so.1.0），必须显式列出。
  const char *crypto_names[] = {"libcrypto.so.3", "libcrypto.so.1.1",
                                "libcrypto.so.1.0.0", "libcrypto.so"};
  const char *ssl_names[] = {"libssl.so.3", "libssl.so.1.1",
                             "libssl.so.1.0.0", "libssl.so"};

  for (const char *n : crypto_names) {
    g_lib.crypto = ::dlopen(n, RTLD_NOW | RTLD_GLOBAL);
    if (g_lib.crypto != nullptr) {
      xz_log::info("tls: loaded %s", n);
      break;
    }
  }
  if (g_lib.crypto == nullptr) {
    xz_log::warn("tls: no libcrypto (%s)", ::dlerror());
    return false;
  }

  for (const char *n : ssl_names) {
    g_lib.ssl = ::dlopen(n, RTLD_NOW | RTLD_GLOBAL);
    if (g_lib.ssl != nullptr) {
      xz_log::info("tls: loaded %s", n);
      break;
    }
  }
  if (g_lib.ssl == nullptr) {
    xz_log::warn("tls: no libssl (%s)", ::dlerror());
    return false;
  }

  bool ok = true;
  ok &= load_sym(g_lib.ssl, "SSL_CTX_new", &g_lib.SSL_CTX_new);
  ok &= load_sym(g_lib.ssl, "SSL_CTX_free", &g_lib.SSL_CTX_free);
  ok &= load_sym(g_lib.ssl, "SSL_CTX_set_verify", &g_lib.SSL_CTX_set_verify);
  ok &= load_sym(g_lib.ssl, "SSL_new", &g_lib.SSL_new);
  ok &= load_sym(g_lib.ssl, "SSL_free", &g_lib.SSL_free);
  ok &= load_sym(g_lib.ssl, "SSL_set_fd", &g_lib.SSL_set_fd);
  ok &= load_sym(g_lib.ssl, "SSL_ctrl", &g_lib.SSL_ctrl);
  ok &= load_sym(g_lib.ssl, "SSL_connect", &g_lib.SSL_connect);
  ok &= load_sym(g_lib.ssl, "SSL_read", &g_lib.SSL_read);
  ok &= load_sym(g_lib.ssl, "SSL_write", &g_lib.SSL_write);
  ok &= load_sym(g_lib.ssl, "SSL_get_error", &g_lib.SSL_get_error);
  ok &= load_sym(g_lib.ssl, "SSL_shutdown", &g_lib.SSL_shutdown);

  if (!ok) {
    xz_log::error("tls: required OpenSSL symbols missing");
    return false;
  }

  // 版本分支：先按 1.1+ 找，找不到退回 1.0.x。
  bool is_10 = false;
  if (load_sym(g_lib.ssl, "TLS_client_method", &g_lib.TLS_client_method) &&
      g_lib.TLS_client_method != nullptr) {
    g_lib.method = g_lib.TLS_client_method();
  } else if (load_sym(g_lib.ssl, "SSLv23_client_method", &g_lib.SSLv23_client_method) &&
             g_lib.SSLv23_client_method != nullptr) {
    g_lib.method = g_lib.SSLv23_client_method();
    is_10 = true;
  }
  if (g_lib.method == nullptr) {
    xz_log::error("tls: no client method (TLS_client_method / SSLv23_client_method)");
    return false;
  }

  if (is_10) {
    // 锁回调必须在第一次 SSL 调用之前装好。
    if (load_sym(g_lib.crypto, "CRYPTO_num_locks", &g_lib.CRYPTO_num_locks) &&
        load_sym(g_lib.crypto, "CRYPTO_set_locking_callback",
                 &g_lib.CRYPTO_set_locking_callback) &&
        load_sym(g_lib.crypto, "CRYPTO_set_id_callback", &g_lib.CRYPTO_set_id_callback)) {
      g_nlocks = g_lib.CRYPTO_num_locks();
      if (g_nlocks > 0 && g_nlocks < 4096) {
        g_locks = new std::mutex[static_cast<size_t>(g_nlocks)];
        g_lib.CRYPTO_set_locking_callback(ssl_locking_cb);
        g_lib.CRYPTO_set_id_callback(ssl_id_cb);
        xz_log::info("tls: OpenSSL 1.0.x 锁回调已装 (%d locks)", g_nlocks);
      } else {
        xz_log::warn("tls: CRYPTO_num_locks=%d 异常，跳过锁回调", g_nlocks);
      }
    } else {
      xz_log::warn("tls: OpenSSL 1.0.x 但缺少 CRYPTO 锁符号，多线程下有风险");
    }
    if (load_sym(g_lib.ssl, "SSL_library_init", &g_lib.SSL_library_init) &&
        g_lib.SSL_library_init != nullptr) {
      g_lib.SSL_library_init();
    }
    if (load_sym(g_lib.ssl, "SSL_load_error_strings", &g_lib.SSL_load_error_strings) &&
        g_lib.SSL_load_error_strings != nullptr) {
      g_lib.SSL_load_error_strings();
    }
    xz_log::info("tls: OpenSSL 1.0.x 初始化完成 (SSLv23_client_method)");
  } else {
    if (load_sym(g_lib.ssl, "OPENSSL_init_ssl", &g_lib.OPENSSL_init_ssl) &&
        g_lib.OPENSSL_init_ssl != nullptr) {
      g_lib.OPENSSL_init_ssl(0, nullptr);
    }
    xz_log::info("tls: OpenSSL 1.1+/3.x 初始化完成 (TLS_client_method)");
  }

  g_ok = true;
  return true;
}

void set_blocking(int fd, bool blocking) {
  int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) return;
  if (blocking) {
    ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  } else {
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

void set_fd_timeout(int fd, int ms) {
  if (ms < 1) ms = 1;
  timeval tv{};
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// 等待 fd 可读/可写。返回 1 就绪，0 超时，-1 出错。
int wait_fd(int fd, bool want_write, long long deadline) {
  long long left = deadline - now_ms();
  if (left <= 0) return 0;
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(fd, &fds);
  timeval tv{};
  tv.tv_sec = static_cast<time_t>(left / 1000);
  tv.tv_usec = static_cast<suseconds_t>((left % 1000) * 1000);
  int r = ::select(fd + 1, want_write ? nullptr : &fds, want_write ? &fds : nullptr,
                   nullptr, &tv);
  if (r > 0) return 1;
  if (r == 0) return 0;
  if (errno == EINTR) return 1;  // 让调用方重试 SSL_*，由 deadline 兜底
  return -1;
}

}  // namespace

bool available() {
  std::lock_guard<std::mutex> lk(g_mu);
  return load_lib();
}

const char *lib_version() {
  // 只用来看日志；真正的版本由 dlopen 的 SONAME 体现。
  if (g_lib.SSL_library_init != nullptr && g_lib.OPENSSL_init_ssl == nullptr) {
    return "libssl 1.0.x (dlopen)";
  }
  return "libssl 1.1+/3.x (dlopen)";
}

Conn::~Conn() { close(); }

void Conn::set_err(const char *what) {
  err_ = (what != nullptr) ? what : "unknown";
}

void Conn::close() {
  if (ssl_ != nullptr) {
    if (g_ok && g_lib.SSL_shutdown != nullptr) g_lib.SSL_shutdown(ssl_);
    if (g_ok && g_lib.SSL_free != nullptr) g_lib.SSL_free(ssl_);
    ssl_ = nullptr;
  }
  if (ctx_ != nullptr) {
    if (g_ok && g_lib.SSL_CTX_free != nullptr) g_lib.SSL_CTX_free(ctx_);
    ctx_ = nullptr;
  }
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

bool Conn::connect(const char *host, int port, bool use_tls, int timeout_ms) {
  close();
  err_.clear();
  if (host == nullptr || host[0] == '\0' || port <= 0 || port > 65535) {
    set_err("参数非法");
    return false;
  }
  if (timeout_ms <= 0) timeout_ms = 5000;

  if (!tcp_connect(host, port, timeout_ms)) return false;

  if (use_tls) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!load_lib()) {
      set_err("libssl 不可用");
      ::close(fd_);
      fd_ = -1;
      return false;
    }
    if (!tls_handshake(host, timeout_ms)) {
      close();
      return false;
    }
  }
  return true;
}

bool Conn::tcp_connect(const char *host, int port, int timeout_ms) {
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;

  char port_str[16];
  std::snprintf(port_str, sizeof(port_str), "%d", port);

  addrinfo *res = nullptr;
  int rc = ::getaddrinfo(host, port_str, &hints, &res);
  if (rc != 0 || res == nullptr) {
    err_ = std::string("DNS 失败: ") + ::gai_strerror(rc);
    return false;
  }

  const long long deadline = now_ms() + timeout_ms;
  bool ok = false;
  for (addrinfo *ai = res; ai != nullptr; ai = ai->ai_next) {
    int fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;

    int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int r = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
    if (r != 0 && errno == EINPROGRESS) {
      long long left = deadline - now_ms();
      if (left <= 0) left = 1;
      fd_set wfds;
      FD_ZERO(&wfds);
      FD_SET(fd, &wfds);
      timeval tv{};
      tv.tv_sec = static_cast<time_t>(left / 1000);
      tv.tv_usec = static_cast<suseconds_t>((left % 1000) * 1000);
      r = ::select(fd + 1, nullptr, &wfds, nullptr, &tv);
      if (r > 0) {
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
          r = 0;
        } else {
          r = -1;
          errno = so_err;
        }
      } else {
        r = -1;
        errno = ETIMEDOUT;
      }
    }

    if (r == 0) {
      ::fcntl(fd, F_SETFL, flags);  // 恢复阻塞
      int one = 1;
      ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      set_fd_timeout(fd, 200);      // 明文路径：read/write 的轮询粒度
      fd_ = fd;
      ok = true;
      break;
    }

    err_ = std::string("TCP 连接失败: ") + std::strerror(errno);
    ::close(fd);
  }

  ::freeaddrinfo(res);
  return ok;
}

bool Conn::tls_handshake(const char *host, int timeout_ms) {
  if (g_lib.method == nullptr) {
    set_err("没有可用的 client method");
    return false;
  }
  ctx_ = g_lib.SSL_CTX_new(g_lib.method);
  if (ctx_ == nullptr) {
    set_err("SSL_CTX_new 失败");
    return false;
  }
  // 首版：不验证链/时间/主机名（设备无 CA、无 RTC）
  if (g_lib.SSL_CTX_set_verify != nullptr) {
    g_lib.SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE_, nullptr);
  }

  ssl_ = g_lib.SSL_new(ctx_);
  if (ssl_ == nullptr) {
    set_err("SSL_new 失败");
    return false;
  }
  if (g_lib.SSL_set_fd(ssl_, fd_) != 1) {
    set_err("SSL_set_fd 失败");
    return false;
  }
  // SNI（SSL_set_tlsext_host_name 是宏，走 SSL_ctrl）
  g_lib.SSL_ctrl(ssl_, SSL_CTRL_SET_TLSEXT_HOSTNAME_,
                 TLSEXT_NAMETYPE_HOST_NAME_, const_cast<char *>(host));

  // 非阻塞握手：blocking BIO + SO_RCVTIMEO 在 1.0.2 上会返回 SSL_ERROR_SYSCALL
  // 而不是 WANT_READ，SSL 状态可能被标记为错误，重试不可靠。改成 select 驱动。
  set_blocking(fd_, false);

  const long long deadline = now_ms() + timeout_ms;
  while (true) {
    int r = g_lib.SSL_connect(ssl_);
    if (r == 1) {
      // 保持非阻塞：读写也走 select，超时语义统一。
      return true;
    }

    int e = g_lib.SSL_get_error(ssl_, r);
    bool want_read = (e == SSL_ERROR_WANT_READ_);
    bool want_write = (e == SSL_ERROR_WANT_WRITE_);
    if (!want_read && !want_write) {
      char buf[128];
      std::snprintf(buf, sizeof(buf), "TLS 握手失败 (SSL_get_error=%d, errno=%d)", e, errno);
      err_ = buf;
      return false;
    }
    int w = wait_fd(fd_, want_write, deadline);
    if (w == 0) {
      set_err("TLS 握手超时");
      return false;
    }
    if (w < 0) {
      err_ = std::string("TLS 握手 select 失败: ") + std::strerror(errno);
      return false;
    }
  }
}

int Conn::read(void *buf, size_t len, int timeout_ms) {
  if (fd_ < 0 || buf == nullptr || len == 0) return -1;
  if (timeout_ms <= 0) timeout_ms = 1000;

  const long long deadline = now_ms() + timeout_ms;

  if (ssl_ != nullptr) {
    while (true) {
      int n = g_lib.SSL_read(ssl_, buf, static_cast<int>(len));
      if (n > 0) return n;
      int e = g_lib.SSL_get_error(ssl_, n);
      if (e == SSL_ERROR_ZERO_RETURN_) return 0;
      if (e == SSL_ERROR_WANT_READ_ || e == SSL_ERROR_WANT_WRITE_) {
        int w = wait_fd(fd_, e == SSL_ERROR_WANT_WRITE_, deadline);
        if (w == 0) return -2;
        if (w < 0) {
          err_ = std::string("TLS 读 select 失败: ") + std::strerror(errno);
          return -1;
        }
        continue;
      }
      if (e == SSL_ERROR_SYSCALL_ && n == 0) return 0;  // 对端未发 close_notify
      char msg[112];
      std::snprintf(msg, sizeof(msg), "TLS 读失败 (SSL_get_error=%d, errno=%d)", e, errno);
      err_ = msg;
      return -1;
    }
  }

  // 明文路径：保持原实现（阻塞 socket + SO_RCVTIMEO，EAGAIN 视为超时）
  set_fd_timeout(fd_, 200);
  while (true) {
    int n = static_cast<int>(::recv(fd_, buf, len, 0));
    if (n > 0) return n;
    if (n == 0) return 0;  // 对端关闭
    if (errno == EAGAIN || errno == EWOULDBLOCK) return -2;
    if (errno == EINTR) {
      if (now_ms() >= deadline) return -2;
      continue;
    }
    err_ = std::string("recv: ") + std::strerror(errno);
    return -1;
  }
}

int Conn::write(const void *buf, size_t len, int timeout_ms) {
  if (fd_ < 0 || buf == nullptr || len == 0) return -1;
  if (timeout_ms <= 0) timeout_ms = 1000;

  const long long deadline = now_ms() + timeout_ms;
  size_t done = 0;

  if (ssl_ != nullptr) {
    while (done < len) {
      int n = g_lib.SSL_write(ssl_, static_cast<const uint8_t *>(buf) + done,
                              static_cast<int>(len - done));
      if (n > 0) {
        done += static_cast<size_t>(n);
        continue;
      }
      int e = g_lib.SSL_get_error(ssl_, n);
      if (e == SSL_ERROR_WANT_READ_ || e == SSL_ERROR_WANT_WRITE_) {
        int w = wait_fd(fd_, e == SSL_ERROR_WANT_WRITE_, deadline);
        if (w == 0) return done > 0 ? static_cast<int>(done) : -2;
        if (w < 0) {
          err_ = std::string("TLS 写 select 失败: ") + std::strerror(errno);
          return done > 0 ? static_cast<int>(done) : -1;
        }
        continue;
      }
      char msg[112];
      std::snprintf(msg, sizeof(msg), "TLS 写失败 (SSL_get_error=%d, errno=%d)", e, errno);
      err_ = msg;
      return done > 0 ? static_cast<int>(done) : -1;
    }
    return static_cast<int>(done);
  }

  set_fd_timeout(fd_, 200);
  while (done < len) {
    int n = static_cast<int>(::send(fd_, static_cast<const uint8_t *>(buf) + done,
                                    len - done, MSG_NOSIGNAL));
    if (n > 0) {
      done += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) return done > 0 ? static_cast<int>(done) : -1;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return done > 0 ? static_cast<int>(done) : -2;
    }
    if (errno == EINTR) {
      if (now_ms() >= deadline) return done > 0 ? static_cast<int>(done) : -2;
      continue;
    }
    err_ = std::string("send: ") + std::strerror(errno);
    return done > 0 ? static_cast<int>(done) : -1;
  }
  return static_cast<int>(done);
}

}  // namespace xz_tls
