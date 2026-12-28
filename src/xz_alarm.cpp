#include "xz_alarm.h"

#include "audio_out.h"
#include "xz_log.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace xz_alarm {
namespace {

struct Alarm {
  int id = 1;
  bool enabled = true;
  int hh = 0, mm = 0;
  std::string repeat = "daily";  // once/daily/workdays/weekend/custom
  int mask = 0;                  // custom: bit0=Mon .. bit6=Sun
  std::string date;              // once: YYYY-MM-DD
  long long last_fire = -1;      // 已触发时刻 date*1440+minute，持久防重启重复响
  std::string label = "闹钟";
};

std::mutex g_mu;
std::vector<Alarm> g_alarms;
std::string g_path = "/data/xiaozhi/alarms.conf";
long long g_last_scan_ms = 0;
long long g_last_due_sec = 0;
int g_next_id = 1;

long long mono_ms() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

std::string clean_text(const std::string &s, size_t maxn) {
  std::string o;
  for (unsigned char c : s) {
    if (c == '|' || c == '\n' || c == '\r' || c < 0x20) continue;
    o.push_back(static_cast<char>(c));
    if (o.size() >= maxn) break;
  }
  return o;
}

bool save_locked() {
  std::string out = "# dingdong fusion alarms v1: id|enabled|HH|MM|repeat|mask|date|last_fire|label\n";
  for (const auto &a : g_alarms) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%d|%d|%02d|%02d|%s|%d|", a.id, a.enabled ? 1 : 0, a.hh, a.mm,
                  a.repeat.c_str(), a.mask);
    out += buf;
    out += a.date;
    out += "|" + std::to_string(a.last_fire) + "|" + a.label + "\n";
  }
  const std::string tmp = g_path + ".tmp";
  FILE *f = std::fopen(tmp.c_str(), "wb");
  if (!f) {
    xz_log::warn("alarm: 无法写 %s", tmp.c_str());
    return false;
  }
  bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
  if (ok) ok = std::fflush(f) == 0;
  if (ok) ok = ::fsync(fileno(f)) == 0;
  if (std::fclose(f) != 0) ok = false;
  if (!ok) {
    ::unlink(tmp.c_str());
    xz_log::warn("alarm: 写盘/fsync失败，保留旧文件");
    return false;
  }
  ::chmod(tmp.c_str(), 0600);
  if (::rename(tmp.c_str(), g_path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    xz_log::warn("alarm: rename失败，保留旧文件");
    return false;
  }
  const size_t slash = g_path.find_last_of('/');
  if (slash != std::string::npos && slash > 0) {
    const std::string dir = g_path.substr(0, slash);
    int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) { (void)::fsync(dfd); ::close(dfd); }
  }
  return true;
}

std::vector<std::string> split(const std::string &s) {
  std::vector<std::string> v;
  size_t p = 0;
  while (p <= s.size()) {
    size_t q = s.find('|', p);
    if (q == std::string::npos) q = s.size();
    v.push_back(s.substr(p, q - p));
    if (q == s.size()) break;
    p = q + 1;
  }
  return v;
}

void load_locked() {
  g_alarms.clear();
  g_next_id = 1;
  FILE *f = std::fopen(g_path.c_str(), "rb");
  if (!f) return;
  char line[512];
  while (std::fgets(line, sizeof(line), f)) {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    if (s.empty() || s[0] == '#') continue;
    auto v = split(s);
    if (v.size() < 9) continue;
    Alarm a;
    a.id = std::atoi(v[0].c_str());
    a.enabled = std::atoi(v[1].c_str()) != 0;
    a.hh = std::atoi(v[2].c_str());
    a.mm = std::atoi(v[3].c_str());
    a.repeat = v[4];
    a.mask = std::atoi(v[5].c_str());
    a.date = v[6];
    a.last_fire = std::atoll(v[7].c_str());
    a.label = clean_text(v[8], 48);
    if (a.id < 1 || a.hh < 0 || a.hh > 23 || a.mm < 0 || a.mm > 59) continue;
    if (a.repeat != "once" && a.repeat != "daily" && a.repeat != "workdays" &&
        a.repeat != "weekend" && a.repeat != "custom")
      a.repeat = "daily";
    g_next_id = std::max(g_next_id, a.id + 1);
    g_alarms.push_back(a);
  }
  std::fclose(f);
}

