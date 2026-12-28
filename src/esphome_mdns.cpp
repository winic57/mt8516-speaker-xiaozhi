// mdns.cpp —— 最小 mDNS/DNS-SD 应答器实现
//
// 参考：RFC 6762（mDNS）、RFC 6763（DNS-SD）。
// 只实现 P1 需要的：解析查询 → 命中记录就回；开机公告 3 次。
#include "esphome_mdns.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace mdns {

namespace {

constexpr const char *kMdnsGroup = "224.0.0.251";
constexpr uint16_t kMdnsPort = 5353;

constexpr uint16_t T_A = 1;
constexpr uint16_t T_PTR = 12;
constexpr uint16_t T_TXT = 16;
constexpr uint16_t T_SRV = 33;
constexpr uint16_t T_ANY = 255;

constexpr uint32_t TTL_HOST = 120;       // A 记录，官方默认 120s
constexpr uint32_t TTL_OTHER = 4500;     // PTR/SRV/TXT 标准 TTL

long long now_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// ---------- 名字编码 ----------
void put_name(std::vector<uint8_t> *out, const std::string &dotted) {
  size_t i = 0;
  while (i < dotted.size()) {
    size_t dot = dotted.find('.', i);
    std::string label = dotted.substr(i, (dot == std::string::npos) ? std::string::npos : dot - i);
    if (!label.empty()) {
      if (label.size() > 63) label.resize(63);
      out->push_back(static_cast<uint8_t>(label.size()));
      out->insert(out->end(), label.begin(), label.end());
    }
    if (dot == std::string::npos) break;
    i = dot + 1;
  }
  out->push_back(0);
}

std::string lower(const std::string &s) {
  std::string r = s;
  for (char &c : r) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return r;
}

// 读名字（支持压缩指针）
bool read_name(const uint8_t *p, size_t len, size_t *pos, std::string *out, int depth = 0) {
  if (depth > 8) return false;
  std::string name;
  size_t i = *pos;
  bool jumped = false;
  size_t resume = 0;
  while (i < len) {
    uint8_t l = p[i];
    if (l == 0) {
      i++;
      break;
    }
    if ((l & 0xC0) == 0xC0) {
      if (i + 1 >= len) return false;
      size_t off = ((static_cast<size_t>(l & 0x3F)) << 8) | p[i + 1];
      if (!jumped) {
        resume = i + 2;
        jumped = true;
      }
      size_t sub = off;
      std::string tail;
      if (!read_name(p, len, &sub, &tail, depth + 1)) return false;
      if (!name.empty() && !tail.empty()) name += ".";
      name += tail;
      i = resume;
      *pos = i;
      *out = name;
      return true;
    }
    if (i + 1 + l > len) return false;
    if (!name.empty()) name += ".";
    name.append(reinterpret_cast<const char *>(p + i + 1), l);
    i += 1 + l;
  }
  *pos = i;
  *out = name;
  return true;
}

// ---------- 记录写入 ----------
void put_rr_header(std::vector<uint8_t> *out, const std::string &name, uint16_t type, uint32_t ttl,
                   bool cache_flush, uint16_t rdlen) {
  put_name(out, name);
  out->push_back(static_cast<uint8_t>(type >> 8));
  out->push_back(static_cast<uint8_t>(type));
  // class: IN(1) + 最高位 cache-flush
  uint16_t cls = 0x8001;
  if (!cache_flush) cls = 0x0001;
  out->push_back(static_cast<uint8_t>(cls >> 8));
  out->push_back(static_cast<uint8_t>(cls));
  out->push_back(static_cast<uint8_t>(ttl >> 24));
  out->push_back(static_cast<uint8_t>(ttl >> 16));
  out->push_back(static_cast<uint8_t>(ttl >> 8));
  out->push_back(static_cast<uint8_t>(ttl));
  out->push_back(static_cast<uint8_t>(rdlen >> 8));
  out->push_back(static_cast<uint8_t>(rdlen));
}

void put_ptr(std::vector<uint8_t> *out, const std::string &name, const std::string &target) {
  std::vector<uint8_t> rdata;
  put_name(&rdata, target);
  put_rr_header(out, name, T_PTR, TTL_OTHER, false, static_cast<uint16_t>(rdata.size()));
  out->insert(out->end(), rdata.begin(), rdata.end());
}

void put_srv(std::vector<uint8_t> *out, const std::string &name, uint16_t port,
             const std::string &target) {
  std::vector<uint8_t> rdata;
  rdata.push_back(0);  // priority hi
  rdata.push_back(0);  // priority lo
  rdata.push_back(0);  // weight hi
  rdata.push_back(0);  // weight lo
  rdata.push_back(static_cast<uint8_t>(port >> 8));
  rdata.push_back(static_cast<uint8_t>(port));
  put_name(&rdata, target);
  put_rr_header(out, name, T_SRV, TTL_OTHER, true, static_cast<uint16_t>(rdata.size()));
  out->insert(out->end(), rdata.begin(), rdata.end());
}

void put_txt(std::vector<uint8_t> *out, const std::string &name,
             const std::vector<std::pair<std::string, std::string>> &kv) {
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
  put_rr_header(out, name, T_TXT, TTL_OTHER, true, static_cast<uint16_t>(rdata.size()));
  out->insert(out->end(), rdata.begin(), rdata.end());
}

void put_a(std::vector<uint8_t> *out, const std::string &name, const std::string &ip) {
  in_addr addr{};
  if (inet_pton(AF_INET, ip.c_str(), &addr) != 1) return;
  put_rr_header(out, name, T_A, TTL_HOST, true, 4);
  const uint8_t *b = reinterpret_cast<const uint8_t *>(&addr.s_addr);
  out->insert(out->end(), b, b + 4);
}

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
    // 优先 wlan/eth
    std::string ifname = p->ifa_name ? p->ifa_name : "";
    if (ifname.rfind("wl", 0) == 0 || ifname.rfind("eth", 0) == 0) {
      best = buf;
      break;
    }
    if (best.empty()) best = buf;
  }
  freeifaddrs(ifa);
  return best;
}

}  // namespace

