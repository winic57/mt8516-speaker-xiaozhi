#include "conf_file.h"

#include "util.h"

#include <cctype>
#include <cerrno>
#include <cstdio>

namespace xw {
namespace {

size_t comment_pos(const std::string &raw) {
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '#' && (i == 0 || std::isspace(static_cast<unsigned char>(raw[i - 1]))))
      return i;
  }
  return raw.size();
}

std::string decode_value(const std::string &raw, size_t eq) {
  const size_t ce = comment_pos(raw);
  if (eq >= ce) return "";
  std::string v = trim(raw.substr(eq + 1, ce - eq - 1));
  if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') ||
                        (v.front() == '\'' && v.back() == '\'')))
    v = trim(v.substr(1, v.size() - 2));
  return v;
}

}  // namespace

bool ConfFile::load(const std::string &path, std::string *err) {
  path_ = path;
  entries_.clear();
  loaded_ = false;

  std::string data;
  if (!read_file(path, &data, 1u << 20)) {
    if (errno == ENOENT) {
      loaded_ = true;  // 首次配置：空表可读取/保存，保存时原子创建
      return true;
    }
    if (err != nullptr) *err = "读取失败: " + path;
    return false;
  }
  if (data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xef &&
      static_cast<unsigned char>(data[1]) == 0xbb && static_cast<unsigned char>(data[2]) == 0xbf)
    data.erase(0, 3);

  size_t pos = 0;
  while (pos <= data.size()) {
    size_t nl = data.find('\n', pos);
    if (nl == std::string::npos) nl = data.size();
    std::string line = data.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();

    ConfEntry e;
    e.raw = line;
    const size_t b = line.find_first_not_of(" \t");
    if (b != std::string::npos && line[b] != '#') {
      const size_t eq = line.find('=');
      if (eq != std::string::npos) {
        e.key = trim(line.substr(0, eq));
        // 与核心一致：#前一字符为空白时整行截断注释，再trim，去成对引号并trim。
        e.val = decode_value(line, eq);
        e.is_kv = !e.key.empty();
      }
    }
    entries_.push_back(e);

    if (nl >= data.size()) break;
    pos = nl + 1;
  }

  // 文件以换行结尾时，上面的循环会多产生一个空行条目；删掉它，save 时再补回
  if (!entries_.empty() && entries_.back().raw.empty()) entries_.pop_back();

  loaded_ = true;
  return true;
}

bool ConfFile::get(const std::string &key, std::string *val) const {
  // 核心按最后一项生效（last-wins）；不能让页面看到已失效的首项。
  for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
    if (it->is_kv && it->key == key) {
      *val = it->val;
      return true;
    }
  }
  return false;
}

bool ConfFile::set(const std::string &key, const std::string &val) {
  // 只改最后一项（核心实际采用的值），保留行首缩进、等号后空格与行尾注释。
  for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
    auto &e = *it;
    if (!e.is_kv || e.key != key) continue;
    const size_t eq = e.raw.find('=');
    if (eq == std::string::npos) continue;
    const size_t ce = comment_pos(e.raw);
    const std::string after = e.raw.substr(eq + 1, ce - eq - 1);
    size_t lead = 0;
    while (lead < after.size() && (after[lead] == ' ' || after[lead] == '\t')) ++lead;
    size_t trail_at = after.size();
    if (lead < after.size()) {
      while (trail_at > lead && (after[trail_at - 1] == ' ' || after[trail_at - 1] == '\t'))
        --trail_at;
    }
    const std::string suffix = after.substr(trail_at) + e.raw.substr(ce);
    e.raw = e.raw.substr(0, eq + 1) + after.substr(0, lead) + val + suffix;
    e.val = val;
    return true;
  }
  ConfEntry e;
  e.raw = key + "=" + val;
  e.key = key;
  e.val = val;
  e.is_kv = true;
  entries_.push_back(e);
  return true;
}

bool ConfFile::save(std::string *err) {
  if (!loaded_) {
    if (err != nullptr) *err = "未加载";
    return false;
  }

  // 备份一份原文件（单份覆盖），写坏了还能手工恢复
  std::string old;
  if (read_file(path_, &old, 1u << 20)) {
    if (!write_file_atomic(path_ + ".bak", old, 0644) && err != nullptr) {
      *err = "备份失败（继续写入）";
    }
  }

  std::string text;
  text.reserve(4096);
  for (const auto &e : entries_) {
    text += e.raw;
    text += '\n';
  }
  if (!write_file_atomic(path_, text, 0644)) {
    if (err != nullptr) *err = "写入失败: " + path_;
    return false;
  }
  return true;
}

