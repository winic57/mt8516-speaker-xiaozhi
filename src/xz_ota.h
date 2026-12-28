// xz_ota.h —— 官方 OTA / 激活 / 状态持久化
//
// 官方流程（docs/ota.md）：
//   POST ota_url → 200 {websocket{url,token,version}, activation{code,challenge,message}}
//   未绑定：展示 code，轮询 POST <ota_url>/activate（202 等待 / 200 成功）
//   绑定后：重新 query 拿 websocket 配置
//
// 自建模式：不请求 OTA，直接用配置里的 ws_url/ws_token。
#pragma once

#include <string>

#include "xz_config.h"

namespace xz_ota {

enum class Result {
  kOk,          // 配置就绪，可以连 wss
  kActivation,  // 需要用户输入激活码
  kRetry,       // 网络/服务器错误，稍后重试
  kFatal,       // 配置错误，重试无意义
};

struct OtaResult {
  Result result = Result::kRetry;
  bool pending = false;  // activate: 202 等待绑定（继续轮询）
  std::string error;
  int http_status = 0;

  std::string activation_code;
  std::string activation_challenge;
  std::string activation_message;

  std::string ws_url;
  std::string ws_token;
  int ws_version = 1;
  long long server_time_ms = 0;
};

struct State {
  std::string client_id;
  std::string activation_code;
  std::string ws_url;
  std::string ws_token;
  int ws_version = 1;
  bool activated = false;
  long long last_ota_ms = 0;
};

// 读 state.json；生成/补齐 client_id。返回 false 仅表示配置本身非法。
bool init(const xz_config::Config &cfg, std::string *err);

const std::string &device_id();
const std::string &client_id();
const State &state();

// 查询 OTA（official）或直接返回配置（custom）。
OtaResult query(const xz_config::Config &cfg);

// 激活轮询。202 → kActivation（继续等）；200 → kOk；其它 → kRetry。
OtaResult activate(const xz_config::Config &cfg, const std::string &challenge);

bool save_state(const xz_config::Config &cfg);
bool load_state(const xz_config::Config &cfg);

// 测试/诊断
std::string build_ota_body(const xz_config::Config &cfg);
std::string build_ota_url(const xz_config::Config &cfg);

}  // namespace xz_ota
