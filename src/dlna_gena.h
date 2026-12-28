// dlna_gena.h —— GENA 事件订阅与通知（UPnP 的 eventing）
//
// 手机端靠它拿到"正在播放/暂停/音量变了"。不实现它的后果实测过：
// App 连上来、订阅、但状态永远是初始值，界面就卡在"已连接"，用户以为设备坏了。
//
// 发送策略：调用方（SOAP 层）只管喊 notify_xxx()，真正的 HTTP 投递在一条
// 专用线程上按队列顺序做 —— 保证同一订阅者的 SEQ 严格递增（pupnp 会校验 SEQ）。
#pragma once

#include <string>

namespace dlna_gena {

enum class Svc { kAvt, kRc, kCm };

const char *svc_name(Svc s);
// "AVTransport" → kAvt；未知返回 false
bool svc_from_name(const std::string &name, Svc *out);

struct SubscribeResult {
  int code = 200;       // 200 成功；412 表示 SID 不存在（renew 时）
  std::string sid;
  std::string timeout;  // 回给客户端的 TIMEOUT 头，如 "Second-1800"
};

// 新建订阅（callback 形如 http://ip:port/path）或续订（sid 非空）
SubscribeResult subscribe(Svc svc, const std::string &callback,
                          const std::string &timeout_hdr);
SubscribeResult renew(const std::string &sid, const std::string &timeout_hdr);
int unsubscribe(const std::string &sid);   // 未知 SID 也回 200（容忍旧进程的 SID）

// 状态变更通知（异步，立即返回）
void notify_transport();
void notify_volume();

void start();
void stop();

int subscriber_count();

}  // namespace dlna_gena
