// xz_report.h —— 把设备状态每秒推给 x1-webui（替代原来的内置 8080 页面）
//
// 为什么是"推"而不是"被拉"：
//   webui 是独立进程，必须能在 xiaozhi 挂掉时照样打开（显示"设备未上报"）。
//   由 xiaozhi 主动 POST，双方都不用为对方维护 server，xiaozhi 侧也不需要监听端口。
//
// 协议：POST <webui_url>/api/report，body 为一个 JSON 对象（webui 只校验格式，不解析）
// 频率：每 1 秒一次；失败时只在"正常→失败"和"失败→恢复"两个时刻各打一条日志。
#pragma once

#include <string>

namespace xz_session {
class Session;  // 前向声明，避免头文件互相包含
}

namespace xz_report {

struct Info {
  std::string device_id;
  std::string area;      // 设备所在区域（配置 area，空=未设置）
  std::string code;      // 6 位激活码；空 = 已激活
  std::string status;    // "waiting" | "activated" | "error"
  std::string server;    // ws url
  std::string message;   // 附加信息
};

// webui_url 为空 = 关闭上报（默认）。返回 false 表示没启动。
bool start(const std::string &webui_url, const Info &info);
void update(const Info &info);
void attach(xz_session::Session *session);
void stop();

}  // namespace xz_report
