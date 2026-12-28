#include "xz_proto.h"

#include "ss_json.h"

#include <cstring>

namespace xz_proto {
namespace {

std::string get_str(const ss_json::ValuePtr &obj, const char *key) {
  if (!obj || !obj->is_object()) return "";
  auto v = obj->get(key);
  return (v && v->is_string()) ? v->str : "";
}

int get_int(const ss_json::ValuePtr &obj, const char *key, int def) {
  if (!obj || !obj->is_object()) return def;
  auto v = obj->get(key);
  return (v && v->type == ss_json::Value::kNumber) ? static_cast<int>(v->num) : def;
}

// 官方 BinaryProtocol2/3 全部用网络字节序（protocol.h + websocket_protocol.cc 的
// htons/htonl）。这里早先写成了小端，等于 v2/v3 从没被真正验证过 —— 已改。
uint16_t get_u16be(const uint8_t *p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t get_u32be(const uint8_t *p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void put_u16be(std::vector<uint8_t> *v, size_t off, uint16_t x) {
  (*v)[off] = static_cast<uint8_t>((x >> 8) & 0xFF);
  (*v)[off + 1] = static_cast<uint8_t>(x & 0xFF);
}

void put_u32be(std::vector<uint8_t> *v, size_t off, uint32_t x) {
  (*v)[off] = static_cast<uint8_t>((x >> 24) & 0xFF);
  (*v)[off + 1] = static_cast<uint8_t>((x >> 16) & 0xFF);
  (*v)[off + 2] = static_cast<uint8_t>((x >> 8) & 0xFF);
  (*v)[off + 3] = static_cast<uint8_t>(x & 0xFF);
}

}  // namespace

std::string Codec::hello(int hello_version, bool aec,
                        const std::string &area) const {
  (void)version_;
  std::string j = "{";
  j += "\"type\":\"hello\",";
  j += "\"version\":" + std::to_string(hello_version) + ",";
  // aec 由上层置位：开启全双工时声明 true，服务端才会在播放中判打断
  j += "\"features\":{\"mcp\":true,\"aec\":";
  j += aec ? "true" : "false";
  j += "},";
  j += "\"transport\":\"websocket\",";
  j += "\"audio_params\":{\"format\":\"opus\",\"sample_rate\":16000,";
  j += "\"channels\":1,\"frame_duration\":60}";
  if (!area.empty()) {
    // 区域（客厅/卧室…）：自建服务端可据此把"关灯"路由到该区域的设备。
    // 官方服务端不认自定义字段，所以上层只在 server_mode=custom 时传入。
    j += ",\"area\":" + ss_json::quote(area);
  }
  j += "}";
  return j;
}

std::string Codec::listen(const std::string &session_id, const char *state,
                          const char *mode, const std::string &text) const {
  std::string j = "{";
  j += "\"session_id\":" + ss_json::quote(session_id) + ",";
  j += "\"type\":\"listen\",";
  j += "\"state\":" + ss_json::quote(state != nullptr ? state : "start") + ",";
  j += "\"mode\":" + ss_json::quote(mode != nullptr ? mode : "auto");
  if (!text.empty()) j += ",\"text\":" + ss_json::quote(text);
  j += "}";
  return j;
}

std::string Codec::abort(const std::string &session_id, const char *reason) const {
  std::string j = "{";
  j += "\"session_id\":" + ss_json::quote(session_id) + ",";
  j += "\"type\":\"abort\",";
  j += "\"reason\":" + ss_json::quote(reason != nullptr ? reason : "wake_word_detected");
  j += "}";
  return j;
}

std::string Codec::goodbye(const std::string &session_id) const {
  std::string j = "{";
  j += "\"session_id\":" + ss_json::quote(session_id) + ",";
  j += "\"type\":\"goodbye\"";
  j += "}";
  return j;
}

std::string Codec::mcp(const std::string &session_id, const std::string &payload) const {
  std::string j = "{";
  j += "\"session_id\":" + ss_json::quote(session_id) + ",";
  j += "\"type\":\"mcp\",";
  j += "\"payload\":" + payload;
  j += "}";
  return j;
}

bool Codec::wrap_audio(const uint8_t *opus, size_t len, uint32_t timestamp_ms,
                       std::vector<uint8_t> *out) const {
  if (opus == nullptr || len == 0 || out == nullptr) return false;
  out->clear();

  if (version_ == 1) {
    out->assign(opus, opus + len);
    return true;
  }
  if (version_ == 2) {
    out->resize(16);
    put_u16be(out, 0, 2);   // version
    put_u16be(out, 2, 0);   // type: 0=Opus
    put_u32be(out, 4, 0);   // reserved
    put_u32be(out, 8, timestamp_ms);
    put_u32be(out, 12, static_cast<uint32_t>(len));
    out->insert(out->end(), opus, opus + len);
    return true;
  }
  if (version_ == 3) {
    out->resize(4);
    (*out)[0] = 0;  // type: 0=Opus
    (*out)[1] = 0;  // reserved
    put_u16be(out, 2, static_cast<uint16_t>(len));
    out->insert(out->end(), opus, opus + len);
    return true;
  }
  return false;
}

bool Codec::parse_json(const std::string &json, Event *ev, std::string *err) const {
  if (ev == nullptr) return false;
  *ev = Event();

  ss_json::ValuePtr root;
  if (!ss_json::parse(json, &root) || !root || !root->is_object()) {
    if (err) *err = "JSON 解析失败";
    return false;
  }

  auto type = root->get("type");
  if (!type || !type->is_string() || type->str.empty()) {
    if (err) *err = "缺少 type";
    return false;
  }

  ev->session_id = get_str(root, "session_id");
  const std::string &t = type->str;

  if (t == "hello") {
    ev->type = Event::kHello;
    auto ap = root->get("audio_params");
    if (ap && ap->is_object()) {
      std::string fmt = get_str(ap, "format");
      if (!fmt.empty()) ev->audio_params.format = fmt;
      ev->audio_params.sample_rate = get_int(ap, "sample_rate", 24000);
      ev->audio_params.channels = get_int(ap, "channels", 1);
      ev->audio_params.frame_duration = get_int(ap, "frame_duration", 60);
    }
    return true;
  }
  if (t == "stt") {
    ev->type = Event::kStt;
    ev->text = get_str(root, "text");
    return true;
  }
  if (t == "tts") {
    ev->state = get_str(root, "state");
    ev->text = get_str(root, "text");
    if (ev->state == "start") ev->type = Event::kTtsStart;
    else if (ev->state == "stop") ev->type = Event::kTtsStop;
    else if (ev->state == "sentence_start") ev->type = Event::kTtsSentence;
    else if (ev->state == "sentence_end") ev->type = Event::kTtsSentenceEnd;
    else {
      // 未识别的 tts state（实测有 sentence_end 之类）。这里把 state 名放进 text，
      // 避免把句子内容当成 type 打出来误导排查。
      ev->type = Event::kUnknown;
      ev->text = "tts state=" + ev->state;
    }
    return true;
  }
  if (t == "llm") {
    ev->type = Event::kLlm;
    ev->emotion = get_str(root, "emotion");
    ev->text = get_str(root, "text");
    return true;
  }
  if (t == "alert") {
    ev->type = Event::kAlert;
    ev->status = get_str(root, "status");
    ev->message = get_str(root, "message");
    ev->emotion = get_str(root, "emotion");
    return true;
  }
  if (t == "system") {
    ev->type = Event::kSystem;
    ev->command = get_str(root, "command");
    return true;
  }
  if (t == "mcp") {
    ev->type = Event::kMcp;
    ev->payload = json;  // 交给 xz_mcp 再解析
    return true;
  }
  if (t == "custom") {
    ev->type = Event::kCustom;
    ev->payload = json;
    return true;
  }
  if (t == "notify") {
    // 官方协议：{"type":"notify","audio_url":"...","subtitles":[{start_ms,text}]}
    // 只在 Idle 且播放器空闲时受理（官方行为），这里先记录，播放由上层决定。
    ev->type = Event::kNotify;
    ev->url = get_str(root, "audio_url");
    ev->payload = json;
    auto subs = root->get("subtitles");
    if (subs && subs->is_array()) {
      // 上限 64 条：防止异常超长数组拖慢解析
      const size_t cap = subs->arr.size() < 64 ? subs->arr.size() : 64;
      for (size_t i = 0; i < cap; i++) {
        auto it = subs->at(i);
        if (!it || !it->is_object()) continue;
        ev->subtitles++;
        if (ev->text.empty()) ev->text = get_str(it, "text");
      }
    }
    return true;
  }
  if (t == "goodbye") {
    ev->type = Event::kGoodbye;
    return true;
  }

  ev->type = Event::kUnknown;
  ev->text = t;
  return true;
}

bool Codec::parse_binary(const uint8_t *data, size_t len, Event *ev, std::string *err) const {
  if (ev == nullptr || data == nullptr || len == 0) return false;
  *ev = Event();

  if (version_ == 1) {
    ev->type = Event::kAudio;
    ev->audio.assign(data, data + len);
    return true;
  }

  if (version_ == 2) {
    if (len < 16) {
      if (err) *err = "v2 帧头不足 16B";
      return false;
    }
    uint16_t ver = get_u16be(data);
    uint16_t type = get_u16be(data + 2);
    uint32_t ts = get_u32be(data + 8);
    uint32_t size = get_u32be(data + 12);
    // 官方不校验 version（websocket_protocol.cc:112-116 直接 ntohs 就用）。
    // 实测官方服务端把 version 填 0 而不是 2，早期这里写死 !=2 就把所有合法帧拒了。
    if (ver != 0 && ver != 2) {
      if (err) *err = "v2 version 字段异常";
      return false;
    }
    if (type != 0) {
      if (err) *err = "v2 type 非 Opus";
      return false;
    }
    if (size > len - 16) {
      if (err) *err = "v2 payload_size 越界";
      return false;
    }
    ev->type = Event::kAudio;
    ev->timestamp = ts;   // 服务端 AEC 的参考时间戳，上行要原样回填
    ev->audio.assign(data + 16, data + 16 + size);
    return true;
  }

  if (version_ == 3) {
    if (len < 4) {
      if (err) *err = "v3 帧头不足 4B";
      return false;
    }
    uint8_t type = data[0];
    uint16_t size = get_u16be(data + 2);
    if (type != 0) {
      if (err) *err = "v3 type 非 Opus";
      return false;
    }
    if (size > len - 4) {
      if (err) *err = "v3 payload_size 越界";
      return false;
    }
    ev->type = Event::kAudio;
    ev->audio.assign(data + 4, data + 4 + size);
    return true;
  }

  if (err) *err = "未知协议版本";
  return false;
}

}  // namespace xz_proto
