#include "xz_status.h"

#include "ss_json.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

namespace xz_status {
namespace {

std::string read_file(const char *path) {
  std::ifstream in(path);
  if (!in.is_open()) return "";
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

long long uptime_seconds() {
  std::string s = read_file("/proc/uptime");
  if (s.empty()) return 0;
  double up = std::atof(s.c_str());
  return static_cast<long long>(up);
}

long long mem_available_kb() {
  std::string s = read_file("/proc/meminfo");
  size_t p = s.find("MemAvailable:");
  if (p == std::string::npos) return 0;
  return std::atoll(s.c_str() + p + 13);
}

int wifi_rssi() {
  std::ifstream in("/proc/net/wireless");
  if (!in.is_open()) return 0;
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("wlan0:", 0) != 0) continue;
    float quality = 0, level = 0, noise = 0;
    if (std::sscanf(line.c_str(), "%*s %*s %f %f %f", &quality, &level, &noise) >= 2) {
      return static_cast<int>(level);
    }
  }
  return 0;
}

}  // namespace

std::string json(const std::string &state, int volume, bool muted,
                 const std::string &server, const std::string &area,
                 const Media &media) {
  std::string j = "{";
  j += "\"state\":" + ss_json::quote(state);
  j += ",\"volume\":" + std::to_string(volume);
  j += ",\"muted\":";
  j += (muted ? "true" : "false");
  j += ",\"uptime_s\":" + std::to_string(uptime_seconds());
  j += ",\"rssi\":" + std::to_string(wifi_rssi());
  j += ",\"free_kb\":" + std::to_string(mem_available_kb());
  j += ",\"server\":" + ss_json::quote(server);
  // 区域（客厅/卧室/厨房…）：官方云侧没有专门的定位字段，只能通过本 MCP 工具
  // 的返回让对话侧读到；空字符串 = 未设置。
  j += ",\"area\":" + ss_json::quote(area);
  // 投放音乐状态（P6）：让对话侧知道有没有在放、放的是什么、进度如何，
  // 才能判断该用 pause 还是 resume，或回答"在放什么歌"。
  j += ",\"media\":{\"transport\":" + ss_json::quote(media.transport);
  j += ",\"title\":" + ss_json::quote(media.title);
  j += ",\"position_ms\":" + std::to_string(media.position_ms);
  j += ",\"duration_ms\":" + std::to_string(media.duration_ms);
  j += "}";
  j += "}";
  return j;
}

}  // namespace xz_status
