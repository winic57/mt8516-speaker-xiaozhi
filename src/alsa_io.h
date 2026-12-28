// alsa_io.h —— ALSA 采集/播放（dlopen 方式，零编译期依赖）
//
// 为什么不直接 #include <alsa/asoundlib.h>：
//   1. 交叉编译环境没有 aarch64 的 ALSA 头与 stub 库；
//   2. 设备上 libasound.so.2 是 glibc 动态库，链接期依赖会带来 ABI 风险。
// dlopen 运行时解析符号，程序对 ALSA 的依赖只在"真正要用时"存在。
//
// 设备实测参数（docs/00 §7）：
//   采集 hw:0,1  S32_LE 16000Hz 8ch（ch0-5=6 麦，ch6 直流，ch7 AEC 参考）
//   播放 hw:0,0  S32_LE 44100Hz 2ch（必须 32 位，S16 会"成功但无声"）
#ifndef X1VA_ALSA_IO_H
#define X1VA_ALSA_IO_H

#include <cstddef>
#include <cstdint>
#include <string>

namespace audio {

class PcmIn {
 public:
  ~PcmIn();
  // format: 采样位宽描述，本设备采集固定 S32_LE
  // period_frames: 一个周期多少帧（160=10ms）；buffer_periods: 缓冲容纳几个周期。
  // 20ms 周期 + 4 周期缓冲 = 80ms 余量，足够挡住引擎推理造成的抖动（否则会 overrun 丢帧）。
  bool open(const char *dev, unsigned rate, unsigned channels, unsigned period_frames = 320,
            unsigned buffer_periods = 4);
  // 读 frames 帧（交织），返回读到的帧数；<0 表示错误（已被 snd_pcm_recover 尽力恢复）
  long read(int32_t *buf, size_t frames);
  void close();
  bool is_open() const { return pcm_ != nullptr; }
  unsigned channels() const { return channels_; }
  unsigned rate() const { return rate_; }
  const char *last_error() const { return err_.c_str(); }

 private:
  void *pcm_ = nullptr;
  unsigned rate_ = 0;
  unsigned channels_ = 0;
  std::string err_;
};

class PcmOut {
 public:
  ~PcmOut();
  bool open(const char *dev, unsigned rate, unsigned channels, unsigned period_frames = 880,
            unsigned buffer_periods = 4);
  // 写 frames 帧（交织 S32_LE）。
  //   返回 0  = 全部写入
  //   返回 -2 = 等待空位超时（本块丢弃，timeouts_ 自增）—— 设备不再消费，
  //             调用方据此判断 DMA 是否冻结，走自愈流程
  //   返回 <0 = 硬错误（recover 也救不回来）
  int write(const int32_t *buf, size_t frames);
  // 丢弃缓冲内容并 prepare（停止/自愈用）。会唤醒阻塞中的 write。
  int drop();
  // 仅由持有PCM的writer调用：ALSA缓冲中尚未播出的帧数。
  bool delay_frames(long *frames);
  void drain();
  void close();
  bool is_open() const { return pcm_ != nullptr; }
  const char *last_error() const { return err_.c_str(); }
  // 累计 underrun 次数（缓冲被抽空 → ALSA 自动 recover）。
  // 上层据此判断"有没有断音"，比靠人耳听可靠。
  unsigned underruns() const { return underruns_; }
  // 累计等待超时次数（不计入 underrun：那是设备不消费，不是我们喂慢了）。
  unsigned timeouts() const { return timeouts_; }

 private:
  void *pcm_ = nullptr;
  std::string err_;
  unsigned underruns_ = 0;
  unsigned timeouts_ = 0;
};

// 把 S32_LE 交织（左对齐 24bit 有效）降到 S16_LE 交织，幅值不变（>>16）
void s32_to_s16(const int32_t *src, int16_t *dst, size_t samples);
// 从交织 8ch 里取第 ch 路，降为 S16 单声道
void extract_mono(const int32_t *src, int16_t *dst, size_t frames, unsigned channels, unsigned ch);

}  // namespace audio

#endif  // X1VA_ALSA_IO_H
