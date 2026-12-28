// ss_discover.cpp —— mDNS：浏览（找 MA）+ 广播（listen 模式让 MA 找我们）
//
// 实现要点（每条都是踩过或规范要求的）
// ----------------------------------
// 1. 必须 join 组播组 224.0.0.251:5353 才能收到应答；用 SO_REUSEADDR + SO_REUSEPORT
//    和本进程自己的 mDNS 广播端（mdns.cpp）共存。
// 2. 查询要连发两次、间隔 1 秒左右：mDNS 规范要求应答方随机延迟 0~120ms，
//    而且丢包时没有重传机制，单发容易空手而归。
// 3. 名字压缩指针必须支持（PTR 的 rdata 常指回问题名）。read_name 里递归解引用。
// 4. 只认 A 记录（IPv4）。我们设备只有 IPv4，AAAA 忽略。
// 5. 广播（advertise）：结构照抄本进程 mdns.cpp 的 Responder（已验证可用）——
//    announce 3 次后常驻应答；应答包 QR=1 AA=1，附 A 记录省对端一次查询。
#include "ss_discover.h"
#include "xz_log.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cerrno>
#include <cstring>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace ss_discover {
namespace {

constexpr const char *kGroup = "224.0.0.251";
constexpr uint16_t kPort = 5353;
constexpr const char *kService = "_sendspin-server._tcp.local";

// DNS 记录类型
constexpr uint16_t T_A = 1;
constexpr uint16_t T_PTR = 12;
constexpr uint16_t T_TXT = 16;
constexpr uint16_t T_SRV = 33;

std::string lower(const std::string &s) {
  std::string r = s;
  for (auto &c : r) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return r;
}

// 编码成 DNS 名字（label 长度前缀，末尾 0）
void put_name(std::vector<uint8_t> *out, const std::string &dotted) {
  size_t start = 0;
  while (start < dotted.size()) {
    size_t dot = dotted.find('.', start);
    if (dot == std::string::npos) dot = dotted.size();
    size_t len = dot - start;
    if (len == 0 || len > 63) break;
    out->push_back(static_cast<uint8_t>(len));
    out->insert(out->end(), dotted.begin() + static_cast<long>(start),
                dotted.begin() + static_cast<long>(dot));
    start = dot + 1;
  }
  out->push_back(0);
}

// 读 DNS 名字，支持压缩指针（0xC0）。pos 前进。
bool read_name(const uint8_t *p, size_t len, size_t *pos, std::string *out, int depth = 0) {
  if (depth > 8) return false;
  std::string name;
  while (*pos < len) {
    uint8_t n = p[*pos];
    if (n == 0) {
      (*pos)++;
      *out = name;
      return true;
    }
    if ((n & 0xC0) == 0xC0) {
      if (*pos + 2 > len) return false;
      size_t off = ((n & 0x3F) << 8) | p[*pos + 1];
      *pos += 2;
      std::string tail;
      size_t off2 = off;
      if (!read_name(p, len, &off2, &tail, depth + 1)) return false;
      if (!name.empty() && !tail.empty()) name += ".";
      name += tail;
      *out = name;
      return true;
    }
    if (*pos + 1 + n > len) return false;
    if (!name.empty()) name += ".";
    name.append(reinterpret_cast<const char *>(p + *pos + 1), n);
    *pos += 1 + n;
  }
  return false;
}

uint16_t rd16(const uint8_t *p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t rd32(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

struct Found {
  std::set<std::string> instances;                    // PTR 得到的实例名（小写）
  std::map<std::string, std::pair<int, std::string>> srv;  // 实例 → (端口, 目标主机)
  std::map<std::string, std::map<std::string, std::string>> txt;  // 实例 → TXT
  std::map<std::string, std::string> a;               // 主机名（小写）→ IPv4
};

// 解析一个 DNS 报文（应答），把需要的记录收集起来
void parse_packet(const uint8_t *p, size_t len, Found *f, const char *service) {
  if (len < 12) return;
  uint16_t qd = rd16(p + 4), an = rd16(p + 6), ns = rd16(p + 8), ar = rd16(p + 10);
  size_t pos = 12;
  for (uint16_t i = 0; i < qd; i++) {
    std::string q;
    if (!read_name(p, len, &pos, &q)) return;
    pos += 4;  // qtype + qclass
  }
  uint32_t total = static_cast<uint32_t>(an) + ns + ar;
  for (uint32_t i = 0; i < total; i++) {
    std::string name;
    if (!read_name(p, len, &pos, &name)) return;
    if (pos + 10 > len) return;
    uint16_t type = rd16(p + pos);
    uint16_t klass = rd16(p + pos + 2);
    uint16_t rdlen = rd16(p + pos + 8);
    pos += 10;
    if (pos + rdlen > len) return;
    const uint8_t *rd = p + pos;
    std::string lname = lower(name);

    if ((klass & 0x7FFF) == 1) {  // Internet class
      if (type == T_PTR) {
        // ★ 必须校验这条 PTR 的**所属名**就是我们要的服务。
        //   不校验会把本机自己的 _esphomelib._tcp 广播也当成 Sendspin 服务器
        //   （实测就把自己 192.0.2.168:6053 当成了 MA，白折腾一圈）。
        if (lname == lower(service)) {
          std::string target;
          size_t tp = 0;
          if (read_name(rd, rdlen, &tp, &target)) f->instances.insert(lower(target));
        }
      } else if (type == T_SRV && rdlen >= 7) {
        uint16_t port = rd16(rd + 4);
        std::string target;
        size_t tp = 6;
        if (read_name(rd, rdlen, &tp, &target)) {
          f->srv[lname] = {port, lower(target)};
        }
      } else if (type == T_TXT) {
        size_t tp = 0;
        while (tp < rdlen) {
          uint8_t sl = rd[tp++];
          if (tp + sl > rdlen) break;
          std::string kv(reinterpret_cast<const char *>(rd + tp), sl);
          tp += sl;
          size_t eq = kv.find('=');
          if (eq != std::string::npos) f->txt[lname][lower(kv.substr(0, eq))] = kv.substr(eq + 1);
        }
        if (f->txt.find(lname) == f->txt.end()) f->txt[lname];  // 空 TXT 也占位
      } else if (type == T_A && rdlen == 4) {
        char buf[INET_ADDRSTRLEN] = {0};
        struct in_addr ia{};
        memcpy(&ia, rd, 4);
        inet_ntop(AF_INET, &ia, buf, sizeof(buf));
        f->a[lname] = buf;
      }
    }
    pos += rdlen;
  }
}

// 发一次 PTR 查询
bool send_query(int fd, const char *service) {
  std::vector<uint8_t> pkt;
  pkt.resize(12, 0);  // header：id=0 flags=0，后面填 QDCOUNT=1
  pkt[5] = 1;         // qdcount = 1
  put_name(&pkt, service);
  pkt.push_back(0);
  pkt.push_back(T_PTR);
  pkt.push_back(0);
  pkt.push_back(1);  // class IN，QU 位不置（走标准组播应答）

  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(kPort);
  inet_pton(AF_INET, kGroup, &to.sin_addr);
  ssize_t n = sendto(fd, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr *>(&to),
                     sizeof(to));
  return n == static_cast<ssize_t>(pkt.size());
}

// ---------------------------------------------------------------------------
// 广播（advertise）用的工具 —— 结构照抄本进程 mdns.cpp 的 Responder（已验证）
// ---------------------------------------------------------------------------
constexpr uint16_t T_ANY = 255;
constexpr uint32_t kTtlHost = 120;    // A 记录，官方默认 120s
constexpr uint32_t kTtlOther = 4500;  // PTR/SRV/TXT 标准 TTL
constexpr const char *kAdvService = "_sendspin._tcp.local";
constexpr const char *kAdvPath = "/sendspin";

long long now_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

void put_rr_header(std::vector<uint8_t> *out, const std::string &name, uint16_t type, uint32_t ttl,
                   bool cache_flush, uint16_t rdlen) {
  put_name(out, name);
  out->push_back(static_cast<uint8_t>(type >> 8));
  out->push_back(static_cast<uint8_t>(type));
  uint16_t cls = cache_flush ? 0x8001 : 0x0001;
  out->push_back(static_cast<uint8_t>(cls >> 8));
  out->push_back(static_cast<uint8_t>(cls));
  out->push_back(static_cast<uint8_t>(ttl >> 24));
  out->push_back(static_cast<uint8_t>(ttl >> 16));
  out->push_back(static_cast<uint8_t>(ttl >> 8));
  out->push_back(static_cast<uint8_t>(ttl));
  out->push_back(static_cast<uint8_t>(rdlen >> 8));
  out->push_back(static_cast<uint8_t>(rdlen));
}

void put_ptr(std::vector<uint8_t> *out, const std::string &name, const std::string &target,
             uint32_t ttl) {
  std::vector<uint8_t> rdata;
  put_name(&rdata, target);
  put_rr_header(out, name, T_PTR, ttl, false, static_cast<uint16_t>(rdata.size()));
  out->insert(out->end(), rdata.begin(), rdata.end());
}

void put_srv(std::vector<uint8_t> *out, const std::string &name, uint16_t port,
             const std::string &target, uint32_t ttl) {
  std::vector<uint8_t> rdata;
  rdata.push_back(0);  // priority
  rdata.push_back(0);
  rdata.push_back(0);  // weight
  rdata.push_back(0);
  rdata.push_back(static_cast<uint8_t>(port >> 8));
  rdata.push_back(static_cast<uint8_t>(port));
  put_name(&rdata, target);
  put_rr_header(out, name, T_SRV, ttl, true, static_cast<uint16_t>(rdata.size()));
  out->insert(out->end(), rdata.begin(), rdata.end());
}

void put_txt(std::vector<uint8_t> *out, const std::string &name,
             const std::vector<std::pair<std::string, std::string>> &kv, uint32_t ttl) {
  std::vector<uint8_t> rdata;
  if (kv.empty()) {
    rdata.push_back(0);
  } else {
    for (const auto &p : kv) {
      std::string s = p.first + "=" + p.second;
      if (s.size() > 255) s.resize(255);
      rdata.push_back(static_cast<uint8_t>(s.size()));
      rdata.insert(rdata.end(), s.begin(), s.end());
    }
  }
  put_rr_header(out, name, T_TXT, ttl, true, static_cast<uint16_t>(rdata.size()));
  out->insert(out->end(), rdata.begin(), rdata.end());
}

void put_a(std::vector<uint8_t> *out, const std::string &name, const std::string &ip,
           uint32_t ttl) {
  in_addr addr{};
  if (inet_pton(AF_INET, ip.c_str(), &addr) != 1) return;
  put_rr_header(out, name, T_A, ttl, true, 4);
  const uint8_t *b = reinterpret_cast<const uint8_t *>(&addr.s_addr);
  out->insert(out->end(), b, b + 4);
}

// 本机 IPv4（优先 wlan/eth）。广播 A 记录用。
std::string pick_local_ip() {
  struct ifaddrs *ifa = nullptr;
  if (getifaddrs(&ifa) != 0) return {};
  std::string best;
  for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
    if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
    if (!(p->ifa_flags & IFF_UP) || (p->ifa_flags & IFF_LOOPBACK)) continue;
    char buf[INET_ADDRSTRLEN] = {0};
    auto *sin = reinterpret_cast<sockaddr_in *>(p->ifa_addr);
    if (!inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) continue;
    std::string ifname = p->ifa_name ? p->ifa_name : "";
    if (ifname.rfind("wl", 0) == 0 || ifname.rfind("eth", 0) == 0) return buf;
    if (best.empty()) best = buf;
  }
  freeifaddrs(ifa);
  return best;
}

// 打包 announce / goodbye（ttl=0）应答记录
void build_records(std::vector<uint8_t> *ans, uint16_t *count, const AdvertiseCfg &cfg,
                   const std::string &ip, uint32_t ttl) {
  std::string fq_service = cfg.instance + "." + kAdvService;
  std::string fq_host = cfg.instance + ".local";
  put_ptr(ans, kAdvService, fq_service, ttl);
  (*count)++;
  put_srv(ans, fq_service, static_cast<uint16_t>(cfg.port), fq_host, ttl);
  (*count)++;
  std::vector<std::pair<std::string, std::string>> txt;
  txt.push_back({"path", kAdvPath});  // ★ aiosendspin 没有它不连
  if (!cfg.friendly.empty()) txt.push_back({"name", cfg.friendly});
  put_txt(ans, fq_service, txt, ttl);
  (*count)++;
  if (!ip.empty()) {
    put_a(ans, fq_host, ip, ttl);
    (*count)++;
  }
}

void send_records(int fd, uint16_t id, const std::vector<uint8_t> &ans, uint16_t count,
                  bool unicast, const sockaddr_in &to) {
  if (fd < 0 || ans.empty() || count == 0) return;
  std::vector<uint8_t> pkt;
  pkt.reserve(ans.size() + 12);
  pkt.push_back(static_cast<uint8_t>(id >> 8));
  pkt.push_back(static_cast<uint8_t>(id));
  pkt.push_back(0x84);  // QR=1 AA=1
  pkt.push_back(0x00);
  pkt.push_back(0);  // qdcount
  pkt.push_back(0);
  pkt.push_back(static_cast<uint8_t>(count >> 8));
  pkt.push_back(static_cast<uint8_t>(count));
  pkt.push_back(0);
  pkt.push_back(0);
  pkt.push_back(0);
  pkt.push_back(0);
  pkt.insert(pkt.end(), ans.begin(), ans.end());
  if (unicast) {
    sendto(fd, pkt.data(), pkt.size(), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
  } else {
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(kPort);
    inet_pton(AF_INET, kGroup, &dst.sin_addr);
    sendto(fd, pkt.data(), pkt.size(), 0, reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
  }
}

// 处理一条查询：命中 _sendspin._tcp 相关问题名就应答
void handle_adv_query(int fd, const uint8_t *data, size_t len, const sockaddr_in &from,
                      const AdvertiseCfg &cfg, const std::string &ip) {
  if (len < 12) return;
  uint16_t flags = static_cast<uint16_t>((data[2] << 8) | data[3]);
  if (flags & 0x8000) return;  // 是应答不是查询
  uint16_t qd = static_cast<uint16_t>((data[4] << 8) | data[5]);
  if (qd == 0) return;
  uint16_t id = static_cast<uint16_t>((data[0] << 8) | data[1]);
  bool from_mdns_port = (ntohs(from.sin_port) == kPort);

  std::string fq_service = lower(cfg.instance + "." + kAdvService);
  std::string fq_host = lower(cfg.instance + ".local");
  std::string svc = lower(kAdvService);

  std::vector<uint8_t> ans;
  uint16_t n = 0;
  bool unicast = false;
  size_t pos = 12;
  for (uint16_t i = 0; i < qd && pos < len; i++) {
    std::string name;
    if (!read_name(data, len, &pos, &name)) return;
    if (pos + 4 > len) return;
    uint16_t qtype = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
    uint16_t qclass = static_cast<uint16_t>((data[pos + 2] << 8) | data[pos + 3]);
    pos += 4;
    bool qu = (qclass & 0x8000) != 0;
    if (qu) unicast = true;
    std::string nm = lower(name);
    if (nm == svc && (qtype == T_PTR || qtype == T_ANY)) {
      put_ptr(&ans, kAdvService, cfg.instance + "." + kAdvService, kTtlOther);
      n++;
    }
    if (nm == fq_service && (qtype == T_SRV || qtype == T_ANY)) {
      put_srv(&ans, cfg.instance + "." + kAdvService, static_cast<uint16_t>(cfg.port),
              cfg.instance + ".local", kTtlOther);
      n++;
      if (!ip.empty()) {
        put_a(&ans, cfg.instance + ".local", ip, kTtlHost);  // 附加记录省一次查询
        n++;
      }
    }
    if (nm == fq_service && (qtype == T_TXT || qtype == T_ANY)) {
      std::vector<std::pair<std::string, std::string>> txt;
      txt.push_back({"path", kAdvPath});
      if (!cfg.friendly.empty()) txt.push_back({"name", cfg.friendly});
      put_txt(&ans, cfg.instance + "." + kAdvService, txt, kTtlOther);
      n++;
    }
    if (nm == fq_host && (qtype == T_A || qtype == T_ANY) && !ip.empty()) {
      put_a(&ans, cfg.instance + ".local", ip, kTtlHost);
      n++;
    }
  }
  if (n == 0) return;
  // 来自 5353 且不是 QU 的查询 → 组播应答（省流量）；其余单播回
  send_records(fd, id, ans, n, unicast || !from_mdns_port, from);
}

// 广播线程主体：announce 3 次（1s 间隔）→ 常驻应答查询
// 建广播 socket。必须在**调用线程**里做（复核确认）：原先放在广播线程里，
// bind 失败只会在线程里悄悄退出，g_adv_run 仍挂着"已广播" —— advertise_start
// 返回 true、之后也永远返回 true，设备不广播且无任何提示。
static bool advertise_open(const AdvertiseCfg &cfg, int *out_fd, std::string *out_ip) {
  *out_ip = pick_local_ip();
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    xz_log::info("[discover] advertise: socket 失败");
    return false;
  }
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
  setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(kPort);
  if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    // 与 mdns.cpp / find_server 的 5353 共存失败 —— 广播没法做，listen 模式也就没意义
    xz_log::info("[discover] advertise: bind 5353 失败（errno=%d）", errno);
    close(fd);
    return false;
  }
  ip_mreq mreq{};
  inet_pton(AF_INET, kGroup, &mreq.imr_multiaddr);
  mreq.imr_interface.s_addr = htonl(INADDR_ANY);
  setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
  unsigned char ttl = 255;
  setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
  int fl = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  *out_fd = fd;
  return true;
}

void advertise_loop(const AdvertiseCfg cfg, int fd, std::string ip,
                    const std::atomic<bool> *run_flag) {
  xz_log::info("[discover] 广播 %s 端口 %d（实例 %s，IP %s）", kAdvService, cfg.port,
         cfg.instance.c_str(), ip.c_str());

  int announce_left = 3;
  long long next_announce = now_ms();
  while (run_flag->load()) {
    long long now = now_ms();
    if (announce_left > 0 && now >= next_announce) {
      std::vector<uint8_t> ans;
      uint16_t n = 0;
      build_records(&ans, &n, cfg, ip, kTtlOther);
      sockaddr_in none{};
      send_records(fd, 0, ans, n, false, none);
      announce_left--;
      next_announce = now + 1000;
    }
    struct pollfd pfd{fd, POLLIN, 0};
    int rc = poll(&pfd, 1, 100);
    if (rc > 0 && (pfd.revents & POLLIN)) {
      uint8_t buf[1500];
      for (;;) {
        sockaddr_in from{};
        socklen_t flen = sizeof(from);
        ssize_t got = recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&from),
                               &flen);
        if (got <= 0) break;
        handle_adv_query(fd, buf, static_cast<size_t>(got), from, cfg, ip);
      }
    }
  }
  // goodbye：TTL=0 让 MA 立刻移除（否则 MA 会缓存 4500s 继续连一个死地址）
  std::vector<uint8_t> ans;
  uint16_t n = 0;
  build_records(&ans, &n, cfg, ip, 0);
  sockaddr_in none{};
  send_records(fd, 0, ans, n, false, none);
  close(fd);
  xz_log::info("[discover] 广播已停止");
}

}  // namespace

