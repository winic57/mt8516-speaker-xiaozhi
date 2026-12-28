#include "xz_timesync.h"

#include "xz_log.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace xz_timesync {
namespace {
constexpr uint64_t kNtpEpochDelta = 2208988800ULL;  // 1900→1970
constexpr int64_t kMinValidUnix = 1704067200LL;      // 2024-01-01

uint32_t read_be32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

bool query(const char *host, int timeout_ms, int64_t *unix_out) {
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  addrinfo *res = nullptr;
  if (::getaddrinfo(host, "123", &hints, &res) != 0 || res == nullptr) return false;
  int fd = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) {
    ::freeaddrinfo(res);
    return false;
  }
  int fl = ::fcntl(fd, F_GETFL, 0);
  if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  uint8_t pkt[48] = {};
  pkt[0] = 0x1B;  // LI=0 VN=3 Mode=3(client)
  bool ok = false;
  if (::sendto(fd, pkt, sizeof(pkt), 0, res->ai_addr, res->ai_addrlen) == sizeof(pkt)) {
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, timeout_ms) > 0 && (p.revents & POLLIN)) {
      uint8_t rsp[48];
      ssize_t n = ::recv(fd, rsp, sizeof(rsp), 0);
      if (n >= 48) {
        const uint8_t mode = rsp[0] & 7;
        const uint8_t stratum = rsp[1];
        const uint32_t secs = read_be32(rsp + 40);
        const uint32_t frac = read_be32(rsp + 44);
        // 拒绝 Kiss-o'-Death / 未同步 stratum0/16+ / 零时间戳。时间源为服务器 transmit。
        if (mode == 4 && stratum >= 1 && stratum < 16 && secs >= kNtpEpochDelta + kMinValidUnix &&
            (secs != 0 || frac != 0)) {
          *unix_out = static_cast<int64_t>(secs - kNtpEpochDelta);
          ok = true;
        }
      }
    }
  }
  ::close(fd);
  ::freeaddrinfo(res);
  return ok;
}
}  // namespace

bool sync_if_needed(int timeout_ms) {
  const time_t now = ::time(nullptr);
  if (now >= static_cast<time_t>(kMinValidUnix)) return false;  // 已有有效时间，不每次改钟
  static const char *servers[] = {"ntp.aliyun.com", "cn.pool.ntp.org", "ntp.tencent.com"};
  for (const char *s : servers) {
    int64_t unix_sec = 0;
    if (!query(s, timeout_ms, &unix_sec)) continue;
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(unix_sec);  // SNTP 秒级精度足够 TLS 证书有效期
    if (::clock_settime(CLOCK_REALTIME, &ts) == 0) {
      xz_log::info("timesync: SNTP %s 校时成功，系统时间 -> %lld", s,
                   static_cast<long long>(unix_sec));
      return true;
    }
    xz_log::warn("timesync: clock_settime 失败: %s", std::strerror(errno));
    return false;
  }
  xz_log::warn("timesync: 三个 SNTP 源均不可用，保持现有时间并继续启动");
  return false;
}

}  // namespace xz_timesync
