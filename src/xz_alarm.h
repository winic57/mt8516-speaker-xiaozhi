// xz_alarm.h —— 本地闹钟/提醒（持久化 /data/xiaozhi/alarms.conf，纯本地时间判定）
#pragma once

#include <string>

namespace xz_alarm {
// 仅宿主 run 线程调用。初始化加载持久表；扫描 Web/TCP 控制面投递的一次性命令并处理到期。
void init(const std::string &path);
void tick();
// 线程安全只读快照，供 xz_report 拼 JSON（[] 或 [{id,enabled,time,repeat,date,label}]）。
std::string list_json();
// 仅宿主 run 线程调用：立即播一组本地双音测试铃，不新增/触发任何计划任务。
void ring_test();
}  // namespace xz_alarm
