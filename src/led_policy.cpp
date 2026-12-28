// led_policy.cpp —— 灯环单一决策入口：静音红 > 语音状态色 > 音量条 > 待机灯效
#include "led_policy.h"

#include "led.h"
#include "xz_log.h"
#include "xz_volume.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <vector>
#include <unistd.h>

namespace led_policy {
namespace {

Mode g_mode = Mode::Idle;
bool g_painted = false;
bool g_top_red = false;

bool g_ovr = false;
long long g_ovr_until = 0;

Effect g_fx = Effect::Auto;
int g_r = 255, g_g = 180, g_b = 80;
int g_brightness = 80;
long long g_anim_last = 0;
unsigned g_anim_step = 0;
std::string g_path;

std::mutex g_mu;

long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int clamp_int(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

void paint(Mode m) {
  switch (m) {
    case Mode::Idle: led::idle(); break;
    case Mode::Connecting: led::think(); break;
    case Mode::Listening: led::listen(); break;
    case Mode::Speaking: led::speak(); break;
    case Mode::Error: led::error(); break;
  }
}

void hsv_rgb(int h, int s, int v, int *r, int *g, int *b) {
  // h:0..359, s/v:0..255
  const int c = v * s / 255;
  const int hp = ((h % 360) + 360) % 360 / 60;
  const int rem = ((h % 360) + 360) % 360 % 60;
  const int x = c * (60 - std::abs(rem * 2 - 60)) / 60;
  int rr = 0, gg = 0, bb = 0;
  switch (hp) {
    case 0: rr = c; gg = x; break;
    case 1: rr = x; gg = c; break;
    case 2: gg = c; bb = x; break;
    case 3: gg = x; bb = c; break;
    case 4: rr = x; bb = c; break;
    default: rr = c; bb = x; break;
  }
  const int m = v - c;
  *r = rr + m;
  *g = gg + m;
  *b = bb + m;
}

// 调用方持 g_mu。只画待机灯效（非静音、Idle）。
bool paint_effect_locked() {
  const int rr = g_r * g_brightness / 100;
  const int gg = g_g * g_brightness / 100;
  const int bb = g_b * g_brightness / 100;
  bool ok = true;
  switch (g_fx) {
    case Effect::Solid: ok = led::set_rgb(rr, gg, bb); break;
    case Effect::Breathe:
      ok = led::breathe(rr, gg, bb, static_cast<int>(g_anim_step % 22));
      break;
    case Effect::Spin:
      ok = led::spin(rr, gg, bb, static_cast<int>(g_anim_step % 264));
      break;
    case Effect::Rainbow: {
      unsigned char rgb[12][3]{};
      const int off = static_cast<int>((g_anim_step * 8) % 360);
      for (int i = 0; i < 12; ++i) {
        int r, g, b;
        hsv_rgb(off + i * 30, 255, g_brightness * 255 / 100, &r, &g, &b);
        rgb[i][0] = static_cast<unsigned char>(r);
        rgb[i][1] = static_cast<unsigned char>(g);
        rgb[i][2] = static_cast<unsigned char>(b);
      }
      ok = led::set_colors(rgb);
      break;
    }
    default: break;
  }
  if (!ok) xz_log::warn("led: 待机灯效 %s 写入失败", effect_name(g_fx));
  return ok;
}

bool effect_should_show_locked() {
  return g_mode == Mode::Idle && !xz_volume::muted() && g_fx != Effect::Auto;
}

void paint_muted() {
  if (!led::mute()) xz_log::warn("led: 灯环红色写入失败");
  if (!g_top_red) {
    const bool top_ok = led::top_red();
    if (!top_ok) xz_log::warn("led: 顶灯红色写入失败");
    g_top_red = top_ok;
  }
}

void paint_normal() {
  if (g_top_red) {
    led::top_off();
    g_top_red = false;
  }
  if (effect_should_show_locked()) {
    paint_effect_locked();
  } else {
    paint(g_mode);
  }
}

void save_locked() {
  if (g_path.empty()) return;
  char buf[256];
  const int n = std::snprintf(
      buf, sizeof(buf),
      "# dingdong standby led effect v1\neffect=%s\nr=%d\ng=%d\nb=%d\nbrightness=%d\n",
      effect_name(g_fx), g_r, g_g, g_b, g_brightness);
  if (n <= 0) return;
  const std::string tmp = g_path + ".tmp";
  FILE *f = std::fopen(tmp.c_str(), "wb");
  if (!f) {
    xz_log::warn("led: 无法写入灯效配置 %s", tmp.c_str());
    return;
  }
  const bool ok = std::fwrite(buf, 1, static_cast<size_t>(n), f) == static_cast<size_t>(n) &&
                  std::fflush(f) == 0;
  std::fclose(f);
  if (!ok || ::rename(tmp.c_str(), g_path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    xz_log::warn("led: 灯效配置保存失败 %s", g_path.c_str());
  }
}

// WebUI 与宿主分进程：每请求一个 /tmp 文件，由实时循环串行消费。
// 与 voiceprint 命令通道相同，不开放核心端口、不把配置写权限交给浏览器进程。
void poll_commands() {
  DIR *d = ::opendir("/tmp");
  if (!d) return;
  std::vector<std::string> names;
  while (dirent *e = ::readdir(d)) {
    if (std::strncmp(e->d_name, "xiaozhi-led.cmd.", 16) == 0) names.emplace_back(e->d_name);
  }
  ::closedir(d);
  for (const auto &n : names) {
    const std::string path = "/tmp/" + n;
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) continue;
    char buf[160]{};
    const size_t got = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    ::unlink(path.c_str());
    std::string line(buf, got);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    Effect e = Effect::Auto;
    int r = 0, g = 0, b = 0, brightness = 80;
    char effect_buf[32]{};
    if (line == "auto") {
      set_effect(Effect::Auto, g_r, g_g, g_b, g_brightness);
    } else if (std::sscanf(line.c_str(), "set|%31[^|]|%d|%d|%d|%d", effect_buf, &r, &g, &b,
                           &brightness) == 5 &&
               parse_effect(effect_buf, &e)) {
      set_effect(e, r, g, b, brightness);
    } else {
      xz_log::warn("led: 忽略无法解析的 Web 灯效命令（%zu字节）", got);
    }
  }
}

}  // namespace

const char *effect_name(Effect e) {
  switch (e) {
    case Effect::Auto: return "auto";
    case Effect::Solid: return "solid";
    case Effect::Breathe: return "breathe";
    case Effect::Spin: return "spin";
    case Effect::Rainbow: return "rainbow";
  }
  return "auto";
}

bool parse_effect(const std::string &name, Effect *out) {
  if (!out) return false;
  if (name == "auto" || name == "voice") *out = Effect::Auto;
  else if (name == "solid") *out = Effect::Solid;
  else if (name == "breathe") *out = Effect::Breathe;
  else if (name == "spin") *out = Effect::Spin;
  else if (name == "rainbow") *out = Effect::Rainbow;
  else return false;
  return true;
}

void init(const std::string &path) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_path = path;
  FILE *f = std::fopen(path.c_str(), "rb");
  if (!f) return;  // 没有文件 = 默认 Auto，不创建文件
  char line[160];
  while (std::fgets(line, sizeof(line), f)) {
    char *p = line;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '#' || *p == '\n' || *p == '\r' || !*p) continue;
    char *eq = std::strchr(p, '=');
    if (!eq) continue;
    *eq++ = 0;
    char *val = eq;
    const size_t len = std::strlen(val);
    if (len && (val[len - 1] == '\n' || val[len - 1] == '\r')) val[len - 1] = 0;
    if (std::strcmp(p, "effect") == 0) {
      Effect e = Effect::Auto;
      if (parse_effect(val, &e)) g_fx = e;
    } else if (std::strcmp(p, "r") == 0) g_r = clamp_int(std::atoi(val), 0, 255);
    else if (std::strcmp(p, "g") == 0) g_g = clamp_int(std::atoi(val), 0, 255);
    else if (std::strcmp(p, "b") == 0) g_b = clamp_int(std::atoi(val), 0, 255);
    else if (std::strcmp(p, "brightness") == 0)
      g_brightness = clamp_int(std::atoi(val), 0, 100);
  }
  std::fclose(f);
  xz_log::info("led: 加载待机灯效 %s rgb=%d,%d,%d brightness=%d", effect_name(g_fx), g_r, g_g,
               g_b, g_brightness);
}

