// dlna_state.cpp —— 共享状态实现（一把全局锁，调用都很短，不涉及 IO）
#include "dlna_state.h"

#include <chrono>
#include <mutex>

namespace dlna_state {
namespace {

std::mutex g_mu;
Transport g_transport = Transport::kNoMedia;
std::string g_uri, g_meta, g_title, g_codec, g_protocol_info, g_err;
int64_t g_duration_ms = 0;

// 位置：base_ms 是"上次固化时的媒体内位置"；clock_on 时再叠加流逝时间。
int64_t g_base_ms = 0;
bool g_clock_on = false;
std::chrono::steady_clock::time_point g_clock_start;

int g_volume = 100;   // 投放端音量：独立软件增益，默认满格（2026-12-13 定案）
bool g_mute = false;

int64_t elapsed_ms(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - t0)
      .count();
}

// 调用者必须持锁
int64_t pos_locked() {
  int64_t p = g_base_ms;
  if (g_clock_on) p += elapsed_ms(g_clock_start);
  if (p < 0) p = 0;
  // 时长已知时不越过末尾：手机端看到 RelTime > TrackDuration 会以为设备出错
  if (g_duration_ms > 0 && p > g_duration_ms) p = g_duration_ms;
  return p;
}

}  // namespace

const char *transport_name(Transport t) {
  switch (t) {
    case Transport::kNoMedia: return "NO_MEDIA_PRESENT";
    case Transport::kStopped: return "STOPPED";
    case Transport::kPlaying: return "PLAYING";
    case Transport::kPaused: return "PAUSED_PLAYBACK";
    case Transport::kTransitioning: return "TRANSITIONING";
  }
  return "NO_MEDIA_PRESENT";
}

void set_transport(Transport t) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_transport = t;
}

Transport transport() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_transport;
}

std::string transport_str() {
  std::lock_guard<std::mutex> lk(g_mu);
  return transport_name(g_transport);
}

void set_media(const std::string &uri, const std::string &meta,
               const std::string &title, const std::string &protocol_info) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_uri = uri;
  g_meta = meta;
  g_title = title;
  g_protocol_info = protocol_info;
  g_codec.clear();
  g_duration_ms = 0;
  g_base_ms = 0;
  g_clock_on = false;
  g_err.clear();
}

std::string uri() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_uri;
}

std::string metadata() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_meta;
}

std::string title() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_title;
}

void set_title(const std::string &t) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_title = t;
}

void set_codec(const std::string &c) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_codec = c;
}

std::string codec() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_codec;
}

void set_duration_ms(int64_t ms) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_duration_ms = ms < 0 ? 0 : ms;
}

int64_t duration_ms() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_duration_ms;
}

void seek_ms(int64_t ms) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (ms < 0) ms = 0;
  if (g_duration_ms > 0 && ms > g_duration_ms) ms = g_duration_ms;
  g_base_ms = ms;
  // 播放中 seek：把计时起点挪到"现在"，否则会把 seek 前流逝的时间重复加一次
  if (g_clock_on) g_clock_start = std::chrono::steady_clock::now();
}

void set_playing(bool on) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (on) {
    if (!g_clock_on) {
      g_clock_start = std::chrono::steady_clock::now();
      g_clock_on = true;
    }
  } else {
    if (g_clock_on) {
      g_base_ms = pos_locked();
      g_clock_on = false;
    }
  }
}

int64_t position_ms() {
  std::lock_guard<std::mutex> lk(g_mu);
  return pos_locked();
}

void set_volume(int v) {
  if (v < 0) v = 0;
  if (v > 100) v = 100;
  std::lock_guard<std::mutex> lk(g_mu);
  g_volume = v;
}

int volume() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_volume;
}

void set_mute(bool m) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_mute = m;
}

bool mute() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_mute;
}

void set_error(const std::string &e) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_err = e;
}

std::string last_error() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_err;
}

Snapshot snapshot() {
  std::lock_guard<std::mutex> lk(g_mu);
  Snapshot s;
  s.transport = g_transport;
  s.uri = g_uri;
  s.title = g_title;
  s.codec = g_codec;
  s.protocol_info = g_protocol_info;
  s.duration_ms = g_duration_ms;
  s.position_ms = pos_locked();
  s.volume = g_volume;
  s.mute = g_mute;
  s.last_error = g_err;
  return s;
}

}  // namespace dlna_state
