// 本地网络可达性：只查内核默认路由+接口状态，不做DNS/公网探测，不阻塞唤醒热路径。
#pragma once

namespace xz_net {
// true = 存在非回环默认路由，且该接口UP+RUNNING并持有IPv4地址。
// 仅表示本地链路/IP可用；公网或HA/小智服务是否可达由各自会话新鲜度判断。
bool online();
}  // namespace xz_net
