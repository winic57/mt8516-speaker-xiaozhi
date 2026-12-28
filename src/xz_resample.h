// xz_resample.h —— 16k/24k 单声道 S16 → 44.1k 双声道 S32（线性插值，相位连续）
//
// 与 x1va 的 dsp::Upsampler 算法一致，只把固定 16k 改成可变输入率：
//   24k → 44.1k 每 60ms 帧 1440 → 2646 帧；16k → 44.1k 960 → 2646 帧。
// 输出格式是 audio_bus 要求的 44.1k/2ch/S32 交织。
#pragma once

#include <cstddef>
#include <cstdint>

namespace xz_resample {

class Resampler {
 public:
  void init(int in_rate, int out_rate = 44100);
  void reset();

  // 返回写入 out 的帧数（每帧 2 个 int32）
  size_t process(const int16_t *in, size_t in_frames, int32_t *out, size_t out_capacity);

  int in_rate() const { return in_rate_; }

 private:
  int in_rate_ = 16000;
  int out_rate_ = 44100;
  double ratio_ = 44100.0 / 16000.0;
  double pos_ = 0.0;
  int16_t last_ = 0;
  bool have_last_ = false;
};

}  // namespace xz_resample
