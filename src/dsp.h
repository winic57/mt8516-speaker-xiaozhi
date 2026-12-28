// dsp.h —— 会话期音频处理（不依赖任何第三方库）
//
// 1) BeamSum：用唤醒事件给出的 DOA，对 6 颗麦做分数延迟对齐后求和 → 单声道。
//    几何假设：6 麦环形均布，半径 36mm（直径 72mm，见 docs/00 §7.3），48kHz 无关，按 16k 算。
//    相邻麦最大时差 36/343 ≈ 105 µs ≈ 1.7 样本 @16k，所以必须做分数延迟（整数延迟不够）。
// 2) Upsampler：HA 回传的 TTS 是 16k/mono/s16，设备播放要求 44.1k/stereo/S32_LE。
//
// 说明：这里不追求替代厂商引擎的内部波束（那是 AGC/NS/DOA/ACE/TDNN 一整套），
//      只求"会话上行音频"别退化成单麦，先把链路跑通；后续可换成引擎输出的处理音频。
#ifndef X1VA_DSP_H
#define X1VA_DSP_H

#include <cstddef>
#include <cstdint>

namespace dsp {

// 厂商唤醒引擎的DOA约定：有限数值，范围[-180,360]；负角/360归一到[0,360)。
// 缺失、NaN、明显越界返回false，调用方必须回退到上一有效值或全向平均，
// 不能把非法值当0°去做定向波束。
bool normalize_doa(float in, float *out);

class BeamSum {
 public:
  // in: 8ch 交织 S16（ch0-5 为 6 颗麦，已由采集线程降位）；out: frames 个 S16 单声道。
  // doa_deg非法时退化为6麦等权全向平均（不延迟对齐），不按0°误指向。
  void process(const int16_t *in, int16_t *out, size_t frames, float doa_deg);
  // 新一轮本地对话重新起始时清空历史，避免沿用上一轮/待机前的采样。
  void reset() {
    for (int c = 0; c < kMics; ++c)
      for (int k = 0; k < kHist; ++k) hist_[c][k] = 0;
    primed_ = false;
  }

 private:
  static constexpr int kMics = 6;
  static constexpr int kHist = 4;  // 需要的历史帧数（最大时差 ~1.7 样本）
  int16_t hist_[kMics][kHist] = {};
  bool primed_ = false;
};

class Upsampler {
 public:
  // in: 16k mono s16 → out: 44.1k stereo s32（交织）；返回输出帧数
  size_t process(const int16_t *in, size_t in_frames, int32_t *out, size_t out_capacity);
  void reset() { pos_ = 0.0; last_ = 0; have_last_ = false; }

 private:
  double pos_ = 0.0;
  int16_t last_ = 0;
  bool have_last_ = false;
};

// 高通滤波（去直流 + 低频隆隆），一阶 IIR，截止 ~100Hz @16k。
// 依据：文档 §11.5 —— 对所有 ASR 安全且纯收益；厂家 smart_box 同样在链路里做
// （实测 0~200Hz 占比 34%→19%）。只用于上行会话音频，不碰唤醒引擎的输入。
class HighPass {
 public:
  // 原地滤波 n 个样本。跨调用保持滤波状态（连续流）；如需重开调 reset()。
  void process(int16_t *s, size_t n);
  void reset() { x1_ = 0.0; y1_ = 0.0; }

 private:
  double x1_ = 0.0;  // 上一输入
  double y1_ = 0.0;  // 上一输出
};

// 麦克风健康自检结果
struct MicReport {
  double rms[6] = {};         // 各通道 RMS（S32 量纲）
  double rel_db[6] = {};      // 相对 6 路中位数的 dB
  long long clipped[6] = {};  // 削顶样本数
  bool bad[6] = {};           // 该路判为异常
  int bad_count = 0;
  bool no_signal = false;     // 整段几乎没有能量（麦克风没开/全断）→ 不做电平判定
  double corr_min = 0;        // 15 对通道相关里的最小值（正常 0.95~0.98；脱群≈0）
  double corr_max = 0;        // 最大值（≈1.0 说明两路共线/短路）
};

// 麦克风健康自检（照厂家 MicPickupStatusDetection 的思路：RMS 方差 + 通道间相关）。
//
// 依据 2026-10-25 同一台 002 的三次实测：
//   正常      6 路离散度 ±0.5~0.7 dB，通道间相关 0.95~0.98，无削顶
//   手指堵麦  该路不安静，反而削顶自激：+25~36 dB、满量程削顶、与其它通道相关≈0
//   ⇒ 判据必须同时覆盖「偏低（断路/完全堵死）」和「偏高/削顶（堵塞自激）」两个方向，
//     只看 RMS 偏低会把最常见的堵塞场景全部漏掉。
class MicHealth {
 public:
  static constexpr size_t kTargetFrames = 16000;      // 1 秒 @16k
  static constexpr double kRelThresholdDb = 6.0;      // 相对中位数超 ±6dB 判异常
  static constexpr int64_t kClipLevel = 2147483000;   // 接近 S32 满量程算削顶

  void feed(const int32_t *s32_8ch, size_t frames);   // 只取前 6 通道
  void reset();
  bool full() const { return n_ >= kTargetFrames; }
  MicReport analyze() const;

 private:
  size_t n_ = 0;
  double sum_[6] = {};
  double sum2_[6] = {};
  double sumij_[6][6] = {};  // x_i·x_j 累积（算通道间相关）
  long long clip_[6] = {};
};

}  // namespace dsp

#endif  // X1VA_DSP_H
