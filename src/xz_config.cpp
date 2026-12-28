#include "xz_config.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unistd.h>

#include "xz_log.h"
#include "wake_words.h"

namespace xz_config {
namespace {

std::string trim(const std::string &s) {
  size_t a = 0;
  while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) a++;
  size_t b = s.size();
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) b--;
  return s.substr(a, b - a);
}

// 去掉行内注释：仅当 '#' 前面是空白时截断，避免误伤 token/URL
std::string strip_comment(const std::string &s) {
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '#' && (i == 0 || std::isspace(static_cast<unsigned char>(s[i - 1])))) {
      return s.substr(0, i);
    }
  }
  return s;
}

std::string unquote(const std::string &s) {
  if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                        (s.front() == '\'' && s.back() == '\''))) {
    return s.substr(1, s.size() - 2);
  }
  return s;
}

// UTF-8 安全截断到 max_bytes（不把多字节字符切半）—— 用于 area 的 64 字节上限
std::string clip_utf8(const std::string &s, size_t max_bytes) {
  if (s.size() <= max_bytes) return s;
  size_t n = max_bytes;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
  return s.substr(0, n);
}

std::vector<std::string> split_bar(const std::string &s) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == '|') {
      out.push_back(trim(cur));
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  out.push_back(trim(cur));
  return out;
}

int to_int(const std::string &s, int def) {
  if (s.empty()) return def;
  errno = 0;
  char *end = nullptr;
  long v = std::strtol(s.c_str(), &end, 10);
  if (end == s.c_str() || *end != '\0' || errno == ERANGE || v < INT_MIN || v > INT_MAX) return def;
  return static_cast<int>(v);
}

float to_float(const std::string &s, float def) {
  if (s.empty()) return def;
  errno = 0;
  char *end = nullptr;
  float v = std::strtof(s.c_str(), &end);
  if (end == s.c_str() || *end != '\0' || errno == ERANGE || !std::isfinite(v)) return def;
  return v;
}

}  // namespace

