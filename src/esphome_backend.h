// esphome_backend.h —— 叮咚融合版的 ESPHome API 适配器
//
// 协议编解码/帧服务来自只读 X1 x1-voice-assistant（已在 X1 真机跑通）。本层只负责：
//   · 叮咚独立设备身份与显式 esphome=1 开关；
//   · API 主循环与 mDNS 生命周期；
//   · 给同进程小智状态上报提供线程安全快照；
//   · 后续 P2+ 的 VoiceAssistant 事件路由（通过回调集合注入，避免协议层反向依赖会话）。
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace xz_config {
struct Config;
}

namespace esphome {

enum class Phase : int {
  kIdle = 0,
  kWaitingResponse,
  kStreaming,
  kSpeaking,   // TTS 音频流 / 本地 Voice 队列播放中
  kWaitTts,    // 已结束上行，等 HA 下发 TTS
  kError,      // 短时错误指示，随后回 idle
};

struct Snapshot {
  bool configured = false;
  bool running = false;
  bool mdns_running = false;
  bool connected = false;
  bool subscribed = false;
  bool va_active = false;
  // HA连接是否新鲜且具备API audio订阅；断网后残留的僵尸socket不算可用。
  bool voice_ready = false;
  long long last_rx_age_ms = -1;
  std::string reason;
};

// 最近结束的一轮HA语音结果。seq每次本轮结束递增；fallback_offline表示
// 本轮在网络断开或等HA响应超时且未完成，应在已播过唤醒音后本地补播一次离线提醒。
struct RoundResult {
  uint32_t seq = 0;
  bool fallback_offline = false;
};
RoundResult last_round_result();
bool voice_ready();

// 仅由宿主主线程（Session::run 初始化/退出）调用 start/stop/tick。
bool start(const xz_config::Config &cfg, const std::string &version, std::string *err);
void stop();
void tick();
// 待激活时后端尚未启动，但Web声纹管理是独立本地功能：仍由宿主循环调用此入口
// 串行消费/tmp/xiaozhi-vp.cmd.*。正常运行时tick()内部已包含同一轮询。
void poll_local_commands();
Snapshot snapshot();

// ---- P2 双助手路由/会话接口（均由宿主 run 线程调用，除注明外）----
// 用当前 wake_words.conf 的中文名→拼音映射识别引擎回调的归一化 words。
bool matches_esphome_wake(const std::string &engine_words);
bool matches_xiaozhi_wake(const std::string &engine_words);
// 向唯一 VA 所有者发 VoiceAssistantRequest；不可用/错误返回 false（不静默串后端）。
bool begin_voice(const std::string &wake_phrase);
// 编码线程只读原子；true 时把 AEC 后 16k/mono/S16 交给 feed_uplink。
bool wants_uplink();
void feed_uplink(const int16_t *pcm, size_t frames);
// 任意线程可请求取消（静音/换后端）；实际发 stop/清队列在 tick 的 run 线程完成。
void request_cancel();
// Web 后端控制：任意线程请求由 run 线程安全地发起一轮 ESPHome 对话。
void request_voice_start();
bool take_voice_start_request();
Phase phase();
bool voice_active();   // 等待/收音/TTS/错误指示，用于 LED 与 duck
bool holds_audio();    // 需要 AEC/采集活跃
const char *phase_name(Phase p);

// 供后续阶段设置/清除 Home Assistant 侧回调；必须在 start 前、run 前调用。
void set_event_sink(void (*sink)(void *, int, const void *), void *ctx);

}  // namespace esphome
