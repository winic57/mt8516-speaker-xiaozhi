// dlna_soap.h —— SOAP 控制面（UPnP AV 的 3 个 service）
#pragma once

#include <string>

namespace dlna_soap {

struct Result {
  int code = 200;    // HTTP 状态码；UPnP 的错误一律走 500 + SOAP Fault
  int upnp_code = 0; // 500 时带出 UPnP 错误码（701/714/…），只用于日志
  std::string body;  // 完整响应 XML（成功是 ActionResponse，失败是 Fault）
};

// service: "AVTransport" / "RenderingControl" / "ConnectionManager"
// action_hint: SOAPACTION 头里的动作名（可能为空，此时从 body 里推）
// body: 请求体原文
// client_ip: 仅用于日志（判断是哪个 App/哪台设备）
Result invoke(const std::string &service, const std::string &action_hint,
              const std::string &body, const std::string &client_ip);

// 生成一个 SOAP Fault（也给 http 层用于"未知 service"这类前置错误）
std::string fault(int code, const std::string &desc);

}  // namespace dlna_soap