bool set_effect(Effect effect, int r, int g, int b, int brightness) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_fx = effect;
  g_r = clamp_int(r, 0, 255);
  g_g = clamp_int(g, 0, 255);
  g_b = clamp_int(b, 0, 255);
  g_brightness = clamp_int(brightness, 0, 100);
  g_anim_step = 0;
  g_anim_last = now_ms();
  g_ovr = false;  // 新灯效优先于尚未到期的音量条
  save_locked();
  bool ok = true;
  if (xz_volume::muted()) {
    paint_muted();
  } else {
    if (g_top_red) {
      led::top_off();
      g_top_red = false;
    }
    if (effect_should_show_locked()) ok = paint_effect_locked();
    else paint(g_mode);
  }
  g_painted = true;
  xz_log::info("led: 待机灯效设为 %s rgb=%d,%d,%d brightness=%d%s", effect_name(g_fx), g_r,
               g_g, g_b, g_brightness,
               g_mode == Mode::Idle ? "" : "（语音状态优先，空闲时显示）");
  return ok;
}

Status status() {
  std::lock_guard<std::mutex> lk(g_mu);
  Status s;
  s.effect = g_fx;
  s.r = g_r;
  s.g = g_g;
  s.b = g_b;
  s.brightness = g_brightness;
  s.visible = effect_should_show_locked();
  return s;
}

