#include "xz_resample.h"

namespace xz_resample {

void Resampler::init(int in_rate, int out_rate) {
  in_rate_ = (in_rate > 0) ? in_rate : 16000;
  out_rate_ = (out_rate > 0) ? out_rate : 44100;
  ratio_ = static_cast<double>(out_rate_) / static_cast<double>(in_rate_);
  reset();
}

void Resampler::reset() {
  pos_ = 0.0;
  last_ = 0;
  have_last_ = false;
}

size_t Resampler::process(const int16_t *in, size_t in_frames, int32_t *out,
                          size_t out_capacity) {
  if (in == nullptr || out == nullptr || in_frames == 0 || out_capacity == 0) return 0;

  size_t out_n = 0;
  for (size_t i = 0; i < in_frames; i++) {
    const int16_t s1 = in[i];
    const int16_t s0 = have_last_ ? last_ : s1;
    // 在 [i-1, i] 之间按 pos_ 线性插值，直到越过 i
    while (pos_ < 1.0) {
      const double v = static_cast<double>(s0) +
                       (static_cast<double>(s1) - static_cast<double>(s0)) * pos_;
      const int32_t v32 = static_cast<int32_t>(v * 65536.0);
      if (out_n + 1 > out_capacity) return out_n;
      out[out_n * 2 + 0] = v32;
      out[out_n * 2 + 1] = v32;
      out_n++;
      pos_ += 1.0 / ratio_;
    }
    pos_ -= 1.0;
    last_ = s1;
    have_last_ = true;
  }
  return out_n;
}

}  // namespace xz_resample
