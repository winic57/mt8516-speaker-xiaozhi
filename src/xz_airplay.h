// xz_airplay.h —— AirPlay2 统一 audio_bus 接收路（shairport pipe S32_LE 44100/2ch）
#pragma once

#include <string>

namespace xz_airplay {

struct Status {
  bool running = false;
  bool playing = false;
  bool ducking = false;
  int buffer_ms = 0;
  unsigned long long frames = 0;
  unsigned long long pushes = 0;
  unsigned long long received_frames = 0;
  unsigned long long silent_frames = 0;
  std::string last_error;
};

// 在 audio_out/audio_bus 启动之后调用：创建独立 FIFO，常驻非阻塞读取并推入 Src::AirPlay。
bool start(float duck_gain = 0.2f, const char *fifo = "/tmp/xz-airplay-unified/airplay.pcm");
void stop();
bool running();
bool playing();
void set_duck(bool on);
Status status();

}  // namespace xz_airplay
