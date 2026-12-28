#include "xz_mcp.h"

#include "ss_json.h"
#include "xz_log.h"

#include <cmath>
#include <climits>
#include <cstdio>
#include <string>

#include "build_defs.h"

#ifndef XZ_VERSION
#define XZ_VERSION "0.1.0"
#endif

namespace xz_mcp {
namespace {

std::string get_str(const ss_json::ValuePtr &obj, const char *key) {
  if (!obj || !obj->is_object()) return "";
  auto v = obj->get(key);
  return (v && v->is_string()) ? v->str : "";
}

int get_int(const ss_json::ValuePtr &obj, const char *key, int def) {
  if (!obj || !obj->is_object()) return def;
  auto v = obj->get(key);
  if (!v || v->type != ss_json::Value::kNumber || !std::isfinite(v->num) ||
      std::floor(v->num) != v->num || v->num < static_cast<double>(INT_MIN) ||
      v->num > static_cast<double>(INT_MAX)) return def;
  return static_cast<int>(v->num);
}

bool get_bool(const ss_json::ValuePtr &obj, const char *key, bool def) {
  if (!obj || !obj->is_object()) return def;
  auto v = obj->get(key);
  if (!v) return def;
  if (v->type == ss_json::Value::kBool) return v->b;
  return def;
}

bool id_valid(const ss_json::ValuePtr &id) {
  if (!id) return false;
  if (id->type == ss_json::Value::kString) return true;
  if (id->type == ss_json::Value::kNumber) {
    double d = id->num;
    return std::floor(d) == d && std::fabs(d) <= 9007199254740991.0;
  }
  return false;
}

std::string id_json(const ss_json::ValuePtr &id) {
  if (!id) return "null";
  if (id->type == ss_json::Value::kString) return ss_json::quote(id->str);
  if (id->type == ss_json::Value::kNumber) {
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%.0f", id->num);
    return std::string(buf);
  }
  return "null";
}

std::string ok_result(const std::string &id, const std::string &result) {
  return "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"result\":" + result + "}";
}

std::string error_result(const std::string &id, int code, const std::string &msg) {
  return "{\"jsonrpc\":\"2.0\",\"id\":" + id + ",\"error\":{\"code\":" +
         std::to_string(code) + ",\"message\":" + ss_json::quote(msg) + "}}";
}

std::string version_error(const std::string &id, const std::string &requested) {
  return "{\"jsonrpc\":\"2.0\",\"id\":" + id +
         ",\"error\":{\"code\":-32022,\"message\":\"Unsupported protocol version\","
         "\"data\":{\"supported\":[\"2026-07-28\",\"2024-11-05\"],\"requested\":" +
         ss_json::quote(requested) + "}}}";
}

std::string server_meta() {
  return "{\"io.modelcontextprotocol/serverInfo\":{\"name\":\"dingdong-mini2\",\"version\":\"" XZ_VERSION
         "\"}}";
}

std::string modern_extras() {
  return ",\"resultType\":\"complete\",\"ttlMs\":60000,\"cacheScope\":\"private\","
         "\"_meta\":" +
         server_meta();
}

// 工具表：json 是完整的描述对象，full_only / needs_reboot 决定它在什么配置下暴露。
// 顺序即 tools/list 返回顺序，保持稳定便于日志比对。
struct ToolDef {
  const char *name;
  const char *json;
  bool full_only;
  bool needs_reboot;
};

const ToolDef kToolDefs[] = {
    {"self.audio_speaker.set_volume",
     "{\"name\":\"self.audio_speaker.set_volume\","
     "\"description\":\"Set the speaker volume, 0-100.\","
     "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"volume\":"
     "{\"type\":\"integer\",\"minimum\":0,\"maximum\":100}},\"required\":[\"volume\"]}}",
     false, false},
    {"self.audio_speaker.get_volume",
     "{\"name\":\"self.audio_speaker.get_volume\","
     "\"description\":\"Get the current speaker volume and mute state.\","
     "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}",
     false, false},
    {"self.device.get_status",
     "{\"name\":\"self.device.get_status\","
     "\"description\":\"Get device status as JSON, including the device's room/area location "
     "(\\\"area\\\"), volume, mute state, uptime, Wi-Fi signal, free memory, and current "
     "music playback state (media: transport, title, position_ms, duration_ms).\","
     "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}",
     false, false},
    // 投放音乐控制（DLNA）：pause 暂停正在播放的音乐；resume 从暂停点续播（P6）
    {"self.audio_player.pause",
     "{\"name\":\"self.audio_player.pause\","
     "\"description\":\"Pause the music currently playing on the speaker (DLNA media playback). "
     "Use when the user asks to pause the music.\","
     "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}",
     false, false},
    {"self.audio_player.resume",
     "{\"name\":\"self.audio_player.resume\","
     "\"description\":\"Resume the paused music on the speaker from the paused position "
     "(DLNA media playback). Use when the user asks to continue playing the music.\","
     "\"inputSchema\":{\"type\":\"object\",\"properties\":{}}}",
     false, false},
    // ---- 以下只在 mcp_expose=full 时暴露 ----
    {"self.audio_speaker.set_mute",
     "{\"name\":\"self.audio_speaker.set_mute\","
     "\"description\":\"Mute or unmute the speaker.\","
     "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"mute\":"
     "{\"type\":\"boolean\"}},\"required\":[\"mute\"]}}",
     true, false},
    {"self.led.set_color",
     "{\"name\":\"self.led.set_color\","
     "\"description\":\"Set the LED ring to a solid RGB color.\","
     "\"inputSchema\":{\"type\":\"object\",\"properties\":{"
     "\"r\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},"
     "\"g\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255},"
     "\"b\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":255}},"
     "\"required\":[\"r\",\"g\",\"b\"]}}",
     true, false},
    {"self.led.set_state",
     "{\"name\":\"self.led.set_state\","
     "\"description\":\"Set the LED ring to a named state.\","
     "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"state\":"
     "{\"type\":\"string\",\"enum\":[\"idle\",\"listen\",\"speak\",\"error\",\"off\"]}},"
     "\"required\":[\"state\"]}}",
     true, false},
    // 破坏性操作：即使 full 也要 allow_reboot 才暴露
    {"self.device.reboot",
     "{\"name\":\"self.device.reboot\","
     "\"description\":\"Reboot the device. Requires confirm=true.\","
     "\"inputSchema\":{\"type\":\"object\",\"properties\":{\"confirm\":"
     "{\"type\":\"boolean\"}},\"required\":[\"confirm\"]}}",
     true, true},
};

