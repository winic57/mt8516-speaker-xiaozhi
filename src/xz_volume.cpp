// xz_volume.cpp —— 叮咚软件主音量与本地静音状态
#include "xz_volume.h"

#include "audio_bus.h"
#include "audio_out.h"
#include "xz_log.h"
#include "xz_sendspin.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>

namespace xz_volume {
namespace {

std::atomic<int> g_level{8};
std::atomic<int> g_volume{52};
std::atomic<bool> g_muted{false};  // 本地静音（249）
// 串行化“改状态 + apply 三个副作用”。apply 必须在此锁内调用；只读接口保持原子
// 读取供音频热路径/状态页使用。禁止持锁反向调用 xz_volume。
std::mutex g_apply_mu;

int clamp_level(int lv) { return std::max(0, std::min(kLevelCount - 1, lv)); }

// ramp_ms=0 立即生效（初始化）；日常档位切换 80ms 淡变；静音快速收、解除慢放。
void apply(int ramp_ms) {
  const bool silent = g_muted.load();
  const float target = silent ? 0.0f : static_cast<float>(g_volume.load()) / 100.0f;
  audio_out::set_mic_muted(g_muted.load());
  audio_bus::set_device_gain(target, ramp_ms);
  // Sendspin 的静音是"静默消费、保时间线"；本地静音时压到 0 但不丢帧。
  xz_sendspin::set_muted(silent);
}

}  // namespace

const int kCurve[kLevelCount] = {1, 2, 4, 8, 16, 24, 30, 40, 52, 68, 75, 100};

int level_for_pct(int pct) {
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  int best = 0;
  int best_dist = 1000;
  for (int i = 0; i < kLevelCount; i++) {
    const int d = std::abs(kCurve[i] - pct);
    if (d < best_dist) {
      best_dist = d;
      best = i;
    }
  }
  return best;
}

bool init(int initial) {
  std::lock_guard<std::mutex> lk(g_apply_mu);
  const int lv = level_for_pct(initial);
  g_level.store(lv);
  g_volume.store(kCurve[lv]);
  g_muted.store(false);
  apply(0);
  xz_log::info("volume: level=%d curve=%d%% (software master gain)", lv, g_volume.load());
  return true;
}

bool set(int v) {
  std::lock_guard<std::mutex> lk(g_apply_mu);
  const int lv = level_for_pct(v);
  g_level.store(lv);
  g_volume.store(kCurve[lv]);
  apply(80);
  xz_log::info("volume: set %d -> level=%d curve=%d%%%s", v, lv, g_volume.load(),
               g_muted.load() ? " (muted)" : "");
  return true;
}

int step(int delta_levels) {
  std::lock_guard<std::mutex> lk(g_apply_mu);
  const int lv = clamp_level(g_level.load() + delta_levels);
  g_level.store(lv);
  g_volume.store(kCurve[lv]);
  apply(80);
  return g_volume.load();
}

int get() { return g_volume.load(); }
int level() { return g_level.load(); }

bool set_mute(bool m) {
  std::lock_guard<std::mutex> lk(g_apply_mu);
  const bool prev = g_muted.exchange(m);
  if (prev != m) {
    // 本地静音：Voice/Media 走 audio_out 的 mic-muted 守卫；Sendspin 由 apply 处理。
    apply(m ? 5 : 200);
  }
  xz_log::info("volume: local mute %s", m ? "on" : "off");
  return true;
}

bool muted() { return g_muted.load(); }

void reapply() {
  // audio_out::start() 重置了所有总线增益（含设备主音量），这里全部重新施加。
  std::lock_guard<std::mutex> lk(g_apply_mu);
  apply(0);
  xz_sendspin::reapply_gain();
}

}  // namespace xz_volume
