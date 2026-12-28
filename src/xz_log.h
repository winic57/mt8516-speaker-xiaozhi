// xz_log.h —— 线程安全日志（写文件 + 轮转，stderr 兜底）
//
// 为什么不用 syslog：设备上 syslog 由原厂服务管理，重启后可能丢；x1va 的
// 经验是自管文件 + 限长轮转最可靠（/data 只有 100MB）。
#pragma once

#include <cstddef>

namespace xz_log {

// path 为空或打开失败 → 只写 stderr。
// max_kb=0 → 默认 2048KB；超过后轮转为 <path>.1（覆盖旧 .1）。
void init(const char *path, size_t max_kb = 2048);
void close();

// 0=debug 1=info 2=warn 3=error
void set_level(int level);
int level();

void debug(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void info(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void warn(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

}  // namespace xz_log