bool tool_exposed(const Context &ctx, const ToolDef &t) {
  if (t.needs_reboot && !ctx.allow_reboot) return false;
  if (t.full_only && ctx.expose != Expose::kFull) return false;
  return true;
}

std::string build_tools_json(const Context &ctx) {
  std::string out = "[";
  bool first = true;
  for (const auto &t : kToolDefs) {
    if (!tool_exposed(ctx, t)) continue;
    if (!first) out += ",";
    out += t.json;
    first = false;
  }
  out += "]";
  return out;
}

bool tool_name_exposed(const Context &ctx, const std::string &name) {
  for (const auto &t : kToolDefs) {
    if (name == t.name) return tool_exposed(ctx, t);
  }
  return false;  // 未注册的工具一律拒绝
}

std::string exposed_names(const Context &ctx) {
  std::string s;
  for (const auto &t : kToolDefs) {
    if (!tool_exposed(ctx, t)) continue;
    if (!s.empty()) s += ", ";
    s += t.name;
  }
  return s;
}

struct CallResult {
  bool ok = false;
  std::string text;
};

CallResult call_tool(const Context &ctx, const std::string &name,
                     const ss_json::ValuePtr &args) {
  CallResult r;
  if (name == "self.audio_speaker.set_volume") {
    int v = get_int(args, "volume", -1);
    if (v < 0 || v > 100) {
      r.text = "volume must be 0..100";
      return r;
    }
    if (!ctx.set_volume) {
      r.text = "set_volume unavailable";
      return r;
    }
    r.ok = ctx.set_volume(v);
    r.text = r.ok ? "true" : "set_volume failed";
    return r;
  }
  if (name == "self.audio_speaker.get_volume") {
    int v = ctx.get_volume ? ctx.get_volume() : 0;
    bool m = ctx.get_mute ? ctx.get_mute() : false;
    r.ok = true;
    r.text = "{\"volume\":" + std::to_string(v) + ",\"muted\":" + (m ? "true" : "false") + "}";
    return r;
  }
  if (name == "self.audio_speaker.set_mute") {
    auto mv = args ? args->get("mute") : nullptr;
    if (!mv || mv->type != ss_json::Value::kBool) {
      r.text = "mute must be boolean";
      return r;
    }
    if (!ctx.set_mute) {
      r.text = "set_mute unavailable";
      return r;
    }
    r.ok = ctx.set_mute(mv->b);
    r.text = r.ok ? "true" : "set_mute failed";
    return r;
  }
  if (name == "self.led.set_color") {
    int rr = get_int(args, "r", -1);
    int gg = get_int(args, "g", -1);
    int bb = get_int(args, "b", -1);
    if (rr < 0 || rr > 255 || gg < 0 || gg > 255 || bb < 0 || bb > 255) {
      r.text = "r/g/b must be 0..255";
      return r;
    }
    if (!ctx.set_led_color) {
      r.text = "set_led_color unavailable";
      return r;
    }
    r.ok = ctx.set_led_color(rr, gg, bb);
    r.text = r.ok ? "true" : "set_led_color failed";
    return r;
  }
  if (name == "self.led.set_state") {
    std::string s = get_str(args, "state");
    if (s != "idle" && s != "listen" && s != "speak" && s != "error" && s != "off") {
      r.text = "state must be idle|listen|speak|error|off";
      return r;
    }
    if (!ctx.set_led_state) {
      r.text = "set_led_state unavailable";
      return r;
    }
    r.ok = ctx.set_led_state(s);
    r.text = r.ok ? "true" : "set_led_state failed";
    return r;
  }
  if (name == "self.device.get_status") {
    if (!ctx.get_status) {
      r.text = "get_status unavailable";
      return r;
    }
    r.ok = true;
    r.text = ctx.get_status();
    return r;
  }
  if (name == "self.audio_player.pause") {
    if (!ctx.pause_music) {
      r.text = "pause unavailable";
      return r;
    }
    r.ok = ctx.pause_music();
    r.text = r.ok ? "true" : "no music is playing";
    return r;
  }
  if (name == "self.audio_player.resume") {
    if (!ctx.resume_music) {
      r.text = "resume unavailable";
      return r;
    }
    r.ok = ctx.resume_music();
    r.text = r.ok ? "true" : "no paused music to resume";
    return r;
  }
  if (name == "self.device.reboot") {
    if (!get_bool(args, "confirm", false)) {
      r.text = "confirm=true required";
      return r;
    }
    if (!ctx.allow_reboot) {
      r.text = "reboot disabled by config";
      return r;
    }
    if (!ctx.reboot) {
      r.text = "reboot unavailable";
      return r;
    }
    r.ok = ctx.reboot();
    r.text = r.ok ? "true" : "reboot failed";
    return r;
  }
  r.text = "unknown tool";
  return r;
}

