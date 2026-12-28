// xz_bt_audio.h —— 蓝牙音箱 A2DP SINK，接入融合 audio_bus::BtAudio
//
// 原厂 btservice(glibc) 负责蓝牙协议/SBC解码，由独立 glibc 助手拉起；
// 助手通过进程级 ALSA_CONFIG_PATH 把解码后的 sub2 PCM 写FIFO，核心读FIFO推入
// audio_bus。设备主音量、静音、唤醒duck与Sendspin/AirPlay走同一套总线增益，
// 不直接操作hw:0,0，不启动masd。
#pragma once

#include <cstdint>
#include <string>

namespace xz_config {
struct Config;
}

namespace xz_bt_audio {

struct Status {
  bool enabled = false;   // 配置启用且核心已启动本模块
  bool running = false;   // 助手进程当前存活
  bool playing = false;   // 最近500ms有实际PCM信号进入总线
  bool ducking = false;   // 对话中压低（与Sendspin/AirPlay相同仲裁层）
  int pid = -1;
  unsigned long long frames = 0;         // 已推入BtAudio的信号帧
  unsigned long long pushes = 0;
  unsigned long long received_frames = 0;
  unsigned long long silent_frames = 0;
  unsigned long long restarts = 0;
  int buffer_ms = 0;
  std::string name;
  std::string last_error;
};

// 在进入OTA/激活前调用；独立于小智账号状态。cfg.bt_speaker=0时完全不碰蓝牙。
bool start(const xz_config::Config &cfg, const char *version);
void stop();
void set_duck(bool on);
bool running();
bool playing();
Status status();

}  // namespace xz_bt_audio
