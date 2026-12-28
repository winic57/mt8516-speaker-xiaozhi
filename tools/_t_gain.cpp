// _t_gain.cpp —— PC 上验证混音器的"三轴相乘"（不依赖 ALSA，audio_bus 是纯逻辑）
// 期望：out = 样本 × 投放端(base) × duck(gain)
#include <cstdio>
#include <vector>

#include "audio_bus.h"

int main() {
  audio_bus::init(44100, 44100 * 3, 44100 * 3);
  std::vector<int32_t> in(2048 * 2, 1000000);   // 每样本 1,000,000
  std::vector<int32_t> out(2048 * 2, 0);
  audio_bus::push(audio_bus::Src::Media, in.data(), 2048);

  // 每次 mix 前补 1024 帧（mix 会把队列消费掉，否则第二次量到的是静音）
  auto refill = [&] { audio_bus::push(audio_bus::Src::Media, in.data(), 1024); };
  audio_bus::set_base_gain(audio_bus::Src::Media, 0.37f, 0);
  audio_bus::set_gain(audio_bus::Src::Media, 0.2f, 0);
  refill();
  audio_bus::mix(out.data(), 1024);
  std::printf("投放端0.37 x duck0.20 -> %d（期望 74000）\n", out[0]);

  // 只改投放端（手机拖滑块），duck 保持不变
  audio_bus::set_base_gain(audio_bus::Src::Media, 1.0f, 0);
  refill();
  audio_bus::mix(out.data(), 1024);
  std::printf("投放端1.00 x duck0.20 -> %d（期望 200000）\n", out[0]);

  // 只改 duck（会话结束恢复），投放端保持
  audio_bus::set_gain(audio_bus::Src::Media, 1.0f, 0);
  refill();
  audio_bus::mix(out.data(), 1024);
  std::printf("投放端1.00 x duck1.00 -> %d（期望 1000000）\n", out[0]);
  return 0;
}