// 解析 params._meta 的版本；返回 false 表示版本不受支持（err 里是 requested）
bool parse_modern(const ss_json::ValuePtr &params, bool *modern, std::string *err,
                  bool *missing_meta) {
  *modern = false;
  *missing_meta = true;
  if (!params || !params->is_object()) return true;
  auto meta = params->get("_meta");
  if (!meta) return true;
  if (!meta->is_object()) {
    *err = "invalid _meta";
    return false;
  }
  auto ver = meta->get("io.modelcontextprotocol/protocolVersion");
  // 仅progressToken等扩展字段的_meta是合法legacy请求；只有出现协议版本键才进入modern校验。
  if (!ver) return true;
  *missing_meta = false;
  if (!ver->is_string()) {
    *err = "missing protocolVersion";
    return false;
  }
  if (ver->str == "2026-07-28") {
    // modern 请求必须带 clientCapabilities（官方 mcp-protocol.md §3）
    auto caps = meta->get("io.modelcontextprotocol/clientCapabilities");
    if (!caps || !caps->is_object()) {
      *err = "missing clientCapabilities";
      return false;
    }
    *modern = true;
    return true;
  }
  if (ver->str == "2024-11-05") {
    *modern = false;
    return true;
  }
  *err = ver->str;
  return false;
}

}  // namespace

