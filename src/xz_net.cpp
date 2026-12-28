#include "xz_net.h"

#include <arpa/inet.h>
#include <cstdio>
#include <cstring>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace xz_net {

bool online() {
  FILE *f = std::fopen("/proc/net/route", "r");
  if (!f) return false;
  char line[512];
  if (!std::fgets(line, sizeof(line), f)) {  // 表头
    std::fclose(f);
    return false;
  }
  char iface[IFNAMSIZ]{};
  bool found = false;
  while (std::fgets(line, sizeof(line), f)) {
    char name[IFNAMSIZ]{};
    unsigned long dest = 0, gateway = 0, flags = 0, mask = 0;
    unsigned int refcnt = 0, use = 0, metric = 0, mtu = 0, window = 0, irtt = 0;
    const int n = std::sscanf(line, "%15s %lx %lx %lx %u %u %u %lx %u %u %u",
                              name, &dest, &gateway, &flags, &refcnt, &use, &metric,
                              &mask, &mtu, &window, &irtt);
    if (n >= 4 && dest == 0 && mask == 0 && (flags & 1ul)) {
      std::snprintf(iface, sizeof(iface), "%s", name);
      found = true;
      break;
    }
  }
  std::fclose(f);
  if (!found || iface[0] == '\0' || std::strcmp(iface, "lo") == 0) return false;

  const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  bool ok = false;
  struct ifreq ifr {};
  std::snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", iface);
  if (::ioctl(fd, SIOCGIFFLAGS, &ifr) == 0 &&
      (ifr.ifr_flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING)) {
    std::memset(&ifr, 0, sizeof(ifr));
    std::snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", iface);
    if (::ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
      const auto *sin = reinterpret_cast<const struct sockaddr_in *>(&ifr.ifr_addr);
      ok = sin->sin_family == AF_INET && sin->sin_addr.s_addr != 0;
    }
  }
  ::close(fd);
  return ok;
}

}  // namespace xz_net
