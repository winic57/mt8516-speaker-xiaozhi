// dsp.cpp —— 波束求和与重采样
#include "dsp.h"

#include <cmath>
#include <cstring>

namespace dsp {

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kRadiusM = 0.036;   // 6 麦环形半径（直径 72mm）
constexpr double kSoundMps = 343.0;  // 声速
constexpr double kRate = 16000.0;
}  // namespace

bool normalize_doa(float in, float *out) {
  if (!std::isfinite(in) || in < -180.f || in > 360.f) return false;
  double v = std::fmod(static_cast<double>(in), 360.0);
  if (v < 0.0) v += 360.0;
  if (v >= 360.0) v = 0.0;
  if (out) *out = static_cast<float>(v);
  return true;
}

void BeamSum::process(const int16_t *in, int16_t *out, size_t frames, float doa_deg) {
  // 每个麦相对声源的到达时差（样本） = r*cos(theta - theta_k)/c * fs
  double max_tau = kRadiusM / kSoundMps * kRate;  // ≈1.68
  int need = static_cast<int>(std::ceil(max_tau)) + 1;
  if (need > kHist) need = kHist;

  // 首块：把前 need 帧填成第一帧，避免用零造成爆音
  if (!primed_) {
    for (int c = 0; c < kMics; c++) {
      for (int k = 0; k < kHist; k++) hist_[c][k] = in[c];
    }
    primed_ = true;
  }

  float valid_doa = 0.f;
  const bool directional = normalize_doa(doa_deg, &valid_doa);
  double tau[kMics] = {};
  if (directional) {
    for (int k = 0; k < kMics; k++) {
      double theta_k = k * 60.0 * kPi / 180.0;
      double theta = static_cast<double>(valid_doa) * kPi / 180.0;
      tau[k] = kRadiusM * std::cos(theta - theta_k) / kSoundMps * kRate;
    }
  }

  for (size_t i = 0; i < frames; i++) {
    double acc = 0;
    if (!directional) {
      // 无有效DOA：6麦等权平均。损失一定定向增益，但避免把0°错当声源。
      for (int c = 0; c < kMics; c++) acc += static_cast<double>(in[i * 8 + c]);
      acc /= kMics;
    } else {
      for (int c = 0; c < kMics; c++) {
        // 取 i - tau 处的样本：i 之前的值从 hist_ 取，之后的从 in 取
        double pos = static_cast<double>(i) - tau[c];
        int i0 = static_cast<int>(std::floor(pos));
        double frac = pos - i0;
        auto sample = [&](int idx) -> double {
          if (idx < 0) {
            int h = kHist + idx;  // idx ∈ [-need, -1]
            if (h < 0) h = 0;
            return static_cast<double>(hist_[c][h]);
          }
          if (static_cast<size_t>(idx) >= frames) return static_cast<double>(in[(frames - 1) * 8 + c]);
          return static_cast<double>(in[static_cast<size_t>(idx) * 8 + c]);
        };
        double s = sample(i0) * (1.0 - frac) + sample(i0 + 1) * frac;
        acc += s;
      }
    }
    if (directional) acc /= kMics;
    double v = acc;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    out[i] = static_cast<int16_t>(v);
  }

  // 更新历史
  size_t start = (frames > static_cast<size_t>(kHist)) ? frames - kHist : 0;
  int got = static_cast<int>(frames - start);
  for (int c = 0; c < kMics; c++) {
    // 左移，保留最后 kHist 帧
    int keep = kHist - got;
    if (keep > 0) {
      for (int k = 0; k < keep; k++) hist_[c][k] = hist_[c][k + got];
    }
    for (int k = 0; k < got; k++) {
      hist_[c][keep + k] = in[(start + static_cast<size_t>(k)) * 8 + c];
    }
  }
}

size_t Upsampler::process(const int16_t *in, size_t in_frames, int32_t *out, size_t out_capacity) {
  const double ratio = 44100.0 / 16000.0;
  size_t out_n = 0;
  for (size_t i = 0; i < in_frames; i++) {
    int16_t s1 = in[i];
    int16_t s0 = have_last_ ? last_ : s1;
    // 在本段 [i-1, i] 之间按 pos_ 线性插值，直到越过 i
    while (pos_ < 1.0) {
      double v = s0 + (static_cast<double>(s1) - s0) * pos_;
      int32_t v32 = static_cast<int32_t>(v * 65536.0);
      if (out_n + 2 > out_capacity) return out_n;
      out[out_n * 2 + 0] = v32;
      out[out_n * 2 + 1] = v32;
      out_n++;
      pos_ += 1.0 / ratio;
    }
    pos_ -= 1.0;
    last_ = s1;
    have_last_ = true;
  }
  return out_n;
}