std::string MakeConfigHash(const std::string &material) {
  uint32_t h = 2166136261u;
  for (unsigned char c : material) {
    h ^= c;
    h *= 16777619u;
  }
  char buf[9];
  snprintf(buf, sizeof(buf), "%08x", h);
  return buf;
}

Responder::~Responder() { stop(); }

bool Responder::start(const Config &cfg) {
  cfg_ = cfg;
  ip_ = pick_local_ip();
  fq_host_ = cfg_.hostname + ".local";
  fq_service_ = cfg_.instance + "._esphomelib._tcp.local";
  if (ip_.empty()) {
    printf("[mdns] warning: no non-loopback IPv4 found\n");
  }

  fd_ = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd_ < 0) {
    perror("[mdns] socket");
    return false;
  }
  int one = 1;
  setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_REUSEPORT
  setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
#endif

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(kMdnsPort);
  if (bind(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    perror("[mdns] bind 5353");
    close(fd_);
    fd_ = -1;
    return false;
  }

  ip_mreq mreq{};
  inet_pton(AF_INET, kMdnsGroup, &mreq.imr_multiaddr);
  mreq.imr_interface.s_addr = htonl(INADDR_ANY);
  if (setsockopt(fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
    perror("[mdns] join group");
  }
  unsigned char ttl = 255;
  setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
  unsigned char loop = 1;
  setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));

  int fl = fcntl(fd_, F_GETFL, 0);
  fcntl(fd_, F_SETFL, fl | O_NONBLOCK);

  announce_left_ = 3;
  next_announce_ms_ = now_ms();
  printf("[mdns] started: host=%s ip=%s service=%s port=%u\n", fq_host_.c_str(), ip_.c_str(),
         fq_service_.c_str(), cfg_.api_port);
  return true;
}