const std::vector<FieldDef> &schema() {
  static const std::vector<FieldDef> kFields = {
      // key, group, type, min, max, enums, secret
      {"server_mode", "服务器", F_ENUM, 0, 0, "official,custom", false},
      {"ws_url", "服务器", F_STR, 0, 0, nullptr, false},
      {"ws_token", "服务器", F_STR, 0, 0, nullptr, true},
      {"webui_url", "服务器", F_STR, 0, 0, nullptr, false},
      {"protocol_version", "服务器", F_INT, 1, 3, nullptr, false},

      {"volume", "音频", F_INT, 0, 100, nullptr, false},
      // 唤醒提示音：空=默认 wakeup_response_5.wav，"none"=内置合成音
      {"wake_prompt_wav", "音频", F_STR, 0, 0, nullptr, false},
      {"esphome_wake_prompt_wav", "音频", F_STR, 0, 0, nullptr, false},
      {"prompt_guard_ms", "音频", F_INT, -1, 5000, nullptr, false},

      // ---- 媒体投放（DLNA）：页面上是单独一张卡片，group 只作兜底分组名 ----
      // 为什么必须写进这张表：/api/config 只遍历 schema，不在表里的键**页面上看不见、
      // 也存不进去**（DLNA 上线时漏了这一步，这几个键在页面上一直不存在）。
      // dlna_port 故意不放进来：改端口要同步放行防火墙，而手机缓存了旧的 LOCATION，
      // 改错的表现是"设备在投屏列表里消失"。真要改就手工改 conf（文档里写了）。
      {"dlna", "媒体投放", F_BOOL, 0, 1, nullptr, false},
      // 留空 = 自动（小智音箱-MAC 后六位），由 xiaozhi 的 xz_config 补全
      {"dlna_name", "媒体投放", F_STR, 0, 0, nullptr, false},
      {"dlna_duck", "媒体投放", F_FLOAT, 0, 1, nullptr, false},
      {"dlna_log", "媒体投放", F_BOOL, 0, 1, nullptr, false},
      // Sendspin（Music Assistant 推流播放端，沿用 X1 小智逻辑）. 端口 8928 固定、
      // 不进白名单（与 dlna_port 同理：改端口要同步放行防火墙）。
      {"sendspin", "媒体投放", F_BOOL, 0, 1, nullptr, false},
      {"sendspin_name", "媒体投放", F_STR, 0, 0, nullptr, false},
      {"sendspin_gain_db", "媒体投放", F_FLOAT, -30, 12, nullptr, false},
{"sendspin_sync", "媒体投放", F_BOOL, 0, 1, nullptr, false},
// 蓝牙音箱（A2DP SINK）：核心经bt_audio_helper/FIFO接入统一audio_bus，默认启用。
{"bt_speaker", "媒体投放", F_BOOL, 0, 1, nullptr, false},
      // 融合助手：ESPHome 原生 API 与唤醒路由。配置保存后需重启核心；运行态实时状态在 /api/status。
      {"xiaozhi", "融合助手", F_BOOL, 0, 1, nullptr, false},
      {"esphome", "融合助手", F_BOOL, 0, 1, nullptr, false},
      {"bt_proxy", "融合助手", F_BOOL, 0, 1, nullptr, false},
      {"xiaozhi_wake_word", "融合助手", F_STR, 0, 0, nullptr, false},
      {"esphome_wake_word", "融合助手", F_STR, 0, 0, nullptr, false},
      {"wake_key_backend", "融合助手", F_ENUM, 0, 0, "xiaozhi,esphome,last", false},
      {"esphome_name", "融合助手", F_STR, 0, 0, nullptr, false},
      {"esphome_friendly_name", "融合助手", F_STR, 0, 0, nullptr, false},
      // 设备所在区域（客厅/卧室/厨房…）：xz_report 上报到 /api/status，
      // custom 模式的 hello 也会带（供上层按区域找对应设备）。UTF-8，64 字节。
      {"area", "设备", F_STR, 0, 64, nullptr, false},

      {"listen_nospeech_ms", "聆听", F_INT, 1000, 120000, nullptr, false},
      {"listen_max_ms", "聆听", F_INT, 1000, 600000, nullptr, false},
      {"reply_wait_ms", "聆听", F_INT, 1000, 120000, nullptr, false},
      {"listen_voice_rms", "聆听", F_INT, 100, 5000, nullptr, false},
      {"vad_vendor", "聆听", F_BOOL, 0, 1, nullptr, false},
      {"vad_lib", "聆听", F_STR, 0, 0, nullptr, false},
      {"vad_model", "聆听", F_STR, 0, 0, nullptr, false},
      {"continuous", "聆听", F_BOOL, 0, 1, nullptr, false},

      {"full_duplex", "全双工与 AEC", F_BOOL, 0, 1, nullptr, false},
      {"server_aec", "全双工与 AEC", F_BOOL, 0, 1, nullptr, false},
      {"interrupt_voice", "全双工与 AEC", F_BOOL, 0, 1, nullptr, false},
      {"interrupt_vad", "全双工与 AEC", F_BOOL, 0, 1, nullptr, false},
      {"interrupt_frames", "全双工与 AEC", F_INT, 1, 16, nullptr, false},
      {"interrupt_cooldown_ms", "全双工与 AEC", F_INT, 0, 60000, nullptr, false},
      {"session_single_listen_start", "全双工与 AEC", F_BOOL, 0, 1, nullptr, false},
      {"aec", "全双工与 AEC", F_BOOL, 0, 1, nullptr, false},
      {"dump_uplink", "全双工与 AEC", F_BOOL, 0, 1, nullptr, false},
      {"rt_encode", "音频前端", F_INT, 0, 99, nullptr, false},
      {"rt_capture", "音频前端", F_INT, 0, 99, nullptr, false},
      {"acoustic_calib", "音频前端", F_BOOL, 0, 1, nullptr, false},

      {"log_max_kb", "日志", F_INT, 128, 65536, nullptr, false},

      {"mcp_expose", "其他", F_ENUM, 0, 0, "minimal,full", false},
      {"allow_reboot", "其他", F_BOOL, 0, 1, nullptr, false},
      {"exit_words", "其他", F_STR, 0, 0, nullptr, false},
      // 用户追加的退出词（内置 6 个不可删改，只追加）
      {"exit_words_extra", "其他", F_STR, 0, 0, nullptr, false},
  };
  return kFields;
}

