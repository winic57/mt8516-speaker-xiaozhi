// dlna_http.h —— DMR 的 HTTP 服务端（描述 / SCPD / SOAP 控制 / GENA 事件 / 调试状态）
//
// 为什么自己写而不复用 xz_http：那是**客户端**（只发不收），本模块要当**服务端**
// 收 SUBSCRIBE/UNSUBSCRIBE 这类非标准方法、要处理 chunked 请求体、要并发。
//
// 实测约束（都踩过）：
//   · 有的 App 用 Transfer-Encoding: chunked 且不带 Content-Length → 按长度读会得到空 body；
//   · 手机可能同时开多条连接（订阅 + 控制 + 保活），单线程串行会被一条慢连接堵死；
//   · 但也不能无上限起线程（设备只有 4 核 163MB）→ 并发上限 8，超了直接 503。
#pragma once

#include <string>

namespace dlna_http {

struct Ctx {
  std::string uuid;
  std::string friendly_name;
  std::string host;      // LOCATION 里用的 IP
  int port = 8090;
  bool verbose = false;
};

bool start(const Ctx &ctx);
void stop();

}  // namespace dlna_http