// 一阶 IIR 高通：y[n] = x[n] - x[n-1] + R·y[n-1]
// R = 1 - 2π·fc/fs。fc=100Hz、fs=16000 → R ≈ 0.96073。
// 特性（理论值，测试有逐项验证）：
//   直流（0Hz）→ 完全消除；50Hz → |H|≈0.45（-7dB）；1kHz → |H|≈0.995（-0.04dB）
void HighPass::process(int16_t *s, size_t n) {
  constexpr double R = 0.96073;
  for (size_t i = 0; i < n; i++) {
    double x = static_cast<double>(s[i]);
    double y = x - x1_ + R * y1_;
    x1_ = x;
    y1_ = y;
    // 稳态下 |y| <= |x| + |x1| + R·|y1| 的量级，不会溢出；clamp 只是保险
    int v = static_cast<int>(y);
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    s[i] = static_cast<int16_t>(v);
  }
}

// ---- 麦克风健康自检 ----
void MicHealth::reset() {
  n_ = 0;
  for (int c = 0; c < 6; c++) {
    sum_[c] = 0;
    sum2_[c] = 0;
    clip_[c] = 0;
    for (int j = 0; j < 6; j++) sumij_[c][j] = 0;
  }
}

void MicHealth::feed(const int32_t *s32_8ch, size_t frames) {
  for (size_t i = 0; i < frames && n_ < kTargetFrames; i++) {
    const int32_t *f = s32_8ch + i * 8;
    for (int c = 0; c < 6; c++) {
      double v = static_cast<double>(f[c]);
      sum_[c] += v;
      sum2_[c] += v * v;
      if (f[c] >= kClipLevel || f[c] <= -kClipLevel) clip_[c]++;
    }
    for (int a = 0; a < 6; a++)
      for (int b = a; b < 6; b++) sumij_[a][b] += static_cast<double>(f[a]) * f[b];
    n_++;
  }
}

MicReport MicHealth::analyze() const {
  MicReport r;
  if (n_ == 0) return r;
  const double dn = static_cast<double>(n_);
  for (int c = 0; c < 6; c++) {
    double mean = sum_[c] / dn;
    double var = sum2_[c] / dn - mean * mean;
    if (var < 0) var = 0;
    r.rms[c] = std::sqrt(sum2_[c] / dn);
    r.clipped[c] = clip_[c];
  }
  // 以 6 路 RMS 的中位数为基准（不取均值：一路异常时均值会被拉偏）
  double sorted[6];
  for (int c = 0; c < 6; c++) sorted[c] = r.rms[c];
  for (int i = 1; i < 6; i++) {  // 插入排序，6 个元素足够
    double k = sorted[i];
    int j = i - 1;
    while (j >= 0 && sorted[j] > k) {
      sorted[j + 1] = sorted[j];
      j--;
    }
    sorted[j + 1] = k;
  }
  const double ref = (sorted[2] + sorted[3]) / 2.0;
  // 整段几乎没有能量（S32 量纲下 1000 约 -190dBFS，真实环境不可能）→
  // 麦克风没开/全断，此时没有可比较的基准，不做电平判定（否则 6 路全报异常）
  if (ref < 1000.0) {
    r.no_signal = true;
    return r;
  }
  for (int c = 0; c < 6; c++) {
    r.rel_db[c] = ref > 0 ? 20.0 * std::log10(r.rms[c] / ref) : -999.0;
    // 判据：电平偏离中位数超门限（两个方向都算），或存在削顶
    bool level_bad = (r.rel_db[c] < -kRelThresholdDb || r.rel_db[c] > kRelThresholdDb);
    bool clip_bad = r.clipped[c] > 0;
    r.bad[c] = level_bad || clip_bad;
    if (r.bad[c]) r.bad_count++;
  }
  // 通道间相关（Pearson，用累积量直接算）
  double cmin = 1.0, cmax = -1.0;
  bool first = true;
  for (int a = 0; a < 6; a++) {
    for (int b = a + 1; b < 6; b++) {
      double ma = sum_[a] / dn, mb = sum_[b] / dn;
      double va = sum2_[a] / dn - ma * ma;
      double vb = sum2_[b] / dn - mb * mb;
      double cov = sumij_[a][b] / dn - ma * mb;
      if (va <= 0 || vb <= 0) continue;
      double c = cov / std::sqrt(va * vb);
      if (first) {
        cmin = cmax = c;
        first = false;
      } else {
        if (c < cmin) cmin = c;
        if (c > cmax) cmax = c;
      }
    }
  }
  r.corr_min = cmin;
  r.corr_max = cmax;
  return r;
}

}  // namespace dsp
