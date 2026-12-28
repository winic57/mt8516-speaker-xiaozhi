// xz_timesync.h —— 启动时最小 SNTPv3 校时（仅依赖 libc，rootfs 无需 ntpdate）
#pragma once

namespace xz_timesync {
// 仅当系统时间明显早于 2024 年时联网校时；成功设置 CLOCK_REALTIME 返回 true。
// 网络不可用/超时只返回 false，不阻断助手启动。
bool sync_if_needed(int timeout_ms = 1500);
}  // namespace xz_timesync