void fire_beeps() {
  // 3 组 880+1320Hz 双音短铃，16k/mono/S16 直接进入统一 Voice 队列（最终 44.1k 混音输出）。
  const int sr = 16000;
  std::vector<int16_t> pcm;
  for (int rep = 0; rep < 3; ++rep) {
    const int n = sr * 140 / 1000;
    for (int i = 0; i < n; ++i) {
      const double t = static_cast<double>(i) / sr;
      const double env = std::exp(-3.2 * t);
      const double v = 4200.0 * env *
                       (std::sin(2 * 3.141592653589793 * 880 * t) +
                        0.6 * std::sin(2 * 3.141592653589793 * 1320 * t));
      pcm.push_back(static_cast<int16_t>(std::max(-32767.0, std::min(32766.0, v))));
    }
    pcm.insert(pcm.end(), sr * 70 / 1000, 0);
  }
  audio_out::clear(audio_out::Src::Voice);
  audio_out::push_s16_mono_16k(audio_out::Src::Voice, pcm.data(), pcm.size());
}

void apply_line(const std::string &line) {
  auto v = split(line);
  if (v.empty()) return;
  if (v[0] == "add" && v.size() >= 5) {
    const std::string hm = v[1];
    int hh = 0, mm = 0;
    if (std::sscanf(hm.c_str(), "%d:%d", &hh, &mm) != 2 || hh < 0 || hh > 23 || mm < 0 ||
        mm > 59) {
      xz_log::warn("alarm: Web 添加时间非法: %s", hm.c_str());
      return;
    }
    Alarm a;
    a.id = g_next_id++;
    a.hh = hh;
    a.mm = mm;
    a.repeat = v[2];
    if (a.repeat != "once" && a.repeat != "daily" && a.repeat != "workdays" &&
        a.repeat != "weekend" && a.repeat != "custom")
      a.repeat = "daily";
    a.mask = std::atoi(v[3].c_str());
    a.date = v.size() > 5 ? v[4] : "";
    if (a.repeat == "once") {
      int y = 0, mo = 0, d = 0;
      char xtra = 0;
      struct tm want{};
      if (a.date.size() != 10 || std::sscanf(a.date.c_str(), "%4d-%2d-%2d%c", &y, &mo, &d, &xtra) != 3) {
        xz_log::warn("alarm: once 需要合法 YYYY-MM-DD，拒绝添加");
        return;
      }
      want.tm_year = y - 1900; want.tm_mon = mo - 1; want.tm_mday = d;
      want.tm_hour = hh; want.tm_min = mm; want.tm_isdst = -1;
      const time_t target = ::mktime(&want);
      if (target == static_cast<time_t>(-1) || want.tm_year != y - 1900 ||
          want.tm_mon != mo - 1 || want.tm_mday != d || want.tm_hour != hh ||
          want.tm_min != mm || target <= ::time(nullptr)) {
        xz_log::warn("alarm: once 日期无效或已过，拒绝添加 %s %02d:%02d", a.date.c_str(), hh, mm);
        return;
      }
    }
    a.label = clean_text(v.size() > 5 ? v[5] : v[4], 48);
    if (a.label.empty()) a.label = "闹钟";
    g_alarms.push_back(a);
    if (!save_locked()) {
      g_alarms.pop_back();
      xz_log::warn("alarm: 保存失败，拒绝添加（未改动现有计划）");
      return;
    }
    xz_log::info("alarm: 已添加 id=%d %02d:%02d repeat=%s date=%s label=%s", a.id, a.hh, a.mm,
                 a.repeat.c_str(), a.date.c_str(), a.label.c_str());
  } else if (v[0] == "delete" && v.size() >= 2) {
    const int id = std::atoi(v[1].c_str());
    const size_t before = g_alarms.size();
    const std::vector<Alarm> old = g_alarms;
    g_alarms.erase(std::remove_if(g_alarms.begin(), g_alarms.end(),
                                  [&](const Alarm &a) { return a.id == id; }),
                   g_alarms.end());
    if (before != g_alarms.size() && !save_locked()) {
      g_alarms = old;
      xz_log::warn("alarm: 保存失败，删除已回滚");
    }
  } else if (v[0] == "toggle" && v.size() >= 3) {
    const int id = std::atoi(v[1].c_str());
    for (auto &a : g_alarms) {
      if (a.id == id) {
        const bool old = a.enabled;
        a.enabled = std::atoi(v[2].c_str()) != 0;
        if (!save_locked()) {
          a.enabled = old;
          xz_log::warn("alarm: 保存失败，启用状态已回滚");
        }
        break;
      }
    }
  }
}

