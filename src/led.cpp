// led.cpp —— 叮咚 mini2 灯环后端（/dev/leds_control，84 字节双 step 帧）
#include "led.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>

namespace led {
namespace {

constexpr const char *kDev = "/dev/leds_control";
constexpr int kRing = 12;
constexpr int kColorLen = 84;
constexpr int kOffLen = 48;
constexpr int kColorOff = 12;
constexpr int kChain[kRing] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 0, 1, 2};

int g_fd = -1;
unsigned char g_frame[kColorLen];
// 写帧来自 run/按键/net 多线程；与 X1 一样全部串行化，不靠"上次颜色"去重。
std::mutex g_mu;

unsigned char clamp8(int v) {
  if (v < 0) return 0;
  if (v > 255) return 255;
  return static_cast<unsigned char>(v);
}

void clear_color_frame() {
  std::memset(g_frame, 0, sizeof(g_frame));
  g_frame[0] = 0x7f;
  g_frame[1] = 0x02;
  g_frame[2] = 0x02;
  g_frame[3] = 0x00;
}

// logical 0..11 -> 物理通道 CHAIN[logical]；组内字节顺序 B,G,R。
void put(int logical, int r, int g, int b) {
  if (logical < 0 || logical >= kRing) return;
  const int off = kColorOff + 3 * kChain[logical];
  g_frame[off] = clamp8(b);
  g_frame[off + 1] = clamp8(g);
  g_frame[off + 2] = clamp8(r);
}

bool write_locked(const unsigned char *data, int len) {
  if (g_fd < 0) return false;
  errno = 0;
  const ssize_t r = ::write(g_fd, data, static_cast<size_t>(len));
  // ★ 驱动成功时返回 0（实测），不能像普通文件那样判 r==len。
  if (r < 0) {
    std::printf("[led] write %d failed: %s\n", len, std::strerror(errno));
    return false;
  }
  return true;
}

// 调用方持 g_mu。step1 复制 step0：两段相同的渐变端点让常亮稳定。
bool show_color_locked() {
  std::memcpy(g_frame + 48, g_frame + kColorOff, 36);
  return write_locked(g_frame, kColorLen);
}

bool solid_locked(int r, int g, int b) {
  clear_color_frame();
  for (int i = 0; i < kRing; i++) put(i, r, g, b);
  return show_color_locked();
}

bool off_locked() {
  unsigned char f[kOffLen];
  std::memset(f, 0, sizeof(f));
  // 旧机验证过的全灭帧头：小端 0x00010123 -> 23 01 01 00。
  f[0] = 0x23;
  f[1] = 0x01;
  f[2] = 0x01;
  f[3] = 0x00;
  return write_locked(f, kOffLen);
}

int tri(int phase) {
  int p = phase % 22;
  if (p < 0) p += 22;
  return (p <= 10) ? p : (21 - p);
}

}  // namespace

bool init() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_fd >= 0) return true;
  g_fd = ::open(kDev, O_WRONLY);
  if (g_fd < 0) {
    std::printf("[led] open %s failed: %s (LED disabled)\n", kDev, std::strerror(errno));
    return false;
  }
  std::printf("[led] %s opened (Dingdong 12-LED, 84-byte frames)\n", kDev);
  return true;
}

bool ready() { return g_fd >= 0; }

bool set_rgb(int r, int g, int b) {
  std::lock_guard<std::mutex> lk(g_mu);
  return solid_locked(r, g, b);
}

bool bars(int n, int r, int g, int b) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (n < 0) n = 0;
  if (n > kRing) n = kRing;
  clear_color_frame();
  // 原厂音量条 = CHAIN[pos..11] 的连续后缀，锚点固定在 CHAIN[11]=通道2。
  // n 颗时 pos=12-n：n=1 只亮通道2；n=12 全环亮。
  const int pos = kRing - n;
  for (int i = 0; i < n; i++) put(pos + i, r, g, b);
  return show_color_locked();
}

bool set_colors(const unsigned char rgb[12][3]) {
  std::lock_guard<std::mutex> lk(g_mu);
  clear_color_frame();
  for (int i = 0; i < kRing; ++i)
    put(i, rgb[i][0], rgb[i][1], rgb[i][2]);
  return show_color_locked();
}

bool breathe(int r, int g, int b, int phase) {
  std::lock_guard<std::mutex> lk(g_mu);
  const int v = tri(phase);           // 0..10
  const int lo = 3;                   // 保留 30% 底亮，避免看起来熄灭
  const int k = lo + v * (10 - lo) / 10;
  clear_color_frame();
  for (int i = 0; i < kRing; i++) put(i, r * k / 10, g * k / 10, b * k / 10);
  return show_color_locked();
}

bool spin(int r, int g, int b, int phase) {
  std::lock_guard<std::mutex> lk(g_mu);
  const int head = ((phase / 2) % kRing + kRing) % kRing;
  clear_color_frame();
  for (int i = 0; i < kRing; i++) {
    const int d = (head - i + kRing) % kRing;
    const int k = (d == 0) ? 10 : (d == 1) ? 5 : (d == 2) ? 2 : 0;
    put(i, r * k / 10, g * k / 10, b * k / 10);
  }
  return show_color_locked();
}

bool off() {
  std::lock_guard<std::mutex> lk(g_mu);
  return off_locked();
}

bool idle() { return off(); }
bool listen() { return set_rgb(0, 0, 255); }    // 蓝
bool think() { return set_rgb(0, 160, 200); }   // 青
bool speak() { return set_rgb(0, 200, 0); }     // 绿
bool mute() { return set_rgb(255, 0, 0); }      // 红
bool error() { return set_rgb(255, 120, 0); }   // 橙

// 叮咚没有 X1 的独立顶灯；保留接口供共享策略层调用，返回成功且不触碰硬件。
bool top_mix(int, int) { return true; }
bool top_white(int) { return true; }
bool top_red(int) { return true; }
bool top_off() { return true; }

}  // namespace led
