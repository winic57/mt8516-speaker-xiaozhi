#include "xz_ota.h"

#include "ss_json.h"
#include "xz_http.h"
#include "xz_log.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include "build_defs.h"

#ifndef XZ_VERSION
#define XZ_VERSION "0.1.0"
#endif

namespace xz_ota {
namespace {

std::string g_device_id;
std::string g_client_id;
State g_state;

long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

bool random_bytes(unsigned char *buf, size_t n) {
  FILE *f = std::fopen("/dev/urandom", "rb");
  if (f == nullptr) return false;
  size_t r = std::fread(buf, 1, n, f);
  std::fclose(f);
  return r == n;
}

std::string uuid_v4() {
  unsigned char b[16];
  if (!random_bytes(b, sizeof(b))) {
    // 退化路径：时间 + pid。设备上 /dev/urandom 几乎不会失败。
    unsigned long long t = static_cast<unsigned long long>(now_ms());
    for (size_t i = 0; i < sizeof(b); i++) {
      b[i] = static_cast<unsigned char>((t >> ((i % 8) * 8)) ^ (i * 37));
    }
    xz_log::warn("ota: /dev/urandom 不可用，uuid 使用退化随机");
  }
  b[6] = static_cast<unsigned char>((b[6] & 0x0f) | 0x40);
  b[8] = static_cast<unsigned char>((b[8] & 0x3f) | 0x80);

  char out[37];
  std::snprintf(out, sizeof(out),
                "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10],
                b[11], b[12], b[13], b[14], b[15]);
  return std::string(out);
}

std::vector<std::pair<std::string, std::string>> identity_headers(
    const xz_config::Config &cfg) {
  std::vector<std::pair<std::string, std::string>> h;
  h.emplace_back("Device-Id", g_device_id);
  h.emplace_back("Client-Id", g_client_id);
  h.emplace_back("User-Agent", cfg.user_agent);
  h.emplace_back("Activation-Version", "1");
  h.emplace_back("Accept-Language", "zh-CN");
  h.emplace_back("Content-Type", "application/json");
  return h;
}

std::string get_str(const ss_json::ValuePtr &obj, const char *key) {
  if (!obj || !obj->is_object()) return "";
  auto v = obj->get(key);
  if (v && v->is_string()) return v->str;
  return "";
}

int get_int(const ss_json::ValuePtr &obj, const char *key, int def) {
  if (!obj || !obj->is_object()) return def;
  auto v = obj->get(key);
  if (v && v->type == ss_json::Value::kNumber) return static_cast<int>(v->num);
  return def;
}

long long get_ll(const ss_json::ValuePtr &obj, const char *key, long long def) {
  if (!obj || !obj->is_object()) return def;
  auto v = obj->get(key);
  if (v && v->type == ss_json::Value::kNumber) return static_cast<long long>(v->num);
  return def;
}

}  // namespace

bool load_state(const xz_config::Config &cfg) {
  std::ifstream in(cfg.state_file);
  if (!in.is_open()) return false;
  std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (text.empty()) return false;

  ss_json::ValuePtr root;
  if (!ss_json::parse(text, &root) || !root || !root->is_object()) {
    xz_log::warn("ota: state.json 解析失败，忽略");
    return false;
  }

  g_state.client_id = get_str(root, "client_id");
  g_state.activation_code = get_str(root, "activation_code");
  g_state.ws_url = get_str(root, "ws_url");
  g_state.ws_token = get_str(root, "ws_token");
  g_state.ws_version = get_int(root, "ws_version", 1);
  g_state.last_ota_ms = get_ll(root, "last_ota_ms", 0);
  auto act = root->get("activated");
  g_state.activated = (act && act->type == ss_json::Value::kBool) ? act->b : false;
  return true;
}

bool save_state(const xz_config::Config &cfg) {
  std::string j = "{";
  j += "\"client_id\":" + ss_json::quote(g_state.client_id);
  j += ",\"activation_code\":" + ss_json::quote(g_state.activation_code);
  j += ",\"ws_url\":" + ss_json::quote(g_state.ws_url);
  j += ",\"ws_token\":" + ss_json::quote(g_state.ws_token);
  j += ",\"ws_version\":" + std::to_string(g_state.ws_version);
  j += ",\"activated\":";
  j += (g_state.activated ? "true" : "false");
  j += ",\"last_ota_ms\":" + std::to_string(g_state.last_ota_ms);
  j += "}\n";

  std::ofstream out(cfg.state_file, std::ios::trunc);
  if (!out.is_open()) {
    xz_log::warn("ota: 写 state.json 失败: %s", cfg.state_file.c_str());
    return false;
  }
  out << j;
  return true;
}

bool init(const xz_config::Config &cfg, std::string *err) {
  g_state = State();
  load_state(cfg);

  g_device_id = cfg.device_id;
  if (g_device_id.empty()) g_device_id = xz_config::read_wlan_mac();
  if (g_device_id.empty()) {
    g_device_id = "00:00:00:00:00:00";
    xz_log::warn("ota: 读不到 wlan0 MAC，使用占位 Device-Id（官方绑定会失败）");
    if (err) *err = "读不到 wlan0 MAC";
  }

  if (!cfg.client_id.empty()) {
    g_client_id = cfg.client_id;
  } else if (!g_state.client_id.empty()) {
    g_client_id = g_state.client_id;
  } else {
    g_client_id = uuid_v4();
    xz_log::info("ota: 生成 Client-Id %s", g_client_id.c_str());
  }
  g_state.client_id = g_client_id;

  save_state(cfg);
  xz_log::info("ota: Device-Id=%s Client-Id=%s", g_device_id.c_str(), g_client_id.c_str());
  return true;
}

const std::string &device_id() { return g_device_id; }
const std::string &client_id() { return g_client_id; }
const State &state() { return g_state; }

std::string build_ota_url(const xz_config::Config &cfg) { return cfg.ota_url; }

std::string build_ota_body(const xz_config::Config &cfg) {
  std::string j = "{";
  j += "\"version\":2,";
  j += "\"language\":\"zh-CN\",";
  j += "\"mac_address\":" + ss_json::quote(g_device_id) + ",";
  j += "\"uuid\":" + ss_json::quote(g_client_id) + ",";
  j += "\"chip_model_name\":\"mt8516\",";
  j += "\"application\":{\"name\":\"xiaozhi\",\"version\":\"" XZ_VERSION "\"},";
  j += "\"board\":{\"type\":\"x1\",\"name\":\"x1\",\"manufacturer\":\"Tmall\"},";
  // protocol.features 对齐官方 ota.cc:147（AddClientCapabilities）：
  // 服务端据此决定下发的 websocket.version（v2 才有 timestamp，服务端 AEC 才可能）。
  // 原来这里 aec 写死 false，等于每次都告诉服务端"不需要服务端 AEC"，只能拿到 v1。
  j += "\"protocol\":{\"features\":{\"mcp\":true,\"mcp_20260728\":true,";
  j += "\"udp_probe\":false,\"aec\":";
  j += (cfg.server_aec != 0) ? "true" : "false";
  j += ",\"glyph_push\":false}}";
  j += "}";
  return j;
}

OtaResult query(const xz_config::Config &cfg) {
  OtaResult r;

  if (cfg.server_mode == "custom") {
    if (cfg.ws_url.empty()) {
      r.result = Result::kFatal;
      r.error = "custom 模式缺少 ws_url";
      return r;
    }
    r.result = Result::kOk;
    r.ws_url = cfg.ws_url;
    r.ws_token = cfg.ws_token;
    r.ws_version = cfg.protocol_version;
    xz_log::info("ota: custom 模式，直连 %s", r.ws_url.c_str());
    return r;
  }

  if (cfg.ota_url.empty()) {
    r.result = Result::kFatal;
    r.error = "ota_url 为空";
    return r;
  }

  xz_http::Request req;
  req.method = "POST";
  req.url = cfg.ota_url;
  req.body = build_ota_body(cfg);
  req.headers = identity_headers(cfg);
  req.timeout_ms = cfg.http_timeout_ms;
  req.max_body = 64 * 1024;

  xz_http::Response resp;
  std::string err;
  if (!xz_http::perform(req, &resp, &err)) {
    r.result = Result::kRetry;
    r.error = "OTA 请求失败: " + err;
    return r;
  }
  r.http_status = resp.status;

  if (resp.status != 200) {
    r.result = Result::kRetry;
    r.error = "OTA HTTP " + std::to_string(resp.status);
    std::string head = resp.body.substr(0, 200);
    xz_log::warn("ota: HTTP %d body=%s", resp.status, head.c_str());
    return r;
  }

  ss_json::ValuePtr root;
  if (!ss_json::parse(resp.body, &root) || !root || !root->is_object()) {
    r.result = Result::kRetry;
    r.error = "OTA 响应 JSON 非法";
    return r;
  }

  auto ws = root->get("websocket");
  if (ws && ws->is_object()) {
    r.ws_url = get_str(ws, "url");
    r.ws_token = get_str(ws, "token");
    r.ws_version = get_int(ws, "version", 1);
  }

  auto act = root->get("activation");
  if (act && act->is_object()) {
    r.activation_code = get_str(act, "code");
    r.activation_challenge = get_str(act, "challenge");
    r.activation_message = get_str(act, "message");
  }

  auto st = root->get("server_time");
  if (st && st->is_object()) {
    r.server_time_ms = get_ll(st, "timestamp", 0);
  }

  if (r.ws_version < 1 || r.ws_version > 3) r.ws_version = 1;

  g_state.last_ota_ms = now_ms();
  if (!r.activation_code.empty()) {
    r.result = Result::kActivation;
    g_state.activation_code = r.activation_code;
    xz_log::info("ota: 未绑定，激活码 %s", r.activation_code.c_str());
  } else if (!r.ws_url.empty()) {
    r.result = Result::kOk;
    g_state.ws_url = r.ws_url;
    g_state.ws_token = r.ws_token;
    g_state.ws_version = r.ws_version;
    g_state.activated = true;
    g_state.activation_code.clear();
    xz_log::info("ota: 配置就绪 %s (v%d)", r.ws_url.c_str(), r.ws_version);
  } else {
    r.result = Result::kRetry;
    r.error = "OTA 响应既无 websocket 也无 activation";
    std::string head = resp.body.substr(0, 200);
    xz_log::warn("ota: 响应异常 %s", head.c_str());
  }

  save_state(cfg);
  return r;
}

OtaResult activate(const xz_config::Config &cfg, const std::string &challenge) {
  (void)challenge;  // v1 的 activate body 是 {}，challenge 只用于进入轮询
  OtaResult r;

  std::string url = cfg.ota_url;
  if (url.empty()) {
    r.result = Result::kFatal;
    r.error = "ota_url 为空";
    return r;
  }
  if (url.back() == '/') {
    url += "activate";
  } else {
    url += "/activate";
  }

  xz_http::Request req;
  req.method = "POST";
  req.url = url;
  req.body = "{}";
  req.headers = identity_headers(cfg);
  req.timeout_ms = cfg.http_timeout_ms;
  req.max_body = 8 * 1024;

  xz_http::Response resp;
  std::string err;
  if (!xz_http::perform(req, &resp, &err)) {
    r.result = Result::kRetry;
    r.error = "activate 请求失败: " + err;
    return r;
  }
  r.http_status = resp.status;

  if (resp.status == 200) {
    r.result = Result::kOk;
    g_state.activated = true;
    g_state.activation_code.clear();
    save_state(cfg);
    xz_log::info("ota: 激活成功");
    return r;
  }
  if (resp.status == 202) {
    r.result = Result::kActivation;
    r.pending = true;
    r.error = "等待绑定";
    return r;
  }

  r.result = Result::kRetry;
  r.error = "activate HTTP " + std::to_string(resp.status);
  std::string head = resp.body.substr(0, 200);
  xz_log::warn("ota: activate HTTP %d body=%s", resp.status, head.c_str());
  return r;
}

}  // namespace xz_ota
