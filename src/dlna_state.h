// dlna_state.h —— DMR 的共享状态（传输状态 / 媒体信息 / 位置 / 音量）
//
// 为什么单拎一个文件：SOAP 处理、GENA 事件、HTTP /status、播放线程、门面
// 这五处都要读写同一份状态。集中在这里加一把锁，比各处各存一份副本可靠。
//
// 位置（RelTime）的口径：DLNA 的 RelTime 是"媒体内已播时长"，不是 wall clock。
// 所以存"基准毫秒 + 播放中已流逝的时间"，暂停/停止时把流逝量固化进基准。
// 不用 wall clock 差值的原因：设备时间被 NTP 校正或手动改过时会跳。
#pragma once

#include <cstdint>
#include <string>

namespace dlna_state {

enum class Transport {
  kNoMedia = 0,     // 还没 SetAVTransportURI
  kStopped,
  kPlaying,
  kPaused,
  kTransitioning,
};

// UPNP AV 规定的字符串（AVTransport:1 A_ARG_TYPE_TransportState 允许值）
const char *transport_name(Transport t);

struct Snapshot {
  Transport transport = Transport::kNoMedia;
  std::string uri;
  std::string title;
  std::string codec;          // mp3 / flac / wav / aac / ?
  std::string protocol_info;  // DIDL 里的 protocolInfo，判格式的第一依据
  int64_t duration_ms = 0;
  int64_t position_ms = 0;
  int volume = 50;
  bool mute = false;
  std::string last_error;
};

// ---- 传输状态 ----
void set_transport(Transport t);
Transport transport();
std::string transport_str();

// ---- 媒体 ----
// set_media 同时清掉上一首的 codec/duration/位置（换歌必须重置，否则手机端
// 会看到上一首的进度条长度）。
void set_media(const std::string &uri, const std::string &meta,
               const std::string &title, const std::string &protocol_info);
std::string uri();
std::string metadata();
std::string title();
void set_title(const std::string &t);

void set_codec(const std::string &c);
std::string codec();
void set_duration_ms(int64_t ms);
int64_t duration_ms();

// ---- 位置 ----
void seek_ms(int64_t ms);      // 设位置；若正在播放，从新位置继续走
void set_playing(bool on);     // 进入播放：开始计时；离开：把流逝量固化
int64_t position_ms();

// ---- 音量 / 静音 ----
void set_volume(int v);        // 0..100，会 clamp
int volume();
void set_mute(bool m);
bool mute();

void set_error(const std::string &e);
std::string last_error();

Snapshot snapshot();

}  // namespace dlna_state