std::string Server::handle(const std::string &raw_json, std::string *session_id) {
  ss_json::ValuePtr root;
  if (!ss_json::parse(raw_json, &root) || !root || !root->is_object()) {
    return error_result("null", -32700, "parse error");
  }
  if (session_id) *session_id = get_str(root, "session_id");

  auto payload = root->get("payload");
  if (!payload || !payload->is_object()) {
    return error_result("null", -32600, "invalid payload");
  }

  std::string method = get_str(payload, "method");
  auto idv = payload->get("id");
  if (!idv) {
    // 通知：按规范不回复
    return "";
  }
  if (!id_valid(idv)) {
    return error_result("null", -32600, "invalid id");
  }
  const std::string id = id_json(idv);
  auto params = payload->get("params");
  // 留痕：官方云调用过哪些 MCP 方法/工具（验证 area 只能经 get_status 拿到）。
  if (method == "tools/call") {
    xz_log::info("mcp: tools/call %s", get_str(params, "name").c_str());
  } else if (method != "notifications/initialized" && method != "ping") {
    xz_log::info("mcp: %s", method.c_str());
  }

  if (method == "server/discover") {
    bool modern = false, missing = true;
    std::string verr;
    if (!parse_modern(params, &modern, &verr, &missing)) {
      if (verr == "invalid _meta" || verr == "missing protocolVersion" ||
          verr == "missing clientCapabilities") {
        return error_result(id, -32602, verr);
      }
      return version_error(id, verr);
    }
    if (missing) return error_result(id, -32602, "missing _meta");
    if (!modern) return version_error(id, "2024-11-05");

    std::string result = "{\"resultType\":\"complete\","
                         "\"supportedVersions\":[\"2026-07-28\",\"2024-11-05\"],"
                         "\"capabilities\":{\"tools\":{}},"
                         "\"ttlMs\":60000,\"cacheScope\":\"private\","
                         "\"_meta\":" +
                         server_meta() + "}";
    return ok_result(id, result);
  }

  if (method == "initialize") {
    std::string pv = get_str(params, "protocolVersion");
    if (pv.empty()) pv = "2024-11-05";
    if (pv != "2024-11-05" && pv != "2026-07-28") {
      return version_error(id, pv);
    }
    std::string result =
        "{\"protocolVersion\":\"" + pv +
        "\",\"capabilities\":{\"tools\":{}},"
      "\"serverInfo\":{\"name\":\"dingdong-mini2\",\"version\":\"" XZ_VERSION "\"}}";
    return ok_result(id, result);
  }

  if (method == "ping") {
    return ok_result(id, "{}");
  }

  if (method == "tools/list") {
    bool modern = false, missing = true;
    std::string verr;
    if (!parse_modern(params, &modern, &verr, &missing)) {
      if (verr == "invalid _meta" || verr == "missing protocolVersion" ||
          verr == "missing clientCapabilities") {
        return error_result(id, -32602, verr);
      }
      return version_error(id, verr);
    }
    std::string result = std::string("{\"tools\":") + build_tools_json(ctx_);
    if (modern) result += modern_extras();
    result += "}";
    return ok_result(id, result);
  }

  if (method == "tools/call") {
    bool modern = false, missing = true;
    std::string verr;
    if (!parse_modern(params, &modern, &verr, &missing)) {
      if (verr == "invalid _meta" || verr == "missing protocolVersion" ||
          verr == "missing clientCapabilities") {
        return error_result(id, -32602, verr);
      }
      return version_error(id, verr);
    }

    std::string name = get_str(params, "name");
    if (name.empty()) return error_result(id, -32602, "missing tool name");
    // 未暴露的工具一律拒绝执行：列表里没有的，调用也不能通。
    // 只改 tools/list 不改这里的话，历史会话/手工构造的请求仍能触发隐藏工具。
    if (!tool_name_exposed(ctx_, name)) {
      return error_result(id, -32602, "unknown tool");
    }
    auto args = params ? params->get("arguments") : nullptr;

    CallResult cr = call_tool(ctx_, name, args);
    if (cr.ok) {
      std::string result = "{\"content\":[{\"type\":\"text\",\"text\":" +
                           ss_json::quote(cr.text) + "}],\"isError\":false";
      if (modern) result += modern_extras();
      result += "}";
      return ok_result(id, result);
    }

    // modern：工具执行失败用 isError=true；legacy：-32603
    if (modern) {
      std::string result = "{\"content\":[{\"type\":\"text\",\"text\":" +
                           ss_json::quote(cr.text) + "}],\"isError\":true";
      result += modern_extras();
      result += "}";
      return ok_result(id, result);
    }
    return error_result(id, -32603, cr.text);
  }

  return error_result(id, -32601, "method not found: " + method);
}

std::string exposed_tool_names(const Context &ctx) { return exposed_names(ctx); }

}  // namespace xz_mcp
