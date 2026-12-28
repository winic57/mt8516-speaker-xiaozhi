// audio_bus.h —— 多路音频总线（纯内存：无 ALSA、无线程，可在 host 上单测）
//
// 为什么需要它
// ------------
// 以前所有出声（提示音 / TTS / URL 音乐）挤在同一个 FIFO 里，clear() 一清就是全部。
// 表现：多台设备同时被唤醒时，输家那台的音乐也会被清掉一截（不是静音，是断音）。
// 而 Sendspin 要求"音乐不被打断、只有人声通道被抢占"，所以必须按来源分路：
// 各路独立缓冲、独立增益，最后求和输出。
//
// 三路语义（对应 docs/ref-Sendspin方案-v0.3.md §4.2.1 的仲裁表）
//   Voice    —— 提示音 / TTS / announce（都是人声，彼此仍按现有逻辑抢占）
//   Media    —— ESPHome media_player 的 URL 音乐（MP3 解码后）
//   Sendspin —— Music Assistant 推来的 PCM
//   AirPlay  —— AirPlay接收FIFO解码出的PCM
//   BtAudio  —— 手机A2DP SINK经原厂btservice解码、桥接到本机FIFO的PCM
//
// 本模块只管"数据 + 增益 + 求和"；什么时候该谁出声，由仲裁方（main）决定。
// 这样它不依赖 ALSA 和设备，可以在 PC 上跑单测（见 tests/test_audio_bus.cpp）。
#pragma once

#include <cstddef>
#include <cstdint>

namespace audio_bus {

enum class Src : int { Voice = 0, Media = 1, Sendspin = 2, AirPlay = 3, BtAudio = 4 };
constexpr int kSrcCount = 5;

constexpr int kRate = 44100;
constexpr int kCh = 2;

// 初始化各路容量（单位：帧）。只在启动时调一次（会重新分配内存）。
void init(size_t voice_frames, size_t media_frames, size_t sendspin_frames,
          size_t airplay_frames = static_cast<size_t>(kRate) * 3,
          size_t bt_frames = static_cast<size_t>(kRate) * 4);
// 默认容量：Voice 1.0s / Media 1.2s / Sendspin 1.5s（≈700KB S32）
void init_default();

// 推入 44.1k / 2ch / S32 交织数据。该路满了就丢最旧的（实时优先，绝不阻塞调用方）。
void push(Src s, const int32_t *pcm, size_t frames);

// 丢弃某一路尚未播出的内容。clear(Src::Voice) 不影响 Media / Sendspin。
void clear(Src s);
void clear_all();

// 增益（0..1）。ramp_ms > 0 时按帧线性渐变，避免满量程跳变产生咔哒声。
// 0 = 静默消费（数据照常出队，样本乘 0），不是停止出队 —— 停止会让帧号停住、恢复要重对齐。
void set_gain(Src s, float g, int ramp_ms);
float gain_target(Src s);
float gain_current(Src s);

// 用户音量（软件音量，0..1），与上面的仲裁增益**相乘**。
// 两者的分工：
//   set_gain      = 仲裁层（唤醒 duck、设备静音键），由本机策略控制
//   set_base_gain = 用户层（MA 播放器的音量滑块），由外部命令控制
// 最终输出 = 样本 × base × gain。互不覆盖，调 MA 音量不会把 duck/静音状态弄乱。
void set_base_gain(Src s, float g, int ramp_ms);
float base_gain_target(Src s);
float base_gain_current(Src s);

// 设备主音量（叮咚软件音量，0..1）：对所有输出路生效，与上面的仲裁增益、
// 各路用户增益相乘。叮咚没有可用的硬件音量控件，原厂音量也是播放端软件增益；
// 用独立的一层可以保证按键调音量不会覆盖 duck 或 MA/DLNA 的投放端音量。
void set_device_gain(float g, int ramp_ms);
float device_gain_target();
float device_gain_current();

// 把三路混合成 frames 帧写进 out（交织 S32）。某路没数据按静音算，不足补静音。
// 返回值 = 本次推进的帧数（等于 frames）。
size_t mix(int32_t *out, size_t frames);

// 某路积压
size_t queued_frames(Src s);
size_t queued_ms(Src s);
size_t queued_frames_total();

// 已输出的累计帧数（总线主时钟）。Step 3 的 target_frame 对齐以它为基准。
uint64_t out_frame();
// 清空所有路并把帧号归零（stop / 单测用）
void reset();

}  // namespace audio_bus
