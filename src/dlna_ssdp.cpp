// dlna_ssdp.cpp
#include "dlna_ssdp.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

#include "dlna_desc.h"
#include "dlna_net.h"
#include "dlna_util.h"
#include "xz_log.h"

namespace dlna_ssdp {
namespace {

constexpr const char *kMcAddr = "239.255.255.250";
constexpr int kPort = 1900;
constexpr int kMaxAge = 1800;                  // 秒；alive 重发间隔取其一半
constexpr int kAliveIntervalMs = kMaxAge / 2 * 1000;

std::atomic<bool> g_stop{true};
std::thread g_thr;
int g_sock = -1;
Ctx g_ctx;

struct Target {
  std::string nt;
  std::string usn;
};

std::vector<Target> targets(const std::string &uuid) {
  const std::string udn = "uuid:" + uuid;
  std::vector<Target> v;
  v.push_back({"upnp:rootdevice", udn + "::upnp:rootdevice"});
  v.push_back({udn, udn});
  v.push_back({dlna_desc::device_type(), udn + "::" + dlna_desc::device_type()});
  static const char *kSvc[] = {
      "urn:schemas-upnp-org:service:AVTransport:1",
      "urn:schemas-upnp-org:service:RenderingControl:1",
      "urn:schemas-upnp-org:service:ConnectionManager:1",
  };
  for (const char *s : kSvc) v.push_back({s, udn + "::" + s});
  return v;
}

// NOTIFY * HTTP/1.1 通告（alive 带 LOCATION/CACHE-CONTROL，byebye 不带）
std::string build_notify(const Target &t, bool alive) {
  std::string m = "NOTIFY * HTTP/1.1\r\n";
  m += "HOST: ";
  m += kMcAddr;
  m += ":1900\r\n";
  m += "NT: " + t.nt + "\r\n";
  m += alive ? "NTS: ssdp:alive\r\n" : "NTS: ssdp:byebye\r\n";
  m += "USN: " + t.usn + "\r\n";
  if (alive) {
    m += "LOCATION: " + g_ctx.location + "\r\n";
    m += "CACHE-CONTROL: max-age=";
    m += std::to_string(kMaxAge);
    m += "\r\n";
  }
  m += "SERVER: ";
  m += dlna_desc::server_header();
  m += "\r\n";
  m += "BOOTID.UPNP.ORG: 1\r\n";
  m += "CONFIGID.UPNP.ORG: 1\r\n";
  m += "X-DLNADOC: ";
  m += dlna_desc::dlna_doc();
  m += "\r\n";
  // 有些老控制点只认下划线的 X_DLNADOC（UPnP 规范其实不允许下划线，但现实如此）。
  // 两个都发，无副作用。
  m += "X_DLNADOC: ";
  m += dlna_desc::dlna_doc();
  m += "\r\n\r\n";
  return m;
}

void advertise(bool alive) {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return;
  // TTL=2：跨一层路由也能看见，与 libupnp 默认一致（TTL=1 时跨网段发现不了）
  unsigned char ttl = 2;
  setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

  struct sockaddr_in dst;
  std::memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_port = htons(kPort);
  inet_pton(AF_INET, kMcAddr, &dst.sin_addr);

  const std::vector<Target> list = targets(g_ctx.uuid);
  for (const Target &t : list) {
    const std::string pkt = build_notify(t, alive);
    ::sendto(fd, pkt.data(), pkt.size(), 0,
             reinterpret_cast<struct sockaddr *>(&dst), sizeof(dst));
  }
  ::close(fd);
  xz_log::info("dlna: SSDP %s 已发 %d 条", alive ? "alive" : "byebye",
               static_cast<int>(list.size()));
}

// M-SEARCH 的 ST 去匹配我们的 6 个目标
bool matches(const std::string &st, const std::string &nt) {
  if (st == "ssdp:all") return true;
  return dlna_util::to_lower(st) == dlna_util::to_lower(nt);
}

std::string build_search_reply(const Target &t) {
  std::string m = "HTTP/1.1 200 OK\r\n";
  m += "CACHE-CONTROL: max-age=";
  m += std::to_string(kMaxAge);
  m += "\r\n";
  m += "DATE: " + dlna_util::http_date() + "\r\n";
  m += "EXT:\r\n";
  m += "LOCATION: " + g_ctx.location + "\r\n";
  m += "SERVER: ";
  m += dlna_desc::server_header();
  m += "\r\n";
  m += "ST: " + t.nt + "\r\n";
  m += "USN: " + t.usn + "\r\n";
  m += "BOOTID.UPNP.ORG: 1\r\n";
  m += "CONFIGID.UPNP.ORG: 1\r\n";
  m += "X-DLNADOC: ";
  m += dlna_desc::dlna_doc();
  m += "\r\n";
  m += "X_DLNADOC: ";
  m += dlna_desc::dlna_doc();
  m += "\r\n\r\n";
  return m;
}

// 从头部里取一个值（大小写不敏感）
std::string header_value(const std::string &req, const char *name) {
  const std::string want = dlna_util::to_lower(name);
  size_t i = req.find("\r\n");
  if (i == std::string::npos) return std::string();
  i += 2;
  while (i < req.size()) {
    size_t e = req.find("\r\n", i);
    if (e == std::string::npos) e = req.size();
    const std::string line = req.substr(i, e - i);
    const size_t c = line.find(':');
    if (c != std::string::npos &&
        dlna_util::to_lower(dlna_util::trim(line.substr(0, c))) == want) {
      return dlna_util::trim(line.substr(c + 1));
    }
    i = e + 2;
  }
  return std::string();
}

void handle_search(const std::string &req, const struct sockaddr_in &from) {
  const std::string st = header_value(req, "ST");
  const std::string man = header_value(req, "MAN");
  if (st.empty()) return;
  // MAN 必须是 "ssdp:discover"（去掉引号）。不是就当无关包丢弃。
  std::string man_v = man;
  if (!man_v.empty() && man_v.front() == '"') man_v.erase(0, 1);
  if (!man_v.empty() && man_v.back() == '"') man_v.pop_back();
  if (dlna_util::to_lower(man_v) != "ssdp:discover") return;

  int mx = 1;
  const std::string mx_s = header_value(req, "MX");
  if (!mx_s.empty()) {
    const int v = std::atoi(mx_s.c_str());
    if (v > 0) mx = v > 5 ? 5 : v;             // 上限 5 秒，与规范一致
  }

  char ip[INET_ADDRSTRLEN] = {0};
  inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
  if (g_ctx.verbose) {
    xz_log::debug("dlna: M-SEARCH from %s:%d st=%s mx=%d", ip,
                  static_cast<int>(ntohs(from.sin_port)), st.c_str(), mx);
  }

  const std::vector<Target> list = targets(g_ctx.uuid);
  for (const Target &t : list) {
    if (!matches(st, t.nt)) continue;
    // 标准要求在 [0, MX] 内随机延时应答。这里取 [0, MX/4]，够分散又不拖延发现。
    if (mx > 0) {
      static std::mt19937 rng(static_cast<unsigned>(
          std::chrono::steady_clock::now().time_since_epoch().count()));
      const int span = mx * 250;
      if (span > 0) {
        std::uniform_int_distribution<int> d(0, span);
        std::this_thread::sleep_for(std::chrono::milliseconds(d(rng)));
      }
    }
    if (g_stop.load()) return;
    const std::string reply = build_search_reply(t);
    ::sendto(g_sock, reply.data(), reply.size(), 0,
             reinterpret_cast<const struct sockaddr *>(&from), sizeof(from));
    if (g_ctx.verbose) xz_log::debug("dlna:   -> 应答 %s", t.nt.c_str());
  }
}

void loop() {
  int64_t last_alive = dlna_util::now_ms();
  while (!g_stop.load()) {
    struct sockaddr_in from;
    socklen_t flen = sizeof(from);
    std::memset(&from, 0, sizeof(from));
    char buf[2048];
    const ssize_t n = ::recvfrom(g_sock, buf, sizeof(buf) - 1, 0,
                                 reinterpret_cast<struct sockaddr *>(&from), &flen);
    if (n > 0) {
      buf[n] = '\0';
      const std::string req(buf, static_cast<size_t>(n));
      if (req.compare(0, 8, "M-SEARCH") == 0) handle_search(req, from);
    } else if (n < 0) {
      // EAGAIN/EWOULDBLOCK（超时）与 EINTR 都是正常的，继续轮询
      continue;
    }
    const int64_t now = dlna_util::now_ms();
    if (now - last_alive >= kAliveIntervalMs) {
      last_alive = now;
      advertise(true);
    }
  }
}

}  // namespace

bool start(const Ctx &ctx) {
  if (!g_stop.load()) return true;             // 已在运行
  g_ctx = ctx;
  if (g_ctx.uuid.empty() || g_ctx.location.empty()) {
    xz_log::error("dlna: SSDP 启动参数不完整（uuid/location 为空）");
    return false;
  }

  g_sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (g_sock < 0) {
    xz_log::error("dlna: SSDP socket 创建失败 errno=%d", errno);
    return false;
  }
  int one = 1;
  setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  struct sockaddr_in addr;
  std::memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(kPort);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);

