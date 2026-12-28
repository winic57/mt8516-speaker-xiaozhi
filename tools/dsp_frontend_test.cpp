// Host regression for post-wake uplink DOA normalization / BeamSum safety.
// Build (WSL/Linux): g++ -std=c++17 -O2 tools/dsp_frontend_test.cpp src/dsp.cpp src/wake_vendor.cpp -ldl -o artifacts/raw/dsp_frontend_test
#include "../src/dsp.h"
#include "../src/wake_vendor.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

namespace {
int failures = 0;
void expect(bool ok, const char *what) {
  std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) ++failures;
}
bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

double run_beam(float doa, int16_t *last) {
  constexpr double pi = 3.14159265358979323846;
  constexpr double r = 0.036, c = 343.0, rate = 16000.0, f = 1500.0;
  constexpr int frames = 960, blocks = 8;
  std::vector<int16_t> in(frames * 8), out(frames);
  dsp::BeamSum beam;
  for (int b = 0; b < blocks; ++b) {
    for (int i = 0; i < frames; ++i) {
      const double t = b * frames + i;
      // 声源位于90°：mic k相对参考提前tau_k个样本。
      for (int k = 0; k < 6; ++k) {
        const double theta = 90.0 * pi / 180.0;
        const double theta_k = k * 60.0 * pi / 180.0;
        const double tau = r * std::cos(theta - theta_k) / c * rate;
        const double v = 16000.0 * std::sin(2.0 * pi * f / rate * (t + tau));
        in[i * 8 + k] = static_cast<int16_t>(std::lround(v));
      }
      for (int k = 6; k < 8; ++k) in[i * 8 + k] = 0;
    }
    beam.process(in.data(), out.data(), frames, doa);
  }
  if (last) std::memcpy(last, out.data(), frames * sizeof(int16_t));
  double energy = 0;
  for (int i = frames / 2; i < frames; ++i) energy += double(out[i]) * out[i];
  return std::sqrt(energy / (frames - frames / 2));
}
}  // namespace

int main() {
  float a = 0;
  expect(dsp::normalize_doa(232.5f, &a) && near(a, 232.5f), "valid 232.5 preserved");
  expect(dsp::normalize_doa(-22.5f, &a) && near(a, 337.5f), "negative angle normalized");
  expect(dsp::normalize_doa(360.f, &a) && near(a, 0.f), "360 normalized to 0");
  expect(dsp::normalize_doa(0.f, &a) && near(a, 0.f), "0 preserved");
  expect(!dsp::normalize_doa(std::numeric_limits<float>::quiet_NaN(), &a), "NaN rejected");
  expect(!dsp::normalize_doa(std::numeric_limits<float>::infinity(), &a), "inf rejected");
  expect(!dsp::normalize_doa(-200.f, &a), "below -180 rejected");
  expect(!dsp::normalize_doa(400.f, &a), "above 360 rejected");

  const double rms_ok = run_beam(90.f, nullptr);
  const double rms_wrong = run_beam(180.f, nullptr);
  const double rms_omni = run_beam(std::numeric_limits<float>::quiet_NaN(), nullptr);
  std::printf("BeamSum RMS steered90=%.1f wrong180=%.1f omni=%.1f\n", rms_ok, rms_wrong, rms_omni);
  expect(rms_ok > 9000.0, "steered beam preserves target amplitude");
  expect(rms_ok > rms_wrong * 1.15, "correct direction beats wrong direction");
  expect(rms_ok > rms_omni * 1.15, "correct direction beats invalid-DOA omni fallback");

  int16_t out[960] = {};
  dsp::BeamSum omni;
  std::vector<int16_t> raw(960 * 8);
  for (int i = 0; i < 960; ++i)
    for (int k = 0; k < 8; ++k) raw[i * 8 + k] = static_cast<int16_t>((i * 37 + k * 101) % 20000 - 10000);
  omni.process(raw.data(), out, 960, -1000.f);
  bool exact = true;
  for (int i = 0; i < 960; ++i) {
    int sum = 0;
    for (int k = 0; k < 6; ++k) sum += raw[i * 8 + k];
    const int expected = sum / 6;
    if (std::abs(int(out[i]) - expected) > 1) exact = false;
  }
  expect(exact, "invalid DOA produces 6-mic omni average");

  wake::VendorWake parser;
  const std::string good = "{\"wakeup_words\":\"xiao zhi xiao zhi\",\"score\":\"0.48\",\"DOA\":\"-22.5\",\"wku_index\":5,\"is_wakeup\":1}";
  parser.on_wake_json(good.c_str(), int(good.size()));
  auto ge = parser.take_event();
  expect(ge.valid && ge.doa_valid && near(ge.doa, 337.5f), "JSON negative DOA marked valid+normalized");
  const std::string missing = "{\"wakeup_words\":\"xiao zhi xiao zhi\",\"score\":\"0.48\",\"wku_index\":5}";
  parser.on_wake_json(missing.c_str(), int(missing.size()));
  auto me = parser.take_event();
  expect(me.valid && !me.doa_valid, "JSON missing DOA marked invalid, not default 0");
  const std::string bad = "{\"wakeup_words\":\"x\",\"score\":0.4,\"DOA\":\"nan\"}";
  parser.on_wake_json(bad.c_str(), int(bad.size()));
  auto be = parser.take_event();
  expect(be.valid && !be.doa_valid, "JSON non-finite DOA marked invalid");

  std::printf("RESULT %s failures=%d\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