void set_mode(Mode m) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (m == g_mode && g_painted) return;
  const bool left_idle = m != g_mode && g_mode == Mode::Idle;
  g_mode = m;
  g_painted = true;
  g_ovr = false;
  if (left_idle) {
    g_anim_step = 0;
    g_anim_last = now_ms();
  }
  if (xz_volume::muted()) {
    paint_muted();
    return;
  }
  paint_normal();
}

void show_volume(int level) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (xz_volume::muted()) return;
  if (level < 0) level = 0;
  if (level > 100) level = 100;
  const int n = xz_volume::level_for_pct(level) + 1;
  if (led::bars(n, 0, 120, 255)) {
    g_ovr = true;
    g_ovr_until = now_ms() + 2000;
  }
}

void tick() {
  const long long now = now_ms();
  static long long last_cmd_poll = 0;
  if (now - last_cmd_poll >= 150) {
    last_cmd_poll = now;
    poll_commands();
  }
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_ovr) {
    if (now < g_ovr_until) return;
    g_ovr = false;
    g_anim_step = 0;
    g_anim_last = now;
    if (xz_volume::muted()) paint_muted();
    else paint_normal();
    return;
  }
  if (!effect_should_show_locked()) return;
  if (g_fx == Effect::Solid) return;
  if (g_anim_last != 0 && now - g_anim_last < 50) return;
  g_anim_last = now;
  ++g_anim_step;
  paint_effect_locked();
}

void refresh() {
  std::lock_guard<std::mutex> lk(g_mu);
  g_ovr = false;
  if (xz_volume::muted()) {
    paint_muted();
    xz_log::info("led: muted (red)");
    return;
  }
  paint_normal();
  xz_log::info("led: unmuted, restore mode=%d", static_cast<int>(g_mode));
}

Mode mode() { return g_mode; }

}  // namespace led_policy
