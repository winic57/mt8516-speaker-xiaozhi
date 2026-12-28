// Host synthetic regression for the ported acoustic calibration analyzer.
// Build: g++ -std=c++17 -O2 -Wall -Wextra tools/acoustic_calib_test.cpp src/acoustic_calib.cpp -pthread -o artifacts/raw/acoustic_calib_test
#include "../src/acoustic_calib.h"

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <vector>

int main() {
  constexpr int rate = 16000, ch = 8, frames = 56000, sweep_n = 32000;
  std::vector<int16_t> sweep(sweep_n);
  double phase = 0.0;
  for (int i = 0; i < sweep_n; i++) {
    const double f = 200.0 + (4000.0 - 200.0) * (static_cast<double>(i) / sweep_n);
    phase += 2.0 * 3.141592653589793 * f / rate;
    sweep[i] = static_cast<int16_t>(std::lround(9000.0 * std::sin(phase)));
  }
  const int delay[6] = {0, 1, 2, -1, 0, 3};
  const double gain[6] = {1.0, 0.9, 0.8, 1.1, 1.2, 0.95};
  std::vector<int16_t> raw(size_t(frames) * ch, 0);
  for (int t = 0; t < frames; t++) {
    for (int c = 0; c < 6; c++) {
      const int s = t - delay[c];
      double v = (s >= 0 && s < sweep_n) ? gain[c] * sweep[s] : 0.0;
      // 轻微确定性底噪，避免理想零导致除零或虚假完美相关。
      v += ((t * 17 + c * 13) % 31) - 15;
      raw[size_t(t) * ch + c] = static_cast<int16_t>(std::lround(v));
    }
    const int sr = t - 2638;
    if (sr >= 0 && sr < sweep_n) raw[size_t(t) * ch + 7] = static_cast<int16_t>(sweep[sr] * 6 / 10);
  }
  acoustic_calib::Snapshot s;
  const bool ok = acoustic_calib::analyze_pcm_for_test(raw.data(), frames, &s);
  bool pass = ok && s.has_result;
  auto check = [&](bool c, const char *what) {
    std::printf("%s %s\n", c ? "PASS" : "FAIL", what);
    if (!c) pass = false;
  };
  check(ok && s.frames == frames, "full 3.5s capture analyzed");
  check(s.active_blocks >= 95 && s.active_blocks <= 105, "ch7 active sweep blocks detected");
  for (int c = 1; c < 6; c++) {
    char b[80];
    std::snprintf(b, sizeof(b), "mic%d integer lag expected %d got %d", c, delay[c], s.mic_lag[c]);
    check(s.mic_lag[c] == delay[c], b);
  }
  check(std::fabs(s.mic_rel_db[4] - 20.0 * std::log10(1.2)) < 0.2, "mic4 relative gain ~1.2x");
  check(std::fabs(s.mic_rel_db[2] - 20.0 * std::log10(0.8)) < 0.2, "mic2 relative gain ~0.8x");
  // 有整数样本时延的高频通道相关会下降甚至为负；同延时的mic0/mic4应接近1。
  check(s.corr_max > 0.999 && s.corr_min >= -1.0001 && s.corr_min < s.corr_max,
        "pair correlations bounded; zero-lag mic0/mic4 near 1");
  check(s.ref_delay_samples == 2638, "ch7 loopback delay identified as 2638 samples");
  check(std::fabs(s.ref_delay_ms - 164.875) < 0.02, "loopback delay ms = 164.875");
  check(s.ref_corr > 0.99, "loopback correlation >0.99");
  for (int c = 0; c < 6; c++) check(s.clip[c] == 0, "no false clipping");
  std::printf("metrics rms=[%.1f %.1f %.1f %.1f %.1f %.1f] rel=[%.2f %.2f %.2f %.2f %.2f %.2f] corr=[%.4f %.4f] ref=%d/%.2fms/%.4f active=%d\n",
              s.mic_rms[0], s.mic_rms[1], s.mic_rms[2], s.mic_rms[3], s.mic_rms[4], s.mic_rms[5],
              s.mic_rel_db[0], s.mic_rel_db[1], s.mic_rel_db[2], s.mic_rel_db[3], s.mic_rel_db[4],
              s.mic_rel_db[5], s.corr_min, s.corr_max, s.ref_delay_samples, s.ref_delay_ms, s.ref_corr,
              s.active_blocks);
  acoustic_calib::Snapshot short_s;
  check(!acoustic_calib::analyze_pcm_for_test(raw.data(), 1000, &short_s), "too-short capture rejected");
  std::printf("RESULT %s\n", pass ? "PASS" : "FAIL");
  return pass ? 0 : 1;
}
