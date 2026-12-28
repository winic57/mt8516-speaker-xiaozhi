// dlna_net.h —— 平台相关的小工具（POSIX 专属，别放进 dlna_util）
//
// 拆出来的原因（不是洁癖）：dlna_util 里的转义/时间格式/URL 提取是纯逻辑，
// 可以编到 PC 上跑单元测试（tools/test_dlna_logic.cpp）；
// 而 getifaddrs / clock_gettime 这些在 Windows 上没有，
// 与纯逻辑混在一个 .cpp 里就没法在 PC 上编了。
#pragma once

#include <cstdint>
#include <string>

namespace dlna_util {

// 本机在"能到网关"的那块网卡上的 IPv4（跳过回环、169.254 自配地址）。
// 失败返回空串 —— 调用方必须处理：LOCATION 没有 IP 就等于设备不可用。
std::string local_ip();

// HTTP 日期："Sun, 13 Dec 2026 09:31:00 GMT"（SSDP 应答与 GENA 都要）
std::string http_date();

// 单调时钟毫秒（只看间隔，不做绝对时间；设备时间差 6.75 年也不影响它）
int64_t now_ms();

}  // namespace dlna_util