void scan_commands() {
  DIR *d = ::opendir("/tmp");
  if (!d) return;
  std::vector<std::string> names;
  while (dirent *e = ::readdir(d)) {
    if (std::strncmp(e->d_name, "xiaozhi-alarm.cmd.", 18) == 0) names.emplace_back(e->d_name);
  }
  ::closedir(d);
  std::sort(names.begin(), names.end());
  for (const auto &n : names) {
    const std::string path = "/tmp/" + n;
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) continue;
    char buf[768];
    size_t got = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[got] = 0;
    std::string line(buf);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    apply_line(line);
    ::unlink(path.c_str());
  }
}

std::string repeat_text(const Alarm &a) {
  if (a.repeat == "custom") return "custom-" + std::to_string(a.mask);
  if (a.repeat == "weekend") return "weekends";
  return a.repeat;
}

std::string json_escape(const std::string &s) {
  std::string o;
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') o.push_back('\\');
    if (c >= 0x20) o.push_back(static_cast<char>(c));
  }
  return o;
}

}  // namespace

void init(const std::string &path) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_path = path;
  load_locked();
  xz_log::info("alarm: 已加载 %zu 条本地闹钟（%s）", g_alarms.size(), g_path.c_str());
}

void tick() {
  const long long ms = mono_ms();
  if (ms - g_last_scan_ms >= 150) {
    g_last_scan_ms = ms;
    std::lock_guard<std::mutex> lk(g_mu);
    scan_commands();
  }
  const time_t now = ::time(nullptr);
  if (now == static_cast<time_t>(g_last_due_sec)) return;
  g_last_due_sec = now;
  struct tm tmv{};
  localtime_r(&now, &tmv);
  if (tmv.tm_sec > 1) return;  // 仅在整分头两秒评估；重启错过不补响，避免迟到惊吓
  char date[16];
  std::snprintf(date, sizeof(date), "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1,
                tmv.tm_mday);
  const int wd = (tmv.tm_wday + 6) % 7;  // 0=Mon..6=Sun
  const long long slot = static_cast<long long>(now / 60);
  std::lock_guard<std::mutex> lk(g_mu);
  bool changed = false;
  for (auto &a : g_alarms) {
    if (!a.enabled || a.hh != tmv.tm_hour || a.mm != tmv.tm_min || a.last_fire == slot) continue;
    bool match = false;
    if (a.repeat == "once") match = a.date == date;
    else if (a.repeat == "daily") match = true;
    else if (a.repeat == "workdays") match = wd < 5;
    else if (a.repeat == "weekend") match = wd >= 5;
    else if (a.repeat == "custom") match = (a.mask & (1 << wd)) != 0;
    if (!match) continue;
    a.last_fire = slot;
    if (a.repeat == "once") a.enabled = false;
    changed = true;
    xz_log::info("alarm: 响铃 id=%d %02d:%02d label=%s repeat=%s", a.id, a.hh, a.mm,
                 a.label.c_str(), a.repeat.c_str());
    fire_beeps();
  }
  if (changed && !save_locked()) xz_log::warn("alarm: 响铃状态写盘失败，将在内存中防止重复响铃");
}

void ring_test() {
  xz_log::info("alarm: 手动响铃测试（不写入计划、不改变闹钟启用状态）");
  fire_beeps();
}

std::string list_json() {
  std::lock_guard<std::mutex> lk(g_mu);
  std::string j = "[";
  for (size_t i = 0; i < g_alarms.size(); ++i) {
    const auto &a = g_alarms[i];
    if (i) j += ",";
    char tm[8];
    std::snprintf(tm, sizeof(tm), "%02d:%02d", a.hh, a.mm);
    j += "{\"id\":" + std::to_string(a.id) + ",\"enabled\":" + (a.enabled ? "true" : "false") +
         ",\"time\":\"" + tm + "\",\"repeat\":\"" + repeat_text(a) + "\",\"date\":\"" +
         json_escape(a.date) + "\",\"label\":\"" + json_escape(a.label) + "\"}";
  }
  return j + "]";
}

}  // namespace xz_alarm
