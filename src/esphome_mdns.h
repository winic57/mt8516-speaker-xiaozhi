// mdns.h —— 最小可用 mDNS/DNS-SD 应答器（零依赖，不引入 avahi）
//
// 只做 HA 发现需要的那几条记录（依据官方 mdns_component.cpp）：
//   PTR  _services._dns-sd._udp.local        -> _esphomelib._tcp.local
//   PTR  _esphomelib._tcp.local              -> <instance>._esphomelib._tcp.local
//   SRV  <instance>._esphomelib._tcp.local   -> <host>.local:<api_port>
//   TXT  <instance>._esphomelib._tcp.local   -> version/config_hash/mac/board/platform/network/friendly_name
//   A    <host>.local                        -> 本机 IPv4
//
// 设备上没有 avahi（实测），所以这里自己实现。冲突检测留到 P6（见 docs/05 的 FR-81）。
#ifndef X1VA_MDNS_H
#define X1VA_MDNS_H

#include <netinet/in.h>

#include <cstdint>
#include <string>
#include <vector>

namespace mdns {

struct Config {
  std::string hostname;    // "x1-va"（不含 .local）
  std::string instance;    // 服务实例名，通常用 friendly_name
  uint16_t api_port = 6053;
  std::string version;     // 声称的 esphome 版本
  std::string config_hash; // 配置不变则不变，否则 HA 会反复提示更新
  std::string mac;         // AA:BB:CC:DD:EE:FF
  std::string board;       // 如 "mt8167"
  std::string platform = "MT8167";
  std::string network = "wifi";
};

class Responder {
 public:
  ~Responder();

  bool start(const Config &cfg);
  // 非阻塞：处理收到的查询、按计划发公告。建议 50–100ms 调一次。
  void loop_once();
  void stop();

  bool running() const { return fd_ >= 0; }
  // 本机用于 A 记录的 IPv4（点分十进制），失败返回空
  const std::string &local_ip() const { return ip_; }

 private:
  void handle_packet(const uint8_t *data, size_t len, const struct sockaddr_in &from);
  void send_announcement();
  void send_response(uint16_t id, bool unicast, const struct sockaddr_in &to,
                     const std::vector<uint8_t> &answers, uint16_t ancount);

  int fd_ = -1;
  Config cfg_;
  std::string ip_;
  std::string fq_host_;      // x1-va.local
  std::string fq_service_;   // <instance>._esphomelib._tcp.local
  long long next_announce_ms_ = 0;
  int announce_left_ = 0;
};

// FNV-1a 32bit，用于生成稳定的 config_hash
std::string MakeConfigHash(const std::string &material);

}  // namespace mdns

#endif  // X1VA_MDNS_H
