// dlna_ssdp.h —— SSDP（UPnP 发现）：发 NOTIFY 通告 + 应答 M-SEARCH
//
// 报文细节全部对齐 tools/dlna_dmr.py（Python 版已被 Windows/安卓控制点实测验证）：
//   · 6 条通告：rootdevice / uuid / device / 3 个 service
//   · M-SEARCH 应答 7 个头：CACHE-CONTROL / DATE / EXT / LOCATION / SERVER / ST / USN
//     外加 BOOTID / CONFIGID / X-DLNADOC
//   · 应答前按 MX 随机延迟（标准要求，防止网络里所有设备同时回包）
#pragma once

#include <string>

namespace dlna_ssdp {

struct Ctx {
  std::string uuid;      // UDN 值，不带 "uuid:" 前缀
  std::string location;  // http://<ip>:<port>/rootDesc.xml
  bool verbose = false;  // 打每条 M-SEARCH / 应答
};

// 绑 1900/udp + 加入组播 + 起线程。失败返回 false（端口被占时只警告，
// 单播 M-SEARCH 仍然可用 —— 所以"绑不上"不等于"不能被发现"）。
bool start(const Ctx &ctx);
void stop();   // 先发 byebye，再停线程

}  // namespace dlna_ssdp
