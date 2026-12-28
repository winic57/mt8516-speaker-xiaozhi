// ss_discover.h —— mDNS：发现 Sendspin 服务器 / 广播我们自己
//
// 为什么必须有它
// ------------
// Sendspin 规范里没有"填 IP"这回事：地址一律从 mDNS 拿。
//   - 客户端发起模式（connect）：服务器广播 `_sendspin-server._tcp.local`，
//     客户端查这个服务拿到 IP / 端口 / path
//   - 服务端发起模式（listen，规范推荐）：设备广播 `_sendspin._tcp.local`（8928），MA 来连我们
//
// ★ 实测（2026-10-31，007 真机 + MA 2.10.9）：MA 实现了 listen 模式 —— 设备只广播
//   `_sendspin._tcp`（TXT 必须带 path），MA 数秒内就会主动反连。设备因此不需要知道
//   MA 的地址，"不写死 IP"就此达成。
#pragma once

#include <string>

namespace ss_discover {

struct Server {
  std::string ip;                    // IPv4，点分十进制
  int port = 8927;                   // SRV 里的端口
  std::string path = "/sendspin";    // TXT 的 path
  std::string name;                  // TXT 的 name（友好名，可空）
  std::string instance;              // 服务实例名，仅调试用
  bool valid() const { return !ip.empty() && port > 0; }
};

// 查询 `_sendspin-server._tcp.local`，超时内找不到就返回 false。
// timeout_ms 建议 2000~3000（mDNS 要求响应有随机延迟，太快会漏）。
// service 一般传 "_sendspin-server._tcp.local"；
// 探测用时可传别的（例如 "_mass._tcp.local" 看 MA 有没有广播自己）。
bool find_server(Server *out, int timeout_ms = 2500,
                 const char *service = "_sendspin-server._tcp.local");

// ---------------------------------------------------------------------------
// 广播自己（listen 模式）：对齐 aiosendspin/client/listener.py 的行为
// ---------------------------------------------------------------------------
// - 服务类型 `_sendspin._tcp.local`，实例名与主机名都取 instance
//   （listener.py：name = f"{client_id}._sendspin._tcp.local."，server = f"{client_id}.local."）
// - TXT 必须带 `path=/sendspin`（aiosendspin 的 _service_url() 没有它直接不连），
//   `name=<friendly>` 可选（MA 里显示的友好名）
// - 启动后连发 3 次 announce（间隔 1s，zeroconf 标准），之后常驻应答查询
struct AdvertiseCfg {
  std::string instance;   // 服务实例名 = 主机名。listen 模式下用 client_id（如 x1-c83b73）
  std::string friendly;   // TXT 的 name（在 MA 里显示的设备名；空则不带 name 键）
  int port = 8928;        // 本机 WS 监听端口
};

// 启动后台广播线程。false = socket 建不了 / bind 5353 失败。
bool advertise_start(const AdvertiseCfg &cfg);
// 停止线程并注销（send goodbye）。重复调用安全。
void advertise_stop();

}  // namespace ss_discover
