// prompt.cpp —— 唤醒提示音：内置合成"叮" + 自定义 WAV
#include "prompt.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "audio_out.h"

namespace prompt {

namespace {

constexpr int kRate = 44100;
constexpr int kNote1Ms = 90;
constexpr int kGapMs = 20;
constexpr int kNote2Ms = 90;
constexpr int kChimeMs = kNote1Ms + kGapMs + kNote2Ms + kGapMs + kNote2Ms;  // 310

std::vector<int32_t> g_custom;  // 唤醒提示音（44.1k/2ch/S32）
int g_custom_ms = 0;
std::vector<int32_t> g_esp_custom;  // ESPHome/HA专用唤醒提示音，独立于小智
int g_esp_custom_ms = 0;
std::vector<int32_t> g_volume;  // 音量提示音（按键调音量、且没在播放时播）
int g_volume_ms = 0;
int g_guard_ms = 0;

void render_note(std::vector<int32_t> *out, double freq, int ms) {
  int n = kRate * ms / 1000;
  int fade = kRate * 5 / 1000;  // 5ms 淡入淡出，避免爆音
  for (int i = 0; i < n; i++) {
    double t = static_cast<double>(i) / kRate;
    double env = 1.0;
    if (i < fade) env = static_cast<double>(i) / fade;
    if (i > n - fade) env = static_cast<double>(n - i) / fade;
    int32_t v = static_cast<int32_t>(std::sin(2.0 * M_PI * freq * t) * env * 13000.0) << 16;
    out->push_back(v);
    out->push_back(v);
  }
}

std::vector<int32_t> build_chime() {
  std::vector<int32_t> pcm;
  pcm.reserve(static_cast<size_t>(kRate * kChimeMs / 1000) * 2);
  render_note(&pcm, 880.0, kNote1Ms);
  for (int i = 0; i < kRate * kGapMs / 1000; i++) {
    pcm.push_back(0);
    pcm.push_back(0);
  }
  render_note(&pcm, 1320.0, kNote2Ms);
  for (int i = 0; i < kRate * kGapMs / 1000; i++) {
    pcm.push_back(0);
    pcm.push_back(0);
  }
  render_note(&pcm, 1760.0, kNote2Ms);
  return pcm;
}

// 统一走 audio_out（进程内唯一扬声器出口）。
// 以前这里每次 new 一个 PcmOut 去抢 hw:0,0，TTS 还在放时提示音就报
// "Device or resource busy" → 表现就是"有时候唤醒不响"。
void start_play(const char *dev, const std::vector<int32_t> &pcm) {
  if (!audio_out::ready()) audio_out::start(dev);
  audio_out::push_s32(audio_out::Src::Voice, pcm.data(), pcm.size() / 2);
}

// ---- 最小 WAV 解析：只认 PCM，支持 16/24/32bit，单/双声道 ----
uint32_t rd32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
uint16_t rd16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

}  // namespace

// 把 WAV 字节解成 44.1k/2ch/S32，返回时长 ms（失败 -1）
int decode_wav_to_pcm(const uint8_t *bufp, size_t len, std::vector<int32_t> *out) {
  const uint8_t *buf = bufp;
  size_t got = len;
  if (got < 44 || memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
    printf("[prompt] not a RIFF/WAVE buffer\n");
    return -1;
  }

  uint16_t fmt = 0, channels = 0, bits = 0;
  uint32_t rate = 0;
  const uint8_t *data = nullptr;
  size_t data_len = 0;
  size_t pos = 12;
  while (pos + 8 <= got) {
    const uint8_t *id = buf + pos;
    uint32_t clen = rd32(buf + pos + 4);
    const uint8_t *body = buf + pos + 8;
    if (memcmp(id, "data", 4) == 0) {
      data = body;
      data_len = (clen > got - pos - 8) ? (got - pos - 8) : clen;  // 不可信长度
      pos += 8 + data_len;
      continue;
    }
    if (pos + 8 + clen > got) break;
    if (memcmp(id, "fmt ", 4) == 0 && clen >= 16) {
      fmt = rd16(body);
      channels = rd16(body + 2);
      rate = rd32(body + 4);
      bits = rd16(body + 14);
    } else if (memcmp(id, "data", 4) == 0) {
      data = body;
      data_len = clen;
    }
    pos += 8 + clen + (clen & 1);
  }
  if (!data || fmt != 1 || channels == 0 || bits == 0) {
    printf("[prompt] unsupported wav (fmt=%u ch=%u bits=%u)\n", fmt, channels, bits);
    return -1;
  }

  size_t bytes_per = bits / 8;
  size_t frames = data_len / (bytes_per * channels);
  if (frames == 0) return -1;

  // 抽单声道 + 归一化到 [-1,1]
  std::vector<double> mono(frames);
  for (size_t i = 0; i < frames; i++) {
    double acc = 0;
    for (int c = 0; c < channels; c++) {
      const uint8_t *p = data + (i * channels + c) * bytes_per;
      double v = 0;
      if (bits == 16) {
        v = static_cast<int16_t>(rd16(p)) / 32768.0;
      } else if (bits == 24) {
        int32_t s = static_cast<int32_t>(p[0]) | (static_cast<int32_t>(p[1]) << 8) |
                    (static_cast<int32_t>(p[2]) << 16);
        if (s & 0x800000) s |= ~0xFFFFFF;
        v = s / 8388608.0;
      } else if (bits == 32) {
        int32_t s = static_cast<int32_t>(rd32(p));
        v = s / 2147483648.0;
      }
      acc += v;
    }
    mono[i] = acc / channels;
  }

  // 线性插值到 44.1k，再复制成双声道 S32
  double ratio = static_cast<double>(kRate) / static_cast<double>(rate);
  size_t out_n = static_cast<size_t>(frames * ratio);
  out->clear();
  out->reserve(out_n * 2);
  for (size_t i = 0; i < out_n; i++) {
    double x = i / ratio;
    size_t i0 = static_cast<size_t>(x);
    double frac = x - i0;
    double s0 = mono[i0 < frames ? i0 : frames - 1];
    double s1 = mono[(i0 + 1) < frames ? (i0 + 1) : frames - 1];
    double v = s0 + (s1 - s0) * frac;
    int32_t v32 = static_cast<int32_t>(v * 32767.0) << 16;
    out->push_back(v32);
    out->push_back(v32);
  }
  printf("[prompt] wav %u Hz/%u ch/%u bit, %.2f s -> 44100/2ch/S32\n", rate, channels, bits,
         static_cast<double>(frames) / rate);
  return static_cast<int>(out_n * 1000 / kRate);
}

bool load_wav(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    printf("[prompt] cannot open %s\n", path);
    return false;
  }
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  size_t got = fread(buf.data(), 1, buf.size(), f);
  fclose(f);
  int ms = decode_wav_to_pcm(buf.data(), got, &g_custom);
  if (ms <= 0) return false;
  g_custom_ms = ms;
  return true;
}