bool find_server(Server *out, int timeout_ms, const char *service) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) {
    xz_log::info("[discover] socket 失败");
    return false;
  }
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
  setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(kPort);
  if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    xz_log::info("[discover] bind 5353 失败（本进程 mDNS 广播端占用？）");
    close(fd);
    return false;
  }

  // 加入组播组（任一接口失败不致命）
  ip_mreq mreq{};
  inet_pton(AF_INET, kGroup, &mreq.imr_multiaddr);
  mreq.imr_interface.s_addr = htonl(INADDR_ANY);
  if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
    xz_log::info("[discover] 加入组播组失败（继续尝试）");
  }

  Found found;
  long long deadline_ms = timeout_ms;
  bool sent2 = false;
  if (!send_query(fd, service)) {
    xz_log::info("[discover] 发送查询失败");
  }
  struct timespec t0, tn;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  long long elapsed = 0;
  while (elapsed < deadline_ms) {
    struct pollfd pfd{fd, POLLIN, 0};
    int rc = poll(&pfd, 1, 200);
    if (rc > 0) {
      uint8_t buf[1500];
      ssize_t n = recv(fd, buf, sizeof(buf), 0);
      if (n > 0) parse_packet(buf, static_cast<size_t>(n), &found, service);
    }
    clock_gettime(CLOCK_MONOTONIC, &tn);
    elapsed = (tn.tv_sec - t0.tv_sec) * 1000 + (tn.tv_nsec - t0.tv_nsec) / 1000000;
    if (!sent2 && elapsed > 800) {  // 规范允许丢包，补发一次
      send_query(fd, service);
      sent2 = true;
    }
    // 集齐了就提前返回
    for (auto &inst : found.instances) {
      auto it = found.srv.find(inst);
      if (it == found.srv.end()) continue;
      auto ait = found.a.find(it->second.second);
      if (ait != found.a.end()) {
        out->instance = inst;
        out->port = it->second.first;
        out->ip = ait->second;
        auto tit = found.txt.find(inst);
        if (tit != found.txt.end()) {
          auto pit = tit->second.find("path");
          if (pit != tit->second.end()) out->path = pit->second;
          auto nit = tit->second.find("name");
          if (nit != tit->second.end()) out->name = nit->second;
        }
        close(fd);
        return true;
      }
    }
  }
  close(fd);
  return false;
}

// ---------------------------------------------------------------------------
// 广播（listen 模式）对外接口
// ---------------------------------------------------------------------------
std::atomic<bool> g_adv_run{false};
std::thread g_adv_thread;
std::mutex g_adv_mu;  // start/stop 串行化，防止并发起两个线程

bool advertise_start(const AdvertiseCfg &cfg) {
  std::lock_guard<std::mutex> lk(g_adv_mu);
  if (g_adv_run.load()) return true;  // 已在广播
  if (cfg.instance.empty() || cfg.port <= 0) return false;
  int fd = -1;
  std::string ip;
  // ★ socket/bind 在这里（调用线程）完成：失败如实返回 false，调用方会报
  //   "mDNS 广播启动失败" —— 不会出现"假已广播、设备隐身"的静默故障。
  if (!advertise_open(cfg, &fd, &ip)) return false;
  g_adv_run.store(true);
  g_adv_thread = std::thread(advertise_loop, cfg, fd, ip, &g_adv_run);
  return true;
}

void advertise_stop() {
  std::lock_guard<std::mutex> lk(g_adv_mu);
  if (!g_adv_run.exchange(false)) return;
  if (g_adv_thread.joinable()) g_adv_thread.join();
}

}  // namespace ss_discover