bool load(const char *path, Config *out, std::string *err) {
  if (out == nullptr) return false;
  *out = Config();
  if (path == nullptr) return true;

  std::ifstream in(path);
  if (!in.is_open()) {
    // 文件不存在 = 全部用默认值，不算错误。
    // 注意：此处 xz_log 可能尚未 init，warn 会走 stderr（启动脚本已重定向到文件）。
    xz_log::warn("config: 文件不存在，全部使用内置默认值: %s", path);
    if (err) *err = std::string("配置不存在，使用默认值: ") + path;
    return true;
  }

  std::string line;
  int lineno = 0;
  int bad_lines = 0;
  bool thresh_set = false;
  while (std::getline(in, line)) {
    lineno++;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    line = trim(strip_comment(line));
    if (line.empty()) continue;

    size_t eq = line.find('=');
    if (eq == std::string::npos) {
      // 阶段 2：一行写错不该让整台设备起不来。跳过并告警，其余行照常解析。
      // 但如果大面积出错（比如整份文件用了 ':' 分隔），说明格式整体错了，
      // 需要显式报错提醒，避免"静默用默认值"掩盖问题。
      if (bad_lines == 0) {
        xz_log::warn("config: 第 %d 行缺少 '='，已跳过: %s", lineno, line.c_str());
      }
      if (++bad_lines > 5) {
        xz_log::error("config: 已跳过 %d 行无效内容，配置文件格式可能整体错误", bad_lines);
        if (err) *err = "配置文件格式错误（多行缺少 '='）";
        return false;
      }
      continue;
    }
    std::string key = trim(line.substr(0, eq));
    std::string val = unquote(trim(line.substr(eq + 1)));
    if (key.empty()) continue;

    if (key == "server_mode") out->server_mode = val;
    else if (key == "ota_url") out->ota_url = val;
    else if (key == "ws_url") out->ws_url = val;
    else if (key == "ws_token") out->ws_token = val;
    else if (key == "protocol_version") out->protocol_version = to_int(val, 1);
    else if (key == "device_id") out->device_id = val;
    else if (key == "client_id") out->client_id = val;
    else if (key == "area") out->area = val;
    else if (key == "user_agent") out->user_agent = val;
    else if (key == "mic_dev") out->mic_dev = val;
    else if (key == "spk_dev") out->spk_dev = val;
    else if (key == "prompt_dir") out->prompt_dir = val;
    else if (key == "wake_words_file") out->wake_words_file = val;
    else if (key == "wake_words") out->wake_words = split_bar(val);
    else if (key == "wake_thresh") {
      std::vector<std::string> parts = split_bar(val);
      out->wake_thresh.clear();
      for (const auto &p : parts) out->wake_thresh.push_back(to_float(p, 0.25f));
      thresh_set = true;
    }
    else if (key == "doa_fallback") out->doa_fallback = to_float(val, 0.0f);
    else if (key == "continuous") out->continuous = to_int(val, 1);
    else if (key == "listen_nospeech_ms") out->listen_nospeech_ms = to_int(val, 8000);
    else if (key == "listen_max_ms") out->listen_max_ms = to_int(val, 30000);
    else if (key == "reply_wait_ms") out->reply_wait_ms = to_int(val, 30000);
    else if (key == "full_duplex") {
      out->full_duplex = to_int(val, 0) != 0 ? 1 : 0;
    } else if (key == "aec") {
      out->aec = to_int(val, out->aec) != 0 ? 1 : 0;
    } else if (key == "server_aec") {
      out->server_aec = to_int(val, 0) != 0 ? 1 : 0;
    } else if (key == "vad_vendor") {
      out->vad_vendor = to_int(val, 0) != 0 ? 1 : 0;
    } else if (key == "vad_lib") {
      out->vad_lib = val;
    } else if (key == "vad_model") {
      out->vad_model = val;
    } else if (key == "acoustic_calib") {
      out->acoustic_calib = to_int(val, 1) != 0 ? 1 : 0;
    } else if (key == "acoustic_calib_file") {
      out->acoustic_calib_file = val;
    } else if (key == "interrupt_vad") {
      out->interrupt_vad = to_int(val, 0) != 0 ? 1 : 0;
    } else if (key == "interrupt_frames") {
      out->interrupt_frames = to_int(val, 6);
    } else if (key == "interrupt_cooldown_ms") {
      out->interrupt_cooldown_ms = to_int(val, 1500);
    } else if (key == "aec_model1") {
      out->aec_model1 = val;
    } else if (key == "aec_model2") {
      out->aec_model2 = val;
    } else if (key == "listen_voice_rms") {
      out->listen_voice_rms = to_int(val, 600);
      // 钳位：手误写成 0 会让"有人说话"永远检测不到；写成 80000 则永远静默。
      if (out->listen_voice_rms < 100 || out->listen_voice_rms > 5000) {
        fprintf(stderr, "[config] 警告: listen_voice_rms=%d 超出 [100,5000]，已钳位\n",
                out->listen_voice_rms);
        out->listen_voice_rms = out->listen_voice_rms < 100 ? 100 : 5000;
      }
    }
    else if (key == "listen_debug") out->listen_debug = to_int(val, 0);
    else if (key == "interrupt_voice") out->interrupt_voice = to_int(val, 1) != 0 ? 1 : 0;
    else if (key == "session_single_listen_start")
      out->session_single_listen_start = to_int(val, 1) != 0 ? 1 : 0;
    else if (key == "dump_uplink") out->dump_uplink = to_int(val, 0) != 0 ? 1 : 0;
    else if (key == "mcp_expose") {
      out->mcp_expose = val;
      if (out->mcp_expose != "minimal" && out->mcp_expose != "full") {
        fprintf(stderr, "[config] 警告: mcp_expose=%s 无效，回退 minimal\n", val.c_str());
        out->mcp_expose = "minimal";
      }
    }
    else if (key == "wake_prompt_wav") out->wake_prompt_wav = val;
    else if (key == "esphome_wake_prompt_wav") out->esphome_wake_prompt_wav = val;
    else if (key == "prompt_guard_ms") out->prompt_guard_ms = to_int(val, -1);
    // 2026-11-27 起废弃：窗口语义从"绝对时长"改为"无人开口 + 硬顶 + 等回复"。
    // 这里仍解析（避免旧配置报错），但值不生效，必须打告警，
    // 否则用户改了配置却不生效、又看不到提示。
    else if (key == "continuous_timeout" || key == "wake_listen_timeout") {
      fprintf(stderr,
              "[config] 警告: %s 已废弃并被忽略；请改用 listen_nospeech_ms / "
              "listen_max_ms / reply_wait_ms\n",
              key.c_str());
    }
    else if (key == "exit_words") out->exit_words = split_bar(val);
    else if (key == "exit_words_extra") out->exit_words_extra = split_bar(val);
    else if (key == "duck_volume") {
      // 已废弃（2026-12-13）：这个键从 0.4.0 起就没接线（只解析、只打印），
      // 真正生效的是 dlna_duck。这里保留识别，是为了给老 conf 一条明确告警 ——
      // 直接删掉解析会让"配置里有、实际无效"变成静默，比报错更难查。
      // 注意：此时 xz_log 可能尚未 init，warn 会走 stderr（启动脚本已重定向到日志）。
      xz_log::warn("config: duck_volume 已废弃、不再生效（对话时音乐音量请用 dlna_duck）");
    }
    else if (key == "volume") out->volume = to_int(val, 50);
    else if (key == "allow_reboot") out->allow_reboot = to_int(val, 0);
    // ---- DLNA / DMR ----
    else if (key == "dlna") out->dlna = to_int(val, out->dlna);
    else if (key == "dlna_port") out->dlna_port = to_int(val, 8090);
    else if (key == "dlna_name") out->dlna_name = val;
    else if (key == "dlna_duck") out->dlna_duck = to_float(val, 0.2f);
    else if (key == "dlna_log") out->dlna_log = to_int(val, 0);
    // ---- Sendspin（Music Assistant 推流播放端）----
    else if (key == "sendspin") out->sendspin = to_int(val, 1);
    else if (key == "sendspin_port") out->sendspin_port = to_int(val, 8928);
    else if (key == "sendspin_name") out->sendspin_name = val;
    else if (key == "sendspin_gain_db") out->sendspin_gain_db = to_float(val, -6.0f);
    else if (key == "sendspin_sync") out->sendspin_sync = to_int(val, 1);
    // ---- 蓝牙音箱（A2DP SINK，桥接到统一音频总线）----
    else if (key == "bt_speaker") out->bt_speaker = to_int(val, 1);
    else if (key == "bt_name") out->bt_name = val;
    // ---- 融合：ESPHome API ----
    else if (key == "xiaozhi") out->xiaozhi = to_int(val, 1) != 0 ? 1 : 0;
    else if (key == "esphome") out->esphome = to_int(val, 1) != 0 ? 1 : 0;
    else if (key == "esphome_port") out->esphome_port = to_int(val, 6053);
    else if (key == "bt_proxy") out->bt_proxy = to_int(val, 0);
    else if (key == "esphome_name") out->esphome_name = val;
    else if (key == "esphome_friendly_name") out->esphome_friendly_name = val;
    else if (key == "esphome_wake_word") out->esphome_wake_word = val;
    else if (key == "xiaozhi_wake_word") out->xiaozhi_wake_word = val;
    else if (key == "wake_key_backend") out->wake_key_backend = val;
    else if (key == "rt_capture") out->rt_capture = to_int(val, 0);
    else if (key == "rt_encode") out->rt_encode = to_int(val, 0);
    else if (key == "webui_url") out->webui_url = val;
    else if (key == "activate_page_port") out->activate_page_port = to_int(val, 8080);
    else if (key == "activation_voice") out->activation_voice = to_int(val, 1);
    else if (key == "activation_voice_gap_ms")
      out->activation_voice_gap_ms = to_int(val, 2000);
    else if (key == "activation_voice_volume")
      out->activation_voice_volume = to_int(val, 50);
    else if (key == "activation_prompt_dir") out->activation_prompt_dir = val;
    else if (key == "log_file") out->log_file = val;
    else if (key == "log_max_kb") out->log_max_kb = to_int(val, 2048);
    else if (key == "http_timeout_ms") out->http_timeout_ms = to_int(val, 10000);
    else if (key == "state_file") out->state_file = val;
    // 未知键：忽略（向前兼容）
  }

  // 区域名：UTF-8 安全截断到 64 字节（写太长也不阻断启动）
  out->area = clip_utf8(out->area, 64);

  if (out->wake_words.size() == 1 && out->wake_words[0].empty()) {
    out->wake_words.clear();
  }
  if (out->wake_words.empty()) {
    out->wake_words.push_back("xiao zhi xiao zhi");
  }
  if (!thresh_set || out->wake_thresh.size() != out->wake_words.size()) {
    out->wake_thresh.assign(out->wake_words.size(), 0.25f);
  }
  if (out->protocol_version < 1 || out->protocol_version > 3) {
    out->protocol_version = 1;
  }
  if (out->server_mode != "official" && out->server_mode != "custom") {
    out->server_mode = "official";
  }
  if (out->activation_prompt_dir.empty()) {
    out->activation_prompt_dir = out->prompt_dir + "/activation";
  }
  if (out->activation_voice_gap_ms < 0) out->activation_voice_gap_ms = 0;
  if (out->activation_voice_volume < 1) out->activation_voice_volume = 1;
  if (out->activation_voice_volume > 100) out->activation_voice_volume = 100;

  // 退出词合并：内置列表 + 用户追加（去重，保持内置在前）。
  // 用户要求内置的不可删除/修改，所以这里只做"追加"，不做"覆盖"。
  for (const auto &w : out->exit_words_extra) {
    if (w.empty()) continue;
    bool dup = false;
    for (const auto &e : out->exit_words) {
      if (e == w) { dup = true; break; }
    }
    if (!dup) out->exit_words.push_back(w);
  }

  // ---- 阶段 2：关键项校验（只降级，不阻断启动）----
  if (out->dlna_port < 1024 || out->dlna_port > 65535) {
    xz_log::warn("config: dlna_port=%d 非法，回默认 8090", out->dlna_port);
    out->dlna_port = 8090;
  }
  if (out->dlna != 0 && out->dlna != 1) {
    xz_log::warn("config: dlna=%d 非法，回默认 1", out->dlna);
    out->dlna = 1;
  }
  if (out->dlna_duck < 0.f || out->dlna_duck > 1.f) {
    xz_log::warn("config: dlna_duck=%.2f 越界，回默认 0.20", out->dlna_duck);
    out->dlna_duck = 0.2f;
  }
  // ---- Sendspin（只校验、失败降级，不阻断启动）----
  if (out->sendspin != 0 && out->sendspin != 1) {
      xz_log::warn("config: sendspin=%d 非法，回默认 1", out->sendspin);
      out->sendspin = 1;
  }
  if (out->sendspin_port < 1024 || out->sendspin_port > 65535) {
    xz_log::warn("config: sendspin_port=%d 非法，回默认 8928", out->sendspin_port);
    out->sendspin_port = 8928;
  }
  if (out->sendspin_gain_db < -30.f || out->sendspin_gain_db > 12.f) {
    xz_log::warn("config: sendspin_gain_db=%.1f 越界，回默认 -6.0",
                 static_cast<double>(out->sendspin_gain_db));
    out->sendspin_gain_db = -6.0f;
  }
  if (out->sendspin_sync != 0 && out->sendspin_sync != 1) {
    xz_log::warn("config: sendspin_sync=%d 非法，回默认 1", out->sendspin_sync);
    out->sendspin_sync = 1;
  }
  out->sendspin_name = clip_utf8(out->sendspin_name, 64);
  if (out->bt_speaker != 0 && out->bt_speaker != 1) {
    xz_log::warn("config: bt_speaker=%d 非法，回默认 1", out->bt_speaker);
    out->bt_speaker = 1;
  }
  out->bt_name = clip_utf8(out->bt_name, 48);
  if (out->bt_speaker != 0 && out->bt_proxy != 0) {
    xz_log::warn("config: 蓝牙音箱(A2DP SINK)与实验性蓝牙代理不能同时启用，bt_proxy 按关闭处理");
    out->bt_proxy = 0;
  }
  // ---- ESPHome（只校验、失败降级，不阻断小智）----
  if (out->esphome != 0 && out->esphome != 1) {
    xz_log::warn("config: esphome=%d 非法，回默认 0", out->esphome);
    out->esphome = 0;
  }
  if (out->esphome_port < 1024 || out->esphome_port > 65535) {
    xz_log::warn("config: esphome_port=%d 非法，回默认 6053", out->esphome_port);
    out->esphome_port = 6053;
  }
  if (out->bt_proxy != 0 && out->bt_proxy != 1) {
    xz_log::warn("config: bt_proxy=%d 非法，回默认 0", out->bt_proxy);
    out->bt_proxy = 0;
  }
  if (out->bt_proxy && !out->esphome) {
    xz_log::warn("config: bt_proxy=1 需要 esphome=1，已关闭蓝牙代理");
    out->bt_proxy = 0;
  }
  out->esphome_name = clip_utf8(out->esphome_name, 63);
  out->esphome_friendly_name = clip_utf8(out->esphome_friendly_name, 64);
  out->esphome_wake_word = clip_utf8(out->esphome_wake_word, 64);
  out->xiaozhi_wake_word = clip_utf8(out->xiaozhi_wake_word, 64);
  // 两个助手必须各有独立、可命中的唤醒词：词名必须存在于当前词表且二者不能相同。
  // Web保存已拒绝冲突；这里兜住手改配置/旧配置，避免按路由顺序让其中一个永远失效。
  {
    const wake_words::LoadResult ww = wake_words::load(out->wake_words_file);
    auto exists = [&](const std::string &n) {
      for (const auto &e : ww.words) if (e.name == n) return true;
      return false;
    };
    auto pick_other = [&](const std::string &avoid, const std::string &prefer) {
      if (prefer != avoid && exists(prefer)) return prefer;
      for (const auto &e : ww.words) if (e.name != avoid) return e.name;
      return avoid;
    };
    if (!exists(out->xiaozhi_wake_word)) {
      xz_log::warn("config: 小智唤醒词「%s」不在词表，回默认", out->xiaozhi_wake_word.c_str());
      out->xiaozhi_wake_word = pick_other("", "小智小智");
    }
    if (!exists(out->esphome_wake_word)) {
      xz_log::warn("config: ESPHome唤醒词「%s」不在词表，回默认", out->esphome_wake_word.c_str());
      out->esphome_wake_word = pick_other(out->xiaozhi_wake_word, "天猫精灵");
    }
    if (out->esphome_wake_word == out->xiaozhi_wake_word) {
      const std::string bad = out->esphome_wake_word;
      out->esphome_wake_word = pick_other(out->xiaozhi_wake_word, "天猫精灵");
      if (out->esphome_wake_word == out->xiaozhi_wake_word) {
        xz_log::error("config: 词表没有第二个可用唤醒词，ESPHome与小智仍同为「%s」", bad.c_str());
      } else {
        xz_log::warn("config: 小智与ESPHome唤醒词不能相同，ESPHome已改为「%s」",
                     out->esphome_wake_word.c_str());
      }
    }
  }
  if (out->wake_key_backend != "xiaozhi" && out->wake_key_backend != "esphome" &&
      out->wake_key_backend != "last") {
    xz_log::warn("config: wake_key_backend=%s 非法，回默认 xiaozhi",
                 out->wake_key_backend.c_str());
    out->wake_key_backend = "xiaozhi";
  }
  // 对外名称规则：基础名按MAC后六位自动生成，投放协议各自带可读后缀：
  //   DLNA -> <基础名>-DLNA；MA(Sendspin) -> <基础名>-MA；AirPlay -> <基础名>-AirPlay。
  // 手工填写的协议名保持原样；dlna_name作为基础名时，MA/AirPlay仍由它派生后缀。
  // 蓝牙不属于这三条投放通道，继续用不带协议后缀的基础名。
  {
    std::string base = out->dlna_name;
    if (base.empty()) {
      std::string tail;
      for (char c : read_wlan_mac()) {
        if (std::isxdigit(static_cast<unsigned char>(c))) {
          tail.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
      }
      if (tail.size() > 6) tail = tail.substr(tail.size() - 6);
      base = tail.empty() ? "小智音箱" : ("小智音箱-" + tail);
    }
    base = clip_utf8(base, 48);
    if (out->dlna_name.empty()) out->dlna_name = base + "-DLNA";
    if (out->sendspin_name.empty()) out->sendspin_name = base + "-MA";
    if (out->bt_name.empty()) out->bt_name = base;
  }
  if (out->log_max_kb < 64) {
    xz_log::warn("config: log_max_kb=%d 过小，回默认 2048", out->log_max_kb);
    out->log_max_kb = 2048;
  }
  if (out->listen_nospeech_ms <= 0) {
    xz_log::warn("config: listen_nospeech_ms=%d 非法，回默认 8000", out->listen_nospeech_ms);
    out->listen_nospeech_ms = 8000;
  }
  if (out->listen_max_ms <= 0) {
    xz_log::warn("config: listen_max_ms=%d 非法，回默认 30000", out->listen_max_ms);
    out->listen_max_ms = 30000;
  }
  if (out->reply_wait_ms <= 0) {
    xz_log::warn("config: reply_wait_ms=%d 非法，回默认 30000", out->reply_wait_ms);
    out->reply_wait_ms = 30000;
  }
  if (out->full_duplex != 0 && out->full_duplex != 1) out->full_duplex = 0;
  // 非法值回默认（1 = 加载 + 按需运行）
  if (out->aec != 0 && out->aec != 1) out->aec = 1;
  // AEC 模型不可读时自动关闭：否则 open 失败会让 AEC 静默不工作，
  // 表现为"配了 aec=1 但没消回声"，比直接关掉更难排查。
  if (out->aec && !out->aec_model1.empty() && ::access(out->aec_model1.c_str(), R_OK) != 0) {
    xz_log::warn("config: AEC 模型不可读（%s），已自动关闭 aec",
                 out->aec_model1.c_str());
    out->aec = 0;
  }
  if (out->ws_url.empty()) {
    // official 模式下 ws_url 本来就要等 OTA 下发，这里为空是正常的，
    // 报 E 会让每次启动都出现一条假错误（实测 21 次启动 21 条）。
    if (out->server_mode == "official") {
      xz_log::info("config: ws_url 为空，等 OTA 下发（official 模式正常）");
    } else {
      xz_log::error("config: ws_url 为空，无法连接服务器（激活流程可能仍可用）");
    }
  }
  return true;
}

std::string read_wlan_mac() {
  std::ifstream in("/sys/class/net/wlan0/address");
  if (!in.is_open()) return "";
  std::string s;
  std::getline(in, s);
  s = trim(s);
  if (s.size() != 17) return "";
  return s;
}

}  // namespace xz_config