const FieldDef *find_field(const std::string &key) {
  for (const auto &f : schema()) {
    if (key == f.key) return &f;
  }
  return nullptr;
}

bool validate(const FieldDef &f, const std::string &v, std::string *err) {
  const std::string t = trim(v);
  switch (f.type) {
    case F_STR:
      if (t.size() > 512) {
        if (err != nullptr) *err = "长度超过 512";
        return false;
      }
      for (unsigned char c : t) {
        if (c < 0x20 || c == 0x7f) {
          if (err != nullptr) *err = "不能包含换行、制表符或其他控制字符";
          return false;
        }
      }
      // 声明了max的字符串按UTF-8字节数真正执行，不再让核心静默截断。
      if (f.max_v > 0 && t.size() > static_cast<size_t>(f.max_v)) {
        if (err != nullptr) *err = "长度超过 " + std::to_string(static_cast<size_t>(f.max_v)) + " 字节";
        return false;
      }
      return true;
    case F_INT: {
      long n = 0;
      if (!parse_long(t, &n)) {
        if (err != nullptr) *err = "不是整数";
        return false;
      }
      if (static_cast<double>(n) < f.min_v || static_cast<double>(n) > f.max_v) {
        if (err != nullptr) {
          char b[96];
          std::snprintf(b, sizeof(b), "超出范围 %.0f~%.0f", f.min_v, f.max_v);
          *err = b;
        }
        return false;
      }
      return true;
    }
    case F_FLOAT: {
      double d = 0;
      if (!parse_double(t, &d)) {
        if (err != nullptr) *err = "不是数字";
        return false;
      }
      if (d < f.min_v || d > f.max_v) {
        if (err != nullptr) {
          char b[96];
          std::snprintf(b, sizeof(b), "超出范围 %g~%g", f.min_v, f.max_v);
          *err = b;
        }
        return false;
      }
      return true;
    }
    case F_BOOL:
      if (t != "0" && t != "1") {
        if (err != nullptr) *err = "只能填 0 或 1";
        return false;
      }
      return true;
    case F_ENUM: {
      const std::string list = (f.enums != nullptr) ? f.enums : "";
      size_t pos = 0;
      while (pos <= list.size()) {
        size_t comma = list.find(',', pos);
        if (comma == std::string::npos) comma = list.size();
        if (t == list.substr(pos, comma - pos)) return true;
        if (comma >= list.size()) break;
        pos = comma + 1;
      }
      if (err != nullptr) *err = "只能是 " + list;
      return false;
    }
  }
  if (err != nullptr) *err = "未知类型";
  return false;
}

bool secret_key(const std::string &key) {
  const FieldDef *f = find_field(key);
  if (f != nullptr && f->secret) return true;
  return key == "device_id" || key == "client_id";
}

std::string mask_value(const std::string &v) {
  if (v.size() > 4) return v.substr(0, 4) + "****";
  return "****";
}

}  // namespace xw