  bool bound = ::bind(g_sock, reinterpret_cast<struct sockaddr *>(&addr),
                      sizeof(addr)) == 0;
  if (!bound) {
    // 1900 被占（比如原厂 x1va 或在跑另一个 DMR）：仍然继续，
    // 因为单播 M-SEARCH 也能收到，只是收不到组播。
    xz_log::warn("dlna: 1900/udp 绑定失败 errno=%d，仅能应答单播 M-SEARCH",
                 errno);
  } else {
    struct ip_mreq mreq;
    std::memset(&mreq, 0, sizeof(mreq));
    inet_pton(AF_INET, kMcAddr, &mreq.imr_multiaddr);
    const std::string ip = dlna_util::local_ip();
    mreq.imr_interface.s_addr = ip.empty() ? htonl(INADDR_ANY)
                                           : inet_addr(ip.c_str());
    if (::setsockopt(g_sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq,
                     sizeof(mreq)) != 0) {
      xz_log::warn("dlna: 加入组播失败 errno=%d（不影响单播 M-SEARCH）", errno);
    }
  }

  // recvfrom 超时 500ms：让循环能定期检查 stop 标志与 alive 计时
  struct timeval tv;
  tv.tv_sec = 0;
  tv.tv_usec = 500 * 1000;
  setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  g_stop.store(false);
  advertise(true);          // 启动即通告，不等 900 秒
  g_thr = std::thread(loop);
  xz_log::info("dlna: SSDP 就绪（1900/udp，%s）", g_ctx.location.c_str());
  return true;
}

void stop() {
  if (g_stop.load()) return;
  advertise(false);         // 先 byebye，让控制点立刻从列表里移除
  g_stop.store(true);
  if (g_thr.joinable()) g_thr.join();
  if (g_sock >= 0) {
    ::close(g_sock);
    g_sock = -1;
  }
}

}  // namespace dlna_ssdp
