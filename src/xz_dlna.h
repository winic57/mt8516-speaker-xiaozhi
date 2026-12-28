// xz_dlna.h —— DLNA MediaRenderer（DMR）门面
//
// 定位：本设备没有屏幕，手机/平板用网易云、QQ音乐、酷狗"投送"音乐过来，
// 我们自己拉流、解码、从 audio_bus 的 Media 路出声。
//
// 设计来历（见 docs/DLNA-方案.md）：
//   · 进程内模块，不独立进程 —— 全机只有一个 hw:0,0，外部进程接管声卡会和 xiaozhi 抢；
//   · 协议层自研（SSDP/HTTP/SOAP/GENA），只对齐成熟实现的报文，不引它们的库；
//   · 解码用 dr_libs 单头文件（mp3/flac/wav），默认不声明 AAC/APE ——
//     SinkProtocolInfo 是"承诺书"，写了自己解不了 = 连上没声音。
//
// 与语音助手的关系（本文件的 API 就是为了这条）：
//   · 唤醒命中 / 会话活跃期间音乐在播 → on_wake()：Media 增益压到 dlna_duck（默认 0.2），
//     **不暂停**；幂等，可在会话主循环里反复调用（对话中才开播的音乐也靠它压）；
//   · 会话结束 → on_idle()：增益恢复 1.0（幂等；主循环非活跃时也会调，兜竞态）；
//   · 开麦判定 → media_playing()：半双工"等喇叭静音"必须把音乐排除在外，
//     否则音乐不停时永远等不到（xz_session 的 busy(Src::Voice) 依赖它）。
#pragma once

#include <cstdint>
#include <string>

#include "xz_config.h"

namespace xz_dlna {

// 启动/停止。start() 必须在 audio_out::start() 之后调用（要往总线推数据）。
// 投放端音量与设备硬件音量相互独立，所以不再依赖 xz_volume::init() 的先后。
// cfg.dlna == 0 时 start() 直接返回 true 且不起线程。
bool start(const xz_config::Config &cfg);
void stop();

// 是否已启动（配置关掉时为 false）
bool running();

// 当前是否真的在播音乐（仅 PLAYING；暂停/切换中不算）。
// 供 xz_session 判断"要不要预热 AEC / 唤醒要不要压音量"——暂停态没有声音要压，
// 也不该预热（2026-12-15：暂停态预热会让唤醒后的 hello 分支误判会话中途重连，
// 绕过提示音守卫、把"在呢"收进 STT）。
bool media_playing();

// 当前是否处于"对话中压音量"状态（仅用于日志/上报）
bool ducking();

// ---- 投放端音量（RenderingControl 的 Volume 语义）----
// ★ 设计（用户 2026-12-13 定案，与 x1va 一致）：**只改 Media 路的软件增益，
//   绝不碰设备硬件音量**。三条音量轴各管各的、相乘生效：
//     实际音乐音量 = 设备硬件音量 × (投放端/100) × duck
//   TTS/提示音走 Voice 路，完全不受投放端音量和 duck 影响。
//   默认 100、不落盘（重启回 100）。
void set_client_volume(int v);   // 0..100，200ms 渐变
int client_volume();

// 压音乐（到 dlna_duck），不暂停。幂等：返回 false 表示当前没在放音乐（无副作用）。
// 调用点：Session::on_wake（唤醒瞬间）+ Session::run 主循环（会话活跃期，每轮）。
bool on_wake();

// 回到空闲：恢复音乐音量。
void on_idle();

// ---- 播放控制（SOAP 的 Pause/Play 与 MCP 的 pause/resume 共用同一套实现）----
// source 只用于日志（"投放端" / "语音"）。
// pause_music：PLAYING → PAUSED_PLAYBACK；已暂停幂等 true；未投放/已停止 false。
bool pause_music(const char *source);
// resume_music：只在 PAUSED_PLAYBACK 生效（从暂停点继续）；已在播 true（幂等）；
//   STOPPED/NO_MEDIA 返回 false（不自动重播，重放由投放端 Play 决定）。
bool resume_music(const char *source);
// play_music：SOAP Play 语义 —— 非 NO_MEDIA 都能播（含停止后重放/曲终从头）。
bool play_music(const char *source);
// 宿主内部 URL 点播（HA media_player.play_media / Web 电台复用 DLNA 拉流解码）。
// 仅接受 http:// 或 https://；会替换当前 Media 路内容，失败时保持/恢复 STOPPED。
bool play_url(const std::string &uri, const std::string &title = "");
// 宿主内部停止当前 Media 路内容（与 SOAP Stop 同一状态语义）。
bool stop_music(const char *source);

// 状态快照（供 xz_report / webui 显示）
struct Status {
  bool running = false;
  bool playing = false;
  bool ducking = false;
  int port = 0;
  std::string friendly_name;
  std::string transport_state;   // STOPPED / PLAYING / PAUSED_PLAYBACK / NO_MEDIA_PRESENT
  std::string title;             // 当前曲目标题
  std::string codec;             // 嗅探到的容器：mp3/flac/wav/?
  int position_ms = 0;
  int duration_ms = 0;
  unsigned underruns = 0;        // 队列空导致的断音次数
  unsigned drops = 0;            // 总线满导致的丢帧次数（正常应恒为 0）
  std::string last_error;
};
Status status();

}  // namespace xz_dlna
