// dlna_util.h —— DLNA 模块共用的**纯逻辑**小工具（无依赖，可在 PC 上单测）
//
// 平台相关的（本机 IP / HTTP 日期 / 单调时钟）在 dlna_net.h：
// 拆开是为了让本文件能编到 PC 上跑 tools/test_dlna_logic.cpp，
// 而 getifaddrs / clock_gettime 在 Windows 上没有。
#pragma once

#include <cstdint>
#include <string>

namespace dlna_util {

// XML 文本转义：& < > " '
std::string xml_escape(const std::string &s);

// XML 实体反转义：命名实体 + &#123; + &#x7B;（数字实体必须支持 ——
// 实测网易云的 DIDL 标题用 &#26228; 这种形式，不解就是乱码）
std::string xml_unescape(const std::string &s);

// UTF-8 编码一个码点（xml_unescape 内部用，也供别处拼中文）
void append_utf8(std::string *out, uint32_t cp);

std::string to_lower(const std::string &s);
std::string trim(const std::string &s);

// 毫秒 → "H+:MM:SS"（AVTransport 的 RelTime / TrackDuration 格式，不带小数）
std::string fmt_hms(int64_t ms);

// "H+:MM:SS[.F+]" → 毫秒；解析失败返回 -1
int64_t parse_hms(const std::string &s);

// ---- DIDL / URL 处理（从 soap 层提出来，因为①可单测 ②P3 嗅探要复用）----

// 把 xmlns / xmlns:xx="..." 整段剔除。
// 为什么必须剔：它的**值**就是一个 http URL（http://purl.org/dc/elements/1.1/），
// 2026-12-13 实测把命名空间当成音频地址，导致播放全错。
std::string strip_xmlns(const std::string &s);

// 看起来像音频链接（后缀命中 .mp3/.flac/...，且后缀后面是结尾或 ? & #）
bool is_audio_url(const std::string &u);

// 在一段（已反转义的）文本里找第一个 http(s) 地址，剔除命名空间域，
// 优先返回音频后缀的那个。这是 URL 兜底的最后一层：
// 有的 App 把地址只塞在 DIDL 里、连 <res> 都不给。
std::string first_http_url(const std::string &raw);

}  // namespace dlna_util
