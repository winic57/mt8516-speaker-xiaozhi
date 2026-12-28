// dlna_net.cpp —— local_ip / http_date / now_ms（POSIX）
#include "dlna_net.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

namespace dlna_util {

std::string local_ip() {
  // ① getifaddrs：找第一个 UP + RUNNING、非回环、有 IPv4 的接口
  struct ifaddrs *ifs = nullptr;
  if (getifaddrs(&ifs) == 0) {
    std::string best;
    for (struct ifaddrs *p = ifs; p; p = p->ifa_next) {
      if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
      if (!(p->ifa_flags & IFF_UP) || !(p->ifa_flags & IFF_RUNNING)) continue;
      if (p->ifa_flags & IFF_LOOPBACK) continue;
      const struct sockaddr_in *sa =
          reinterpret_cast<const struct sockaddr_in *>(p->ifa_addr);
      char buf[INET_ADDRSTRLEN] = {0};
      if (!inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf))) continue;
      // 169.254.x.x 是 DHCP 失败的自配地址，不能用来做 LOCATION
      if (std::strncmp(buf, "169.254.", 8) == 0) continue;
      best = buf;
      break;
    }
    freeifaddrs(ifs);
    if (!best.empty()) return best;
  }

  // ② UDP connect 技巧兜底：不真发包，只让内核按路由表选源地址。
  //    没有默认路由时这一步会失败，那就返回空串让上层报错。
  int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return std::string();
  struct sockaddr_in dst;
  std::memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_port = htons(1900);
  inet_pton(AF_INET, "223.5.5.5", &dst.sin_addr);   // 任意可路由公网地址
  std::string out;
  if (::connect(fd, reinterpret_cast<struct sockaddr *>(&dst), sizeof(dst)) == 0) {
    struct sockaddr_in me;
    socklen_t len = sizeof(me);
    if (::getsockname(fd, reinterpret_cast<struct sockaddr *>(&me), &len) == 0) {
      char buf[INET_ADDRSTRLEN] = {0};
      if (inet_ntop(AF_INET, &me.sin_addr, buf, sizeof(buf))) out = buf;
    }
  }
  ::close(fd);
  return out;
}

std::string http_date() {
  const std::time_t t = std::time(nullptr);
  struct tm tmv;
  gmtime_r(&t, &tmv);
  // 固定英文缩写，不依赖 locale（设备上没 setlocale，但别赌）
  static const char *kWday[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static const char *kMon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                               "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%s, %02d %s %04d %02d:%02d:%02d GMT",
                kWday[tmv.tm_wday % 7], tmv.tm_mday, kMon[tmv.tm_mon % 12],
                tmv.tm_year + 1900, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
  return buf;
}

int64_t now_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

}  // namespace dlna_util