bool load_esphome_wav(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    printf("[prompt] cannot open esphome wake prompt %s\n", path);
    return false;
  }
  if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
  long sz = ftell(f);
  if (sz <= 0 || sz > 4 * 1024 * 1024 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return false; }
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  size_t got = fread(buf.data(), 1, buf.size(), f);
  fclose(f);
  if (got != buf.size()) return false;
  std::vector<int32_t> pcm;
  int ms = decode_wav_to_pcm(buf.data(), got, &pcm);
  if (ms <= 0) return false;
  g_esp_custom = std::move(pcm);
  g_esp_custom_ms = ms;
  return true;
}

// 音量提示音单独一个槽位：不能和唤醒提示音共用（两个同时要用）
bool load_volume_wav(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    printf("[prompt] cannot open volume prompt %s\n", path);
    return false;
  }
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  size_t got = fread(buf.data(), 1, buf.size(), f);
  fclose(f);
  int ms = decode_wav_to_pcm(buf.data(), got, &g_volume);
  if (ms <= 0) return false;
  g_volume_ms = ms;
  return true;
}

int play_volume(const char *dev) {
  if (g_volume.empty()) return play_chime(dev);  // 没配就用内置三音兜底
  start_play(dev, g_volume);
  return g_volume_ms;
}

bool play_wav_memory(const uint8_t *data, size_t len, const char *dev) {
  std::vector<int32_t> pcm;
  int ms = decode_wav_to_pcm(data, len, &pcm);
  if (ms <= 0) return false;
  start_play(dev, std::move(pcm));
  return true;
}

