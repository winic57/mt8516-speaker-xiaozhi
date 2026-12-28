// prompt.h —— 唤醒提示音（支持内置合成音 / 自定义 WAV）
//
// ★ 规避叮咚 Top2 的已知 bug（提示音被 STT 收进去变成"在呢打开客厅灯"）：
//   不是靠 AEC、也不是靠文本清洗，而是**时序上排除**：
//     唤醒 → ① 只播提示音（不上传任何音频、不发 VA 请求）
//          → ② 静默守卫（等扬声器余音+混响衰减，只喂唤醒引擎）
//          → ③ 才发 VoiceAssistantRequest 开始上行
//   上行音频的第一个样本必然产生在提示音之后，STT 里不可能出现它。
//
//   注意：如果提示音是**人声**（如叮咚的"在呢"），守卫要留够（默认给 400ms），
//   因为人声在混响里拖尾比"叮"长。用合成音则 300ms 足够。
#ifndef X1VA_PROMPT_H
#define X1VA_PROMPT_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace prompt {

// 载入自定义提示音（WAV：PCM 16/24/32bit，单/双声道，任意采样率）。
// 内部统一转成 44.1k / 2ch / S32_LE（设备播放要求，见 docs/00 §7.1）。
bool load_wav(const char *path);
// 直接从内存播一个 WAV（HA 的 TTS 是 http 取回来的字节流）
bool play_wav_memory(const uint8_t *data, size_t len, const char *dev = "hw:0,0");
int decode_wav_to_pcm(const uint8_t *data, size_t len, std::vector<int32_t> *out);

// 是否有自定义提示音
bool has_wav();

// 音量提示音（按键调音量且当前没在播放时播）。单独槽位，不与唤醒提示音冲突。
bool load_volume_wav(const char *path);

// 定时器铃声：预置的 TTS 音频（"主人，时间到了"×3）。加载失败则 play_timer 退回内置三音。
bool load_timer_wav(const char *path);
void play_timer(const char *dev = "hw:0,0");

// 离线/错误提示音：HA 没连上、或服务返回错误时用（本地反馈，不依赖网络）
bool load_offline_wav(const char *path);
bool load_error_wav(const char *path);
void play_offline(const char *dev = "hw:0,0");
void play_error(const char *dev = "hw:0,0");
int offline_ms();
int error_ms();
// 启动提示音（"启动语音助手"）。程序起来+音频就绪后播一次，**不依赖 HA 是否已连上** ——
// 它表达的是"设备活着"，服务可用与否由 offline 提示音负责（两者语义不同，别混）。
bool load_startup_wav(const char *path);
void play_startup(const char *dev = "hw:0,0");
int startup_ms();
// 定时器铃声时长（ms）。预置 WAV 缺失时返回内置三音时长（与 play_timer 的回退一致）。
int timer_ms();
int play_volume(const char *dev = "hw:0,0");

// 播放在后台线程（不阻塞采集，否则会 ALSA overrun）。返回标称时长 ms。
int play_wake(const char *dev = "hw:0,0");
// ESPHome/HA独立唤醒提示音槽位：未配置时用内置合成音，可与小智使用不同WAV。
// 加载失败返回false，play时仍回退内置音，保证唤醒不会无声。
bool load_esphome_wav(const char *path);
int play_wake_esphome(const char *dev = "hw:0,0");
// 只播内置三音（不管有没有自定义 WAV）——连续对话的"继续听"提示用
int play_chime(const char *dev = "hw:0,0");

// 后台是否还在播
bool busy();

// 静默守卫时长（提示音结束后的等待）
int guard_ms();
void set_guard_ms(int ms);

}  // namespace prompt

#endif  // X1VA_PROMPT_H
