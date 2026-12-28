// audio_out.h —— 唯一的扬声器出口（44.1k/2ch/S32）
//
// 为什么要有这一层（踩过的坑）：
//   以前提示音和 TTS 各自 new 一个 PcmOut 去开 hw:0,0，谁先谁独占，
//   另一个就报 "Device or resource busy"。表现为：第一轮提示音正常，
//   之后唤醒就再也不响（提示音直接失败）。
//   另外 HA 推来的 msg106 音频如果一直没收到 end，那个 PcmOut 会永久占着设备。
//
// 做法（与叮咚 Top2 的 pb_ring 同思路）：进程内只有一个线程持有 PCM 设备，
// 所有要出声的东西都只是往队列里塞数据。
//
// 2026-10 起：队列从"一条"改成"三路"（见 audio_bus.h）。
//   Voice = 提示音/TTS/announce，Media = URL 音乐，Sendspin = Music Assistant 的 PCM。
//   三路求和后输出，所以 clear(Src) 只清指定那一路 —— 唤醒不再误伤正在放的音乐。
#pragma once

#include <cstddef>
#include <cstdint>

namespace audio_out {

// 出声来源。必须由调用方显式指定（不给默认值：默认值会让漏改的调用点静默走错路）。
enum class Src { Voice = 0, Media = 1, Sendspin = 2, AirPlay = 3 };

// 打开设备并启动播放线程（幂等）。失败返回 false，错误可通过 last_error() 取。
bool start(const char *dev = "hw:0,0");
void stop();
bool ready();
// AirPlay同步：writer在每次成功写入后采样snd_pcm_delay，记录CLOCK_MONOTONIC_RAW时刻。
// 44.1k域；读者用stamp外推尚未播完的硬件缓冲，不能从别的线程直接调用ALSA。
struct DelaySnapshot {
  uint64_t stamp_raw_ns = 0;
  uint64_t delay_frames = 0;
  uint32_t seq = 0;
};
bool read_delay_snapshot(DelaySnapshot *out);
const char *last_error();

// 44.1k / 2ch / S32 交织
bool push_s32(Src src, const int32_t *pcm, size_t frames);

// 16k / 单声道 / S16（HA 直接推来的 TTS 音频就是这个格式），内部升采样到 44.1k
bool push_s16_mono_16k(Src src, const int16_t *pcm, size_t frames);

// 某一路还有多少毫秒没播完。不传参数 = Media 路（媒体流控看的是自己那一路，
// 不该被同时播的 TTS 干扰）。
size_t queued_ms(Src src = Src::Media);

// 任一路有数据、或 ALSA 缓冲里还有没播完的尾巴
bool busy();

// 声卡累计 underrun 次数（ALSA 缓冲被抽空 → 自动 recover 的次数）。
// ★ 这是"有没有断音"的硬件真值：靠"我们自己的队列深度"判断会有盲区 ——
//   23ms 的队列见底不代表 ALSA 断了（ALSA 自己还有 139ms 缓冲），反过来也可能
//   队列看着不空而硬件已经 xrun。计数在 writer 线程累加，这里只读，
//   32 位对齐读，用作诊断不需要额外加锁。
unsigned underruns();

// 只看某一路：该路队列有数据，或该路的尾巴还没散完。
// 为什么需要它（2026-12-13，接 DLNA 时实测出来）：音乐不停时 busy() 恒为真，
// 半双工"等喇叭静音再开麦"就永远等不到，只能撞满 600ms 上限然后带着音乐开麦。
// 开麦真正要等的是 Voice 路（提示音/TTS）自己散完，与 Media 无关。
bool busy(Src src);

// 只丢弃指定那一路尚未播放的内容。唤醒打断 TTS 用 clear(Src::Voice)，
// 不要用 clear_all()，否则会把正在放的音乐一起清掉（多台设备时输家也会被误伤）。
void clear(Src src);
// 清所有路（announce 抢占 / 用户"暂停" / 麦克风静音时用）。
// 唤醒打断 TTS 请用 clear(Src::Voice) —— 那时候不该碰正在放的音乐。
void clear_all();

// 全局播放禁用（HA 开关）：true 之后 push 进来的一切都直接丢弃
void set_muted(bool m);
bool muted();

// 只看 HA 的"播放禁用"（不含设备静音键）。Sendspin 用它决定要不要丢帧：
// 设备静音键走"增益归零"（不丢帧，保持流连续），HA 禁用才丢帧。
bool output_muted();

// 设备静音键（本地静音，与 HA 的 set_muted 各自独立）。
// 语义（与语音助手设计一致："按下静音就是不想听也不想说"）：不收音、不播 TTS、
// 也不播音乐（URL / Sendspin）。两者任一为真 → muted() 为真、三路全部静音。
// ★ 为什么放在这里：Voice/Media 走 push_*() 的守卫，Sendspin 直写 audio_bus、
//   由 ss_player 自己的静音逻辑处理。统一成一个静音层，三路才都受控。
void set_mic_muted(bool m);

// 最近一次 push 的时刻（monotonic ms）。状态灯判断"正在播"要用它：
// busy() 在 TTS 小块之间会瞬间为 false，直接用它会让绿灯一闪一闪。
long long last_push_ms();

// ---- 三路总线新增（Step 3 的 Sendspin 时间对齐要用）----

// 已写入 ALSA 的累计帧数（总线主时钟）
uint64_t out_frame();

// "已写未播"的延迟（微秒）。取不到返回 0。
// snd_pcm_delay 由 writer 线程在每次 write 后刷新，这里只读缓存。
size_t latency_us();

// 设置某一路增益（0..1），ramp_ms > 0 时线性渐变。
// 0 = 静默消费（数据照常出队、样本乘 0），用于"音乐中唤醒"时压低音乐。
void set_gain(Src src, float g, int ramp_ms);
float gain(Src src);

}  // namespace audio_out