void Responder::stop() {
  if (fd_ >= 0) {
    ip_mreq mreq{};
    inet_pton(AF_INET, kMdnsGroup, &mreq.imr_multiaddr);
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(fd_, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
    close(fd_);
  }
  fd_ = -1;
}

void Responder::send_response(uint16_t id, bool unicast, const sockaddr_in &to,
                              const std::vector<uint8_t> &answers, uint16_t ancount) {
  if (fd_ < 0 || answers.empty() || ancount == 0) return;
  std::vector<uint8_t> pkt;
  pkt.reserve(answers.size() + 12);
  pkt.push_back(static_cast<uint8_t>(id >> 8));
  pkt.push_back(static_cast<uint8_t>(id));
  pkt.push_back(0x84);  // QR=1 AA=1
  pkt.push_back(0x00);
  pkt.push_back(0);  // qdcount
  pkt.push_back(0);
  pkt.push_back(static_cast<uint8_t>(ancount >> 8));
  pkt.push_back(static_cast<uint8_t>(ancount));
  pkt.push_back(0);  // nscount
  pkt.push_back(0);
  pkt.push_back(0);  // arcount
  pkt.push_back(0);
  pkt.insert(pkt.end(), answers.begin(), answers.end());

  if (unicast) {
    sendto(fd_, pkt.data(), pkt.size(), 0, reinterpret_cast<const sockaddr *>(&to), sizeof(to));
  } else {
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(kMdnsPort);
    inet_pton(AF_INET, kMdnsGroup, &dst.sin_addr);
    sendto(fd_, pkt.data(), pkt.size(), 0, reinterpret_cast<const sockaddr *>(&dst), sizeof(dst));
  }
}

void Responder::send_announcement() {
  std::vector<uint8_t> ans;
  uint16_t n = 0;
  put_ptr(&ans, "_esphomelib._tcp.local", fq_service_);
  n++;
  put_srv(&ans, fq_service_, cfg_.api_port, fq_host_);
  n++;
  std::vector<std::pair<std::string, std::string>> txt = {
      {"friendly_name", cfg_.instance},
      {"version", cfg_.version},
      {"config_hash", cfg_.config_hash},
      {"mac", cfg_.mac},
      {"platform", cfg_.platform},
      {"board", cfg_.board},
      {"network", cfg_.network},
      {"api_encryption_supported", "Noise_NNpsk0_25519_ChaChaPoly_SHA256"},
  };
  put_txt(&ans, fq_service_, txt);
  n++;
  if (!ip_.empty()) {
    put_a(&ans, fq_host_, ip_);
    n++;
  }
  sockaddr_in none{};
  send_response(0, false, none, ans, n);
}

void Responder::handle_packet(const uint8_t *data, size_t len, const sockaddr_in &from) {
  if (len < 12) return;
  uint16_t flags = static_cast<uint16_t>((data[2] << 8) | data[3]);
  if (flags & 0x8000) return;  // 是应答，不是查询
  uint16_t qd = static_cast<uint16_t>((data[4] << 8) | data[5]);
  if (qd == 0) return;
  uint16_t id = static_cast<uint16_t>((data[0] << 8) | data[1]);
  bool from_mdns_port = (ntohs(from.sin_port) == kMdnsPort);

  std::vector<std::pair<std::string, std::pair<uint16_t, bool>>> qs;  // name,(type,QU)
  size_t pos = 12;
  for (uint16_t i = 0; i < qd && pos < len; i++) {
    std::string name;
    if (!read_name(data, len, &pos, &name)) return;
    if (pos + 4 > len) return;
    uint16_t qtype = static_cast<uint16_t>((data[pos] << 8) | data[pos + 1]);
    uint16_t qclass = static_cast<uint16_t>((data[pos + 2] << 8) | data[pos + 3]);
    pos += 4;
    bool qu = (qclass & 0x8000) != 0;
    qs.push_back({name, {qtype, qu}});
  }

  std::vector<uint8_t> ans;
  uint16_t n = 0;
  bool unicast = false;

  for (const auto &q : qs) {
    const std::string nm = lower(q.first);
    const uint16_t qt = q.second.first;
    if (q.second.second) unicast = true;

    if (nm == "_services._dns-sd._udp.local" && (qt == T_PTR || qt == T_ANY)) {
      put_ptr(&ans, "_services._dns-sd._udp.local", "_esphomelib._tcp.local");
      n++;
    }
    if (nm == "_esphomelib._tcp.local" && (qt == T_PTR || qt == T_ANY)) {
      put_ptr(&ans, "_esphomelib._tcp.local", fq_service_);
      n++;
    }
    if (nm == lower(fq_service_) && (qt == T_SRV || qt == T_ANY)) {
      put_srv(&ans, fq_service_, cfg_.api_port, fq_host_);
      n++;
      if (!ip_.empty()) {
        put_a(&ans, fq_host_, ip_);  // 附加记录，帮客户端省一次查询
        n++;
      }
    }
    if (nm == lower(fq_service_) && (qt == T_TXT || qt == T_ANY)) {
      std::vector<std::pair<std::string, std::string>> txt = {
          {"friendly_name", cfg_.instance}, {"version", cfg_.version},
          {"config_hash", cfg_.config_hash}, {"mac", cfg_.mac},
          {"platform", cfg_.platform},      {"board", cfg_.board},
          {"network", cfg_.network},        {"api_encryption_supported", "Noise_NNpsk0_25519_ChaChaPoly_SHA256"},
      };
      put_txt(&ans, fq_service_, txt);
      n++;
    }
    if (nm == lower(fq_host_) && (qt == T_A || qt == T_ANY) && !ip_.empty()) {
      put_a(&ans, fq_host_, ip_);
      n++;
    }
  }

  if (n == 0) return;
  // 来自 5353 且不是 QU 的查询 → 组播应答（省流量）；其余单播回
  send_response(id, unicast || !from_mdns_port, from, ans, n);
}

void Responder::loop_once() {
  if (fd_ < 0) return;

  // 公告（开机发 3 次，间隔 1s）
  long long now = now_ms();
  if (announce_left_ > 0 && now >= next_announce_ms_) {
    send_announcement();
    announce_left_--;
    next_announce_ms_ = now + 1000;
  }

  pollfd pfd{};
  pfd.fd = fd_;
  pfd.events = POLLIN;
  if (poll(&pfd, 1, 0) <= 0) return;
  if (!(pfd.revents & POLLIN)) return;

  uint8_t buf[1500];
  for (;;) {
    sockaddr_in from{};
    socklen_t fl = sizeof(from);
    ssize_t got = recvfrom(fd_, buf, sizeof(buf), 0, reinterpret_cast<sockaddr *>(&from), &fl);
    if (got <= 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) return;
      return;
    }
    handle_packet(buf, static_cast<size_t>(got), from);
  }
}

}  // namespace mdns
