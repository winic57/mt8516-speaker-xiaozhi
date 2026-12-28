// xz_sendspin.h —— Sendspin 播放端门面（移植自 x1-voice-assistant v0.6.5）
//
// 定位：Music Assistant 的 Sendspin 客户端。设备广播 `_sendspin._tcp:8928`，
// MA 主动反连（listen 模式）；收到 PCM 后进 audio_bus 的 Sendspin 路。
// 协议/Noise/配对/时钟同步/排期播放都在 ss_* 模块里（原样移植），本门面只管：
//   凭据文件、启动/停止、增益分层（duck/静音）、状态与配对码快照。
//
// 增益分层（与 DLNA 的 Media 路同构）：
//   实际输出 = 硬件音量(amixer) × MA 音量(base_gain，来自 server/command) × 本门面增益
//   本门面增益 = 静音 ? 0 : (对话活跃 ? dlna_duck : 1.0)
// 静音必须走"增益 0 静默消费"（不丢帧、不清队列）：丢帧会让 MA 侧 TCP 积压，
// 解除静音瞬间突涌抖动；清队列会破坏 Sendspin 的 playtime/时间线。
//
// 与 DLNA（Media 路）的关系：两路独立缓冲/独立增益，DLNA 用 Media 路、
// Sendspin 用 Sendspin 路，都能独立 clear/duck；**同时播放会相加混音**（不互斥，
// 与 x1va 0.6.5 相同——用户 2026-12-20 定案：先不做本地仲裁）。
#pragma once

#include <string>

#include "xz_config.h"

namespace xz_sendspin {

// cfg.sendspin==0：不建线程、不开端口，日志一行并返回 true。
// version：上报给 MA 的 software_version（XZ_VERSION）。
bool start(const xz_config::Config &cfg, const char *version);
void stop();
bool running();
bool playing();  // stream/start ~ stream/end 之间为 true（MA 正在推流）

// 对话活跃（duck）。与 xz_dlna::on_wake/on_idle 同语义：幂等，可每 20ms 调。
// duck 比例与 DLNA 共用 dlna_duck（用户 2026-12-20 定）。
void set_duck(bool on);

// 全局静音（xz_volume 的 set_mute，含 WebUI/MCP/按键）。幂等。
void set_muted(bool m);
// 音频输出重新初始化后重新施加静音/duck仲裁增益及MA软音量/用户增益。
void reapply_gain();

struct Status {
  bool enabled = false;      // 配置开了（sendspin=1）且已成功启动
  bool running = false;      // 线程在跑
  bool connected = false;    // 已连上 MA 且拿到 player@v1
  bool playing = false;      // 正在收流播放
  std::string server;        // MA 的名字（server/hello）
  std::string name;          // 本机上报给 MA 的名字
  int buffer_ms = 0;         // Sendspin 路当前积压
  long long frames = 0;      // 累计推入总线帧数
  int streams = 0;           // 开播次数
  int gaps = 0;              // 断流（缓冲见底）次数
  int clock_rtt_ms = 0;      // 时钟同步最好 RTT（0=未拿到基准）
  std::string last_error;
};
Status status();

// 配对码（SP:0...）。首次调用会生成 identity / pairing_psk 文件；失败返回空串。
// 已缓存，多次调用不会重复写盘。
std::string pairing_token();

}  // namespace xz_sendspin
