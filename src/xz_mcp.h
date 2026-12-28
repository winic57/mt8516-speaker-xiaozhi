// xz_mcp.h —— 设备端 MCP server（legacy 2024-11-05 + modern 2026-07-28）
//
// 官方 mcp-protocol.md：
//   legacy: initialize → tools/list → tools/call
//   modern: server/discover → tools/list(带 _meta) → tools/call
// 只注册 X1 真实具备的工具：音量/静音/灯环/状态/重启/投放音乐暂停续播。
#pragma once

#include <functional>
#include <string>

namespace xz_mcp {

// 暴露级别：minimal 只给"读状态 + 调音量"三件，full 再加静音/灯环。
// 依据：设备工具与 HA 工具混在同一个函数列表里给 LLM 选，
// 每多一个语义重叠的工具就多一分选错概率（实测"关灯"被选成 set_mute）。
enum class Expose { kMinimal, kFull };

struct Context {
  std::function<bool(int)> set_volume;          // 0..100
  std::function<int()> get_volume;
  std::function<bool(bool)> set_mute;
  std::function<bool()> get_mute;
  std::function<bool(int, int, int)> set_led_color;
  std::function<bool(const std::string &)> set_led_state;
  std::function<std::string()> get_status;      // 返回 JSON 文本
  // 投放音乐控制（DLNA）：MCP 的 pause/resume 工具（P6，2026-12-16）
  std::function<bool()> pause_music;            // 暂停正在播放的音乐
  std::function<bool()> resume_music;           // 从暂停点续播
  std::function<bool()> reboot;
  bool allow_reboot = false;
  Expose expose = Expose::kMinimal;
};

// 当前配置下会暴露给服务端的工具名（逗号分隔），仅供启动日志使用。
std::string exposed_tool_names(const Context &ctx);

class Server {
 public:
  void set_context(const Context &ctx) { ctx_ = ctx; }
  // 处理一条 {"type":"mcp",...} 原始 JSON。
  // 返回：JSON-RPC payload（不带外层 type/session_id）；空表示通知、无需回复。
  // session_id 由外层取出，回包时原样带回。
  std::string handle(const std::string &raw_json, std::string *session_id);

 private:
  Context ctx_;
};

}  // namespace xz_mcp
