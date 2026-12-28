// xz_proto.h —— 小智 WebSocket 文本消息 + 二进制音频帧
//
// 官方 websocket.md 的完整设备端子集：
//   hello / listen(start|stop|detect) / abort / mcp
//   stt / tts(start|stop|sentence_start) / llm / alert / system / custom / goodbye
// 二进制帧 v1（裸 Opus）/ v2（16B 头）/ v3（4B 头）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace xz_proto {

struct AudioParams {
  std::string format = "opus";
  int sample_rate = 24000;
  int channels = 1;
  int frame_duration = 60;
};

struct Event {
  enum Type {
    kNone = 0,
    kHello,
    kStt,
    kTtsStart,
    kTtsStop,
    kTtsSentence,
    kTtsSentenceEnd,  // tts.state=sentence_end：句子边界，无载荷，仅用于抑制误报
    kLlm,
    kAlert,
    kSystem,
    kMcp,
    kCustom,
    kNotify,   // 云端主动播报：audio_url + subtitles
    kGoodbye,
    kAudio,
    kUnknown,
  };

  Type type = kNone;
  std::string session_id;
  std::string text;
  std::string emotion;
  std::string state;
  std::string command;
  std::string status;
  std::string message;
  std::string payload;  // mcp：原始 JSON 字符串
  std::string url;      // notify：audio_url
  int subtitles = 0;    // notify：字幕条数
  uint32_t timestamp = 0;  // v2：下行音频帧时间戳（服务端 AEC 参考，上行需回填）
  std::vector<uint8_t> audio;
  AudioParams audio_params;
};

class Codec {
 public:
  explicit Codec(int protocol_version = 1) : version_(protocol_version) {}

  int version() const { return version_; }

  // ---- 发送侧 ----
  // aec: 声明设备具备回声消除（全双工时置 true，服务端据此在播放中判打断）
  // area：设备所在区域（非空时写进 hello 的 "area" 字段）—— 只由 custom 模式传，
  // 官方服务端不认这个字段（见 xz_session.cpp 调用点）。
  std::string hello(int hello_version = 1, bool aec = false,
                    const std::string &area = "") const;
  std::string listen(const std::string &session_id, const char *state,
                     const char *mode, const std::string &text = "") const;
  std::string abort(const std::string &session_id, const char *reason) const;
  // 设备主动结束会话（官方协议里双方都可发 goodbye）
  std::string goodbye(const std::string &session_id) const;
  // payload 必须是合法 JSON 字符串（原样嵌入，不转义）
  std::string mcp(const std::string &session_id, const std::string &payload) const;

  // 按协商版本封装 Opus。timestamp_ms 仅 v2 使用。
  bool wrap_audio(const uint8_t *opus, size_t len, uint32_t timestamp_ms,
                  std::vector<uint8_t> *out) const;

  // ---- 接收侧 ----
  bool parse_json(const std::string &json, Event *ev, std::string *err) const;
  bool parse_binary(const uint8_t *data, size_t len, Event *ev, std::string *err) const;

 private:
  int version_ = 1;
};

}  // namespace xz_proto
