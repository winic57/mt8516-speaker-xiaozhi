// dlna_desc.h —— 设备描述与三份 SCPD 的 XML 生成
//
// 为什么单独一个文件：这些 XML 是"协议契约"，会被所有控制点读取并校验，
// 跟 SSDP/HTTP/SOAP 的逻辑分开，改的时候不容易误伤。
// 内容与 tools/dlna_dmr.py 里的完全一致（Python 版已用 50 条断言验过）。
#pragma once

#include <string>

namespace dlna_desc {

// SSDP 应答与 HTTP 响应里必须一致的 SERVER 头。
// 两处写同一个常量：万一不一致，有的控制点会把它当成两台设备（或拒绝）。
const char *server_header();
// UPnP 设备类型 / DLNA 文档版本，SSDP 的 NT 与 X-DLNADOC 都用它
const char *device_type();
const char *dlna_doc();

// 设备描述：deviceType / friendlyName / UDN / dlna:X_DLNADOC + 三个 service 条目
std::string root(const std::string &friendly_name, const std::string &uuid,
                 const std::string &host, int port);

// 三份 SCPD（actionList + serviceStateTable）
std::string avt_scpd();   // AVTransport:1
std::string rc_scpd();    // RenderingControl:1
std::string cm_scpd();    // ConnectionManager:1

// ConnectionManager::GetProtocolInfo 的 Sink 列表。
// ★ 这份列表就是"承诺书"（DLNA 认证要求 PROT-01/05）：写进去的必须真能放。
//   2026-12-13 真机实测后定为：MP3 / AAC(MP4) / FLAC / WAV + DLNA 强制基线 audio/L16。
//   加 audio/mp4 的原因：网易云只给 AAC 且不看这份列表（方案 §6.1）。
std::string sink_protocol_info();

}  // namespace dlna_desc
