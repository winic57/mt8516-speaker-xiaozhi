// xz_status.h —— MCP self.device.get_status 的 JSON
#pragma once

#include <string>

namespace xz_status {

// 投放音乐状态（来自 xz_dlna::status()）。
// transport 取值：PLAYING / PAUSED_PLAYBACK / STOPPED / NO_MEDIA_PRESENT。
// 未启用 DLNA 或没投过音乐时为空串/0。
struct Media {
  std::string transport;
  std::string title;
  int position_ms = 0;
  int duration_ms = 0;
};

// area：设备所在区域（配置 area，已按 UTF-8 截到 64 字节；空=未设置）
std::string json(const std::string &state, int volume, bool muted,
                 const std::string &server, const std::string &area,
                 const Media &media = Media());

}  // namespace xz_status