bool has_wav() { return !g_custom.empty(); }

int play_wake(const char *dev) {
  if (!g_custom.empty()) {
    start_play(dev, g_custom);
    return g_custom_ms;
  }
  static const std::vector<int32_t> kChime = build_chime();
  start_play(dev, kChime);
  return kChimeMs;
}

int play_wake_esphome(const char *dev) {
  if (!g_esp_custom.empty()) {
    start_play(dev, g_esp_custom);
    return g_esp_custom_ms;
  }
  // 默认明确与小智分开：小智默认WAV“在呢”，HA默认短提示音“叮”；空槽位不会无声。
  static const std::vector<int32_t> kChime = build_chime();
  start_play(dev, kChime);
  return kChimeMs;
}

// ---- 定时器铃声（预置 TTS 音频）----
std::vector<int32_t> g_timer;
int g_timer_ms = 0;

bool load_timer_wav(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0 || sz > 4 * 1024 * 1024) {
    fclose(f);
    return false;
  }
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  size_t got = fread(buf.data(), 1, buf.size(), f);
  fclose(f);
  if (got != buf.size()) return false;
  std::vector<int32_t> pcm;
  int ms = decode_wav_to_pcm(buf.data(), buf.size(), &pcm);
  if (ms <= 0) return false;
  g_timer = std::move(pcm);
  g_timer_ms = ms;
  return true;
}

// 播定时器铃声：有预置音频就用它，否则退回内置三音（保证永远有提醒）
void play_timer(const char *dev) {
  if (!g_timer.empty()) {
    start_play(dev, g_timer);
    return;
  }
  play_chime(dev);
}

// 铃声时长与 play_timer 的选择逻辑保持一致：有 WAV 用 WAV 时长，没有用内置三音
int timer_ms() { return g_timer_ms > 0 ? g_timer_ms : kChimeMs; }

// ---- 离线 / 错误 / 启动提示音 ----
std::vector<int32_t> g_offline;
std::vector<int32_t> g_error;
std::vector<int32_t> g_startup;
int g_offline_ms = 0;
int g_error_ms = 0;
int g_startup_ms = 0;

// 通用：读 wav 文件解码成 PCM（复用 decode_wav_to_pcm）
static bool load_wav_file(const char *path, std::vector<int32_t> *dst, int *ms_out) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0 || sz > 4 * 1024 * 1024) {
    fclose(f);
    return false;
  }
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  size_t got = fread(buf.data(), 1, buf.size(), f);
  fclose(f);
  if (got != buf.size()) return false;
  std::vector<int32_t> pcm;
  int ms = decode_wav_to_pcm(buf.data(), buf.size(), &pcm);
  if (ms <= 0) return false;
  *dst = std::move(pcm);
  *ms_out = ms;
  return true;
}

bool load_offline_wav(const char *path) { return load_wav_file(path, &g_offline, &g_offline_ms); }
bool load_error_wav(const char *path) { return load_wav_file(path, &g_error, &g_error_ms); }
bool load_startup_wav(const char *path) { return load_wav_file(path, &g_startup, &g_startup_ms); }
int offline_ms() { return g_offline_ms; }
int error_ms() { return g_error_ms; }
int startup_ms() { return g_startup_ms; }

void play_offline(const char *dev) {
  if (!g_offline.empty()) start_play(dev, g_offline);
}
void play_error(const char *dev) {
  if (!g_error.empty()) start_play(dev, g_error);
}
void play_startup(const char *dev) {
  if (!g_startup.empty()) start_play(dev, g_startup);
}

int play_chime(const char *dev) {
  static const std::vector<int32_t> kChime = build_chime();
  start_play(dev, kChime);
  return kChimeMs;
}

bool busy() { return audio_out::busy(); }

int guard_ms() { return g_guard_ms; }
// 允许 0：用非人声音效时可以完全不等待，唤醒即推流（叮咚实测的最优做法）
void set_guard_ms(int ms) { g_guard_ms = ms >= 0 ? ms : 0; }

}  // namespace prompt
