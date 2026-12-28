// main.cpp —— 叮咚 mini2 小智控制台（移植自 x1-webui 0.2.3，纯小智配套版）
//
// 数据流：
//   xiaozhi ──POST /api/report（1s）──▶ webui 内存缓存 ──GET /api/status──▶ 浏览器
//   浏览器 ──POST /api/config─────────▶ 直接改 /data/xiaozhi/xiaozhi.conf（保注释）
//   浏览器 ──POST /api/restart────────▶ /data/xiaozhi/xiaozhi-restart.sh
#include "conf_file.h"
#include "http_server.h"
#include "log.h"
#include "util.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <mutex>
#include <netdb.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#ifndef XW_VERSION
#define XW_VERSION "dev"
#endif

namespace {

using namespace xw;

struct Cfg {
  int port = 8080;
  std::string bind = "0.0.0.0";
  std::string www_dir = "/data/xiaozhi/webui/www";
  std::string xiaozhi_conf = "/data/xiaozhi/xiaozhi.conf";
  std::string xiaozhi_log = "/tmp/xiaozhi-stdout.log";
  std::string restart_script = "/data/xiaozhi/xiaozhi-restart.sh";
  std::string web_token;
  std::string log_file;
  std::string programs_file = "/data/xiaozhi/webui/programs.json";
  std::string pid_file = "/data/xiaozhi/webui/webui.pid";
  // 唤醒提示音目录：列出 *.wav 供下拉选择（不给用户手填路径）
  std::string prompts_dir = "/data/xiaozhi/prompts";
} g_cfg;

struct Report {
  std::mutex mu;
  std::string json;
  int64_t ts_ms = 0;
} g_report;

// 待下发给 xiaozhi 的实时命令（音量/静音）。
// xiaozhi 每秒 POST /api/report，我们在响应里带回去，它执行后清空。
// -1 = 没有命令。这样不用给 xiaozhi 开端口，也不用额外文件。
std::atomic<int> g_cmd_volume{-1};
std::atomic<int> g_cmd_mute{-1};
// 0=无，1=请求小智发起一轮，2=请求 ESPHome 发起一轮。由 xiaozhi 上报线程取走。
std::atomic<int> g_cmd_assistant{0};
std::atomic<int> g_cmd_calib{0};
std::atomic<uint32_t> g_alarm_seq{0};
std::atomic<uint32_t> g_vp_seq{0};
std::atomic<uint32_t> g_led_seq{0};

std::string g_www_real;  // www 目录的 realpath，静态文件防穿越用
int64_t g_start_ms = 0;

volatile sig_atomic_t g_quit = 0;
void on_signal(int) { g_quit = 1; }

std::string q(const std::string &s) { return "\"" + json_esc(s) + "\""; }
std::string err_json(const std::string &msg) { return "{\"ok\":false,\"error\":" + q(msg) + "}"; }

void load_cfg(const std::string &path) {
  ConfFile f;
  std::string err;
  if (!f.load(path, &err)) {
    log_warn("webui: %s，全部用默认值", err.c_str());
    return;
  }
  std::string v;
  if (f.get("port", &v)) {
    long n = 0;
    if (parse_long(v, &n) && n > 0 && n <= 65535) g_cfg.port = static_cast<int>(n);
  }
  if (f.get("bind", &v) && !v.empty()) g_cfg.bind = v;
  if (f.get("www_dir", &v) && !v.empty()) g_cfg.www_dir = v;
  if (f.get("xiaozhi_conf", &v) && !v.empty()) g_cfg.xiaozhi_conf = v;
  if (f.get("xiaozhi_log", &v) && !v.empty()) g_cfg.xiaozhi_log = v;
  if (f.get("restart_script", &v) && !v.empty()) g_cfg.restart_script = v;
  if (f.get("web_token", &v)) g_cfg.web_token = v;
  if (f.get("log_file", &v)) g_cfg.log_file = v;
  if (f.get("programs_file", &v) && !v.empty()) g_cfg.programs_file = v;
  if (f.get("pid_file", &v) && !v.empty()) g_cfg.pid_file = v;
  if (f.get("prompts_dir", &v) && !v.empty()) g_cfg.prompts_dir = v;
}

// 空或全空白 token 不能降级为免认证：管理 API 必须在未配置有效 token 时拒绝请求。
bool auth_ok(const Request &req) {
  if (trim(g_cfg.web_token).empty()) return false;
  return req.param("token") == g_cfg.web_token;
}

void allow_port(int port) {
  char cmd[320];
  std::snprintf(cmd, sizeof(cmd),
                "iptables -C INPUT -p tcp --dport %d -j ACCEPT >/dev/null 2>&1 || "
                "iptables -I INPUT -p tcp --dport %d -j ACCEPT >/dev/null 2>&1",
                port, port);
  if (std::system(cmd) != 0) {
    log_warn("webui: iptables 放行 %d 失败，页面可能只能设备本机访问", port);
  }
}

// ---------------- API ----------------

void api_health(const Request &, Response &r) {
  char buf[192];
  std::snprintf(buf, sizeof(buf), "{\"ok\":true,\"version\":\"%s\",\"pid\":%d,\"uptime_s\":%lld}",
                XW_VERSION, static_cast<int>(::getpid()),
                static_cast<long long>((now_ms() - g_start_ms) / 1000));
  r.json(buf);
}

void api_status(const Request &, Response &r) {
  std::string raw;
  int64_t age = -1;
  {
    std::lock_guard<std::mutex> lk(g_report.mu);
    raw = g_report.json;
    if (g_report.ts_ms > 0) age = now_ms() - g_report.ts_ms;
  }
  const bool alive = (age >= 0 && age < 3000);
  std::string out = "{\"alive\":";
  out += alive ? "true" : "false";
  out += ",\"age_ms\":" + std::to_string(age);
  out += ",\"device\":";
  out += raw.empty() ? std::string("null") : raw;
  out += "}";
  r.json(out);
}

// xiaozhi 每 1s 推一次；这里只校验是 JSON 对象，不解析字段（保持无 JSON 库）。
// 不校验 token：xiaozhi 不知道 token，且它只在本机 loopback 上调用。
void api_report(const Request &req, Response &r) {
  const std::string b = trim(req.body);
  if (b.size() < 2 || b.front() != '{' || b.back() != '}') {
    r.json(err_json("body 必须是 JSON 对象"), 400);
    return;
  }
  if (b.size() > 8192) {
    r.json(err_json("body 过大"), 413);
    return;
  }
  {
    std::lock_guard<std::mutex> lk(g_report.mu);
    g_report.json = b;
    g_report.ts_ms = now_ms();
  }

  // 顺带回传实时命令（音量/静音），取走即清空，只发一次
  std::string cmd;
  const int v = g_cmd_volume.exchange(-1);
  const int m = g_cmd_mute.exchange(-1);
  const int a = g_cmd_assistant.exchange(0);
  const int calib = g_cmd_calib.exchange(0);
  if (v >= 0) cmd += "\"volume\":" + std::to_string(v);
  if (m >= 0) {
    if (!cmd.empty()) cmd += ",";
    cmd += "\"mute\":" + std::to_string(m);
  }
  if (a == 1 || a == 2) {
    if (!cmd.empty()) cmd += ",";
    cmd += std::string("\"assistant\":\"") + (a == 1 ? "xiaozhi" : "esphome") + "\"";
  }
  if (calib == 1) {
    if (!cmd.empty()) cmd += ",";
    cmd += "\"calibrate\":1";
  }
  if (cmd.empty()) {
    r.json("{\"ok\":true}");
  } else {
    r.json("{\"ok\":true,\"cmd\":{" + cmd + "}}");
  }
}

// 实时音量/静音：只改运行中的状态，不写 conf（持久化走 /api/config）
void api_volume(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  bool any = false;
  if (req.has_param("volume")) {
    const int v = std::atoi(trim(req.param("volume")).c_str());
    if (v < 0 || v > 100) {
      r.json(err_json("volume 必须在 0~100"), 400);
      return;
    }
    g_cmd_volume.store(v);
    any = true;
  }
  if (req.has_param("mute")) {
    const int m = std::atoi(trim(req.param("mute")).c_str());
    g_cmd_mute.store(m != 0 ? 1 : 0);
    any = true;
  }
  if (!any) {
    r.json(err_json("需要 volume 或 mute 参数"), 400);
    return;
  }
  r.json("{\"ok\":true}");
}

// 融合后端控制：请求指定助手发起一轮；实际状态切换在 xiaozhi run 线程仲裁。
void api_assistant(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  const std::string who = trim(req.param("backend"));
  if (who != "xiaozhi" && who != "esphome") {
    r.json(err_json("backend 只支持 xiaozhi 或 esphome"), 400);
    return;
  }
  {
    std::lock_guard<std::mutex> lk(g_report.mu);
    if (g_report.ts_ms == 0 || now_ms() - g_report.ts_ms > 3000) {
      r.json(err_json("小智尚未上报，后端离线"), 503);
      return;
    }
  }
  g_cmd_assistant.store(who == "xiaozhi" ? 1 : 2);
  log_info("webui: 请求 %s 后端发起一轮", who.c_str());
  r.json(std::string("{\"ok\":true,\"backend\":\"") + who + "\"}");
}

// 本地闹钟管理：WebUI 与核心同机，命令以独立临时文件交给 run 线程串行落盘/生效。
static std::string alarm_clean(std::string s) {
  std::string o;
  for (unsigned char c : s) {
    if (c == '|' || c == '\n' || c == '\r' || c < 0x20) continue;
    o.push_back(static_cast<char>(c));
    if (o.size() >= 48) break;
  }
  return o;
}

// AirPlay2 统一 audio_bus 模式：WebUI 只投递 FIFO 接收栈 start/stop，宿主保持在线。
void api_airplay(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  if (req.method == "GET") {
    const bool active = ::access("/tmp/xz-airplay-active", F_OK) == 0;
    const bool autostart = ::access("/data/xiaozhi/airplay/autostart", F_OK) == 0;
    r.json(std::string("{\"ok\":true,\"active\":") + (active ? "true" : "false") +
           ",\"mode\":\"" + (active ? "airplay_unified" : "host") +
           "\",\"autostart\":" + (autostart ? "true" : "false") + "}");
    return;
  }
  const std::string action = trim(req.param("action"));
  if (action == "autostart") {
    const bool on = trim(req.param("enabled")) == "1";
    const char *path = "/data/xiaozhi/airplay/autostart";
    const bool ok = on ? write_file_atomic(path, "enabled\n", 0644) : (::unlink(path) == 0 || errno == ENOENT);
    if (!ok) {
      r.json(err_json("无法更新 AirPlay 开机自启设置"), 500);
      return;
    }
    log_info("webui: airplay autostart=%d", on ? 1 : 0);
    r.json(std::string("{\"ok\":true,\"autostart\":") + (on ? "true" : "false") + "}");
    return;
  }
  if (action != "start" && action != "stop") {
    r.json(err_json("action 必须 start/stop/autostart"), 400);
    return;
  }
  if (::access("/data/xiaozhi/airplay_mode.sh", X_OK) != 0) {
    r.json(err_json("设备未安装 AirPlay supervisor"), 503);
    return;
  }
  const pid_t pid = ::fork();
  if (pid == 0) {
    ::setsid();
    const int fd = ::open("/tmp/xiaozhi-airplay-api.log", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
      ::dup2(fd, STDOUT_FILENO);
      ::dup2(fd, STDERR_FILENO);
      if (fd > STDERR_FILENO) ::close(fd);
    }
    ::execl("/bin/sh", "sh", "/data/xiaozhi/airplay_mode.sh", action.c_str(),
            static_cast<char *>(nullptr));
    ::_exit(127);
  }
  if (pid < 0) {
    r.json(err_json("无法派发 AirPlay 模式切换"), 500);
    return;
  }
  log_info("webui: airplay_mode %s 已派发 pid=%d", action.c_str(), static_cast<int>(pid));
  r.json(action == "start"
             ? "{\"ok\":true,\"queued\":true,\"action\":\"start\",\"eta_s\":14}"
             : "{\"ok\":true,\"queued\":true,\"action\":\"stop\",\"eta_s\":1}");
}

// 临时 HA REST 转发（电台快捷入口）：令牌只在本次请求内存中使用，不写日志/配置。
// 仅支持局域网明文 http://host[:port]，不充当通用代理；限制路径由调用方固定。
bool ha_plain_post(const std::string &base, const std::string &token, const std::string &path,
                   const std::string &body, int *http_status) {
  *http_status = 0;
  if (base.rfind("http://", 0) != 0 || base.size() > 180) return false;
  const size_t hp = 7;
  const size_t slash = base.find('/', hp);
  const std::string authority = base.substr(hp, slash == std::string::npos ? std::string::npos : slash - hp);
  if (authority.empty() || authority.find('@') != std::string::npos) return false;
  std::string host = authority, port = "8123";
  const size_t colon = authority.rfind(':');
  if (colon != std::string::npos) {
    host = authority.substr(0, colon);
    port = authority.substr(colon + 1);
  }
  if (host.empty() || port.empty()) return false;
  for (char c : host + port)
    if (!(isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == ':')) return false;
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo *res = nullptr;
  if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) return false;
  int fd = -1;
  for (addrinfo *ai = res; ai; ai = ai->ai_next) {
    fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
    if (fd < 0) continue;
    timeval tv{};
    tv.tv_sec = 5;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
    ::close(fd);
    fd = -1;
  }
  ::freeaddrinfo(res);
  if (fd < 0) return false;
  const std::string req = "POST " + path + " HTTP/1.1\r\nHost: " + authority +
                          "\r\nAuthorization: Bearer " + token +
                          "\r\nContent-Type: application/json\r\nAccept: application/json\r\nContent-Length: " +
                          std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  size_t sent = 0;
  while (sent < req.size()) {
    const ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, 0);
    if (n > 0) { sent += static_cast<size_t>(n); continue; }
    if (n < 0 && errno == EINTR) continue;
    ::close(fd);
    return false;
  }
  std::string resp;
  char buf[2048];
  while (resp.size() < 65536) {
    const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
    if (n > 0) { resp.append(buf, static_cast<size_t>(n)); continue; }
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  ::close(fd);
  const size_t eol = resp.find('\n');
  const std::string first = resp.substr(0, eol);
  int code = 0;
  if (std::sscanf(first.c_str(), "HTTP/%*d.%*d %d", &code) != 1) return false;
  *http_status = code;
  return true;
}

void api_radio(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  const std::string action = trim(req.param("action"));
  const std::string ha_url = trim(req.param("ha_url"));
  const std::string ha_token = req.param("ha_token");
  const std::string entity = trim(req.param("entity_id"));
  if (action != "play" && action != "stop") {
    r.json(err_json("action 必须 play/stop"), 400);
    return;
  }
  if (ha_token.size() < 16 || ha_token.size() > 4096)
    { r.json(err_json("请填写有效的 HA 长期访问令牌（仅本次请求使用）"), 400); return; }
  for (unsigned char c : ha_token)
    if (c <= 0x20 || c >= 0x7f) { r.json(err_json("HA 令牌包含非法字符"), 400); return; }
  if (entity.size() > 96 || entity.rfind("media_player.", 0) != 0)
    { r.json(err_json("HA 媒体实体名非法"), 400); return; }
  for (unsigned char c : entity)
    if (!(std::islower(c) || std::isdigit(c) || c == '_' || c == '.'))
      { r.json(err_json("HA 媒体实体名非法"), 400); return; }
  std::string path, body;
  if (action == "play") {
    const std::string url = trim(req.param("url"));
    if (url.size() < 9 || url.size() > 1024 || (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0))
      { r.json(err_json("电台地址必须是 http(s) URL"), 400); return; }
    for (unsigned char c : url)
      if (c <= 0x20 || c >= 0x7f) { r.json(err_json("电台地址包含非法字符"), 400); return; }
    path = "/api/services/media_player/play_media";
    body = "{\"entity_id\":\"" + entity + "\",\"media_content_id\":\"" + json_esc(url) +
           "\",\"media_content_type\":\"music\"}";
  } else {
    path = "/api/services/media_player/media_stop";
    body = "{\"entity_id\":\"" + entity + "\"}";
  }
  int status = 0;
  const bool reached = ha_plain_post(ha_url, ha_token, path, body, &status);
  if (!reached) { r.json(err_json("无法连接 HA（仅支持局域网 http://host:port）"), 502); return; }
  if (status < 200 || status >= 300) {
    r.json(err_json("HA 返回 HTTP " + std::to_string(status)), 502);
    return;
  }
  log_info("webui: HA电台代理 %s -> HTTP %d（令牌未落盘）", action.c_str(), status);
  r.json("{\"ok\":true,\"action\":\"" + action + "\",\"ha_status\":" + std::to_string(status) + "}");
}

void api_alarms(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  const std::string action = trim(req.param("action"));
  std::string line;
  if (action == "add") {
    const std::string tm = trim(req.param("time"));
    int hh = -1, mm = -1;
    char extra = 0;
    if (tm.size() != 5 || std::sscanf(tm.c_str(), "%2d:%2d%c", &hh, &mm, &extra) != 2 ||
        hh < 0 || hh > 23 || mm < 0 || mm > 59) {
      r.json(err_json("时间必须是 HH:MM"), 400);
      return;
    }
    std::string rp = trim(req.param("repeat"));
    if (!(rp == "once" || rp == "daily" || rp == "workdays" || rp == "weekends" ||
          rp == "custom")) {
      r.json(err_json("repeat 非法"), 400);
      return;
    }
    if (rp == "weekends") rp = "weekend";
    const std::string date = trim(req.param("date"));
    if (rp == "once") {
      int y = 0, mo = 0, d = 0;
      char xtra = 0;
      if (date.size() != 10 || std::sscanf(date.c_str(), "%4d-%2d-%2d%c", &y, &mo, &d, &xtra) != 3 ||
          y < 2020 || y > 2999 || mo < 1 || mo > 12 || d < 1 || d > 31) {
        r.json(err_json("单次闹钟需要合法 date=YYYY-MM-DD"), 400);
        return;
      }
      struct tm want{};
      want.tm_year = y - 1900;
      want.tm_mon = mo - 1;
      want.tm_mday = d;
      want.tm_hour = hh;
      want.tm_min = mm;
      want.tm_isdst = -1;
      const std::time_t target = ::mktime(&want);
      const bool calendar_ok = target != static_cast<std::time_t>(-1) &&
                               want.tm_year == y - 1900 && want.tm_mon == mo - 1 &&
                               want.tm_mday == d && want.tm_hour == hh && want.tm_min == mm;
      if (!calendar_ok) {
        r.json(err_json("单次闹钟日期不存在，请检查年月日"), 400);
        return;
      }
      if (target <= ::time(nullptr)) {
        r.json(err_json("单次闹钟的日期和时间已过，请选择未来时间（页面会自动顺延到明天）"), 400);
        return;
      }
    }
    const std::string mask = trim(req.param("weekdays"));
    const std::string maskv = mask.empty() ? "0" : mask;
    if (maskv.find_first_not_of("0123456789") != std::string::npos) {
      r.json(err_json("weekdays 必须是位掩码"), 400);
      return;
    }
    std::string label = alarm_clean(req.param("label"));
    if (label.empty()) label = "闹钟";
    char tmok[8];
    std::snprintf(tmok, sizeof(tmok), "%02d:%02d", hh, mm);
    line = std::string("add|") + tmok + "|" + rp + "|" + maskv + "|" + alarm_clean(date) + "|" +
           label + "\n";
  } else if (action == "delete" || action == "toggle") {
    const std::string id = trim(req.param("id"));
    if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos) {
      r.json(err_json("id 非法"), 400);
      return;
    }
    if (action == "delete") line = "delete|" + id + "\n";
    else line = std::string("toggle|") + id + "|" +
                (trim(req.param("enabled")) == "1" ? "1" : "0") + "\n";
  } else {
    r.json(err_json("action 必须 add/delete/toggle"), 400);
    return;
  }
  char path[128];
  std::snprintf(path, sizeof(path), "/tmp/xiaozhi-alarm.cmd.%d.%u", static_cast<int>(::getpid()),
                ++g_alarm_seq);
  if (!write_file_atomic(path, line, 0600)) {
    r.json(err_json("无法写入设备 /tmp 命令队列"), 500);
    return;
  }
  log_info("webui: alarm 命令已排队 %s", action.c_str());
  r.json("{\"ok\":true,\"queued\":true}");
}

// 声纹命名录入与成员管理只属于 Web 控制台；HA 仅只读展示状态/识别结果。
void api_voiceprint(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  const std::string action = trim(req.param("action"));
  std::string line;
  if (action == "enroll") {
    const std::string name = alarm_clean(req.param("name"));
    if (name.empty()) {
      r.json(err_json("请填写成员姓名/称呼，不能为空"), 400);
      return;
    }
    line = "enroll|" + name + "\n";
  } else if (action == "rename") {
    const std::string oldn = alarm_clean(req.param("old"));
    const std::string newn = alarm_clean(req.param("name"));
    if (oldn.empty() || newn.empty()) {
      r.json(err_json("原名称与新名称不能为空"), 400);
      return;
    }
    line = "rename|" + oldn + "|" + newn + "\n";
  } else if (action == "delete") {
    const std::string name = alarm_clean(req.param("name"));
    if (name.empty()) {
      r.json(err_json("成员名称不能为空"), 400);
      return;
    }
    line = "delete|" + name + "\n";
  } else if (action == "test") {
    line = "test\n";
  } else if (action == "clear") {
    line = "clear\n";
  } else {
    r.json(err_json("action 必须 enroll/test/rename/delete/clear"), 400);
    return;
  }
  char path[128];
  std::snprintf(path, sizeof(path), "/tmp/xiaozhi-vp.cmd.%d.%u", static_cast<int>(::getpid()),
                ++g_vp_seq);
  if (!write_file_atomic(path, line, 0600)) {
    r.json(err_json("无法写入设备 /tmp 命令队列"), 500);
    return;
  }
  log_info("webui: voiceprint 命令已排队 %s", action.c_str());
  r.json("{\"ok\":true,\"queued\":true}");
}

// 声学校准由核心在Idle/未静音/无播放时执行；Web只排一次请求，不在HTTP线程碰音频。
// 状态与结果从设备上报的 device.calib 读取。
void api_calibrate(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  const std::string action = trim(req.param("action"));
  if (!action.empty() && action != "start") {
    r.json(err_json("action 仅支持 start"), 400);
    return;
  }
  g_cmd_calib.store(1);
  log_info("webui: 声学校准请求已排队");
  r.json("{\"ok\":true,\"queued\":true}");
}

// 待机灯效：WebUI 只投递小命令文件，核心 led_policy 消费并持久化 /data/xiaozhi/led.conf。
void api_led(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  if (req.method == "GET") {
    std::string raw;
    {
      std::lock_guard<std::mutex> lk(g_report.mu);
      raw = g_report.json;
    }
    const size_t p = raw.find("\"led\":");
    if (p != std::string::npos) {
      const size_t b = raw.find('{', p + 6);
      const size_t e = b == std::string::npos ? std::string::npos : raw.find('}', b);
      if (b != std::string::npos && e != std::string::npos && e - b < 256) {
        r.json("{\"ok\":true," + raw.substr(b + 1, e - b - 1) + "}");
        return;
      }
    }
    r.json("{\"ok\":true,\"effect\":\"auto\",\"r\":0,\"g\":0,\"b\":0,\"brightness\":80,\"visible\":false}");
    return;
  }
  const std::string effect = trim(req.param("effect"));
  if (effect != "auto" && effect != "solid" && effect != "breathe" && effect != "spin" &&
      effect != "rainbow") {
    r.json(err_json("effect 必须 auto/solid/breathe/spin/rainbow"), 400);
    return;
  }
  auto range_param = [&](const char *name, int lo, int hi, int def, int *out) -> bool {
    const std::string s = trim(req.param(name));
    if (s.empty()) {
      *out = def;
      return true;
    }
    char *end = nullptr;
    errno = 0;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != 0 || v < lo || v > hi) return false;
    *out = static_cast<int>(v);
    return true;
  };
  int rr = 0, gg = 0, bb = 0, br = 80;
  if (!range_param("r", 0, 255, 0, &rr) || !range_param("g", 0, 255, 0, &gg) ||
      !range_param("b", 0, 255, 0, &bb) || !range_param("brightness", 0, 100, 80, &br)) {
    r.json(err_json("RGB 必须 0..255，brightness 必须 0..100"), 400);
    return;
  }
  char line[128];
  const int n = std::snprintf(line, sizeof(line), "set|%s|%d|%d|%d|%d\n", effect.c_str(), rr,
                              gg, bb, br);
  if (n <= 0 || n >= static_cast<int>(sizeof(line))) {
    r.json(err_json("灯效命令过长"), 400);
    return;
  }
  char path[128];
  std::snprintf(path, sizeof(path), "/tmp/xiaozhi-led.cmd.%d.%u", static_cast<int>(::getpid()),
                ++g_led_seq);
  if (!write_file_atomic(path, std::string(line, static_cast<size_t>(n)), 0600)) {
    r.json(err_json("无法写入设备 /tmp 灯效命令队列"), 500);
    return;
  }
  log_info("webui: led effect=%s rgb=%d,%d,%d brightness=%d queued", effect.c_str(), rr, gg, bb, br);
  r.json("{\"ok\":true,\"queued\":true}");
}

void api_config_get(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  ConfFile f;
  std::string err;
  if (!f.load(g_cfg.xiaozhi_conf, &err)) {
    r.json(err_json(err), 500);
    return;
  }

  std::string out = "{\"ok\":true,\"path\":" + q(g_cfg.xiaozhi_conf) + ",\"fields\":[";
  bool first = true;
  for (const auto &fd : schema()) {
    // 文件里没有的键也要展示（空值 + present:false），否则页面上无法新增它
    std::string v;
    const bool present = f.get(fd.key, &v);
    const bool sec = fd.secret || secret_key(fd.key);
    if (!first) out += ",";
    first = false;
    out += "{\"key\":" + q(fd.key);
    out += ",\"group\":" + q(fd.group);
    out += ",\"value\":" + q(present && sec ? mask_value(v) : v);
    out += ",\"present\":";
    out += present ? "true" : "false";
    out += ",\"secret\":";
    out += sec ? "true" : "false";
    const char *t = "str";
    if (fd.type == F_INT) t = "int";
    else if (fd.type == F_FLOAT) t = "float";
    else if (fd.type == F_BOOL) t = "bool";
    else if (fd.type == F_ENUM) t = "enum";
    out += ",\"type\":";
    out += q(t);
    if (fd.type == F_INT || fd.type == F_FLOAT) {
      char b[64];
      std::snprintf(b, sizeof(b), ",\"min\":%g,\"max\":%g", fd.min_v, fd.max_v);
      out += b;
    }
    if (fd.type == F_ENUM && fd.enums != nullptr) out += ",\"enums\":" + q(fd.enums);
    out += "}";
  }
  out += "]}";
  r.json(out);
}

void api_config_post(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  ConfFile f;
  std::string err;
  if (!f.load(g_cfg.xiaozhi_conf, &err)) {
    r.json(err_json(err), 500);
    return;
  }

  std::string changed;
  bool any = false;
  for (const auto &fd : schema()) {
    if (!req.has_param(fd.key)) continue;
    const std::string v = trim(req.param(fd.key));
    const bool sec = fd.secret || secret_key(fd.key);
    // 打码值原样回传 = 用户没动这一项，跳过
    if (sec && v.size() >= 4 && v.compare(v.size() - 4, 4, "****") == 0) continue;

    std::string cur;
    const bool present = f.get(fd.key, &cur);
    // 文件里没有这一项、页面又留空 → 不新增（否则空值会被整型/枚举校验打回 400）
    if (v.empty() && !present) continue;
    if (present && trim(cur) == v) continue;  // 值没变

    std::string verr;
    if (!validate(fd, v, &verr)) {
      r.json("{\"ok\":false,\"error\":" + q(std::string(fd.key) + ": " + verr) + "}", 400);
      return;
    }

    f.set(fd.key, v);
    if (any) changed += ",";
    changed += q(fd.key);
    any = true;
  }

  if (!any) {
    r.json("{\"ok\":true,\"changed\":[],\"need_restart\":false}");
    return;
  }

  // ★ 跨字段校验：custom 模式必须有 ws_url。
  //   validate() 是单字段校验（只看类型/范围），管不到字段之间的依赖。
  //   少了这一段会出现：页面把 server_mode 改成 custom、ws_url 留空 →
  //   保存成功并提示重启 → xiaozhi 重启后 Fatal「custom 模式缺少 ws_url」，
  //   语音助手直接起不来，而且页面上看不出任何异常（用户以为是"保存好了"）。
  //   这里 f.set() 已把本次改动的值写进内存条目，所以 f.get() 拿到的是合并后的最终值。
  //   跨字段校验按核心规则解码：剥行内空白后的#注释、去匹配引号/首尾空白。
  //   否则合法的手写 ws_url="ws://..." 会在保存无关字段时被误拒绝。
  auto effective = [&](const char *key, const char *defval) {
    std::string v;
    if (!f.get(key, &v)) return std::string(defval);
    for (size_t i = 0; i < v.size(); ++i) {
      if (v[i] == '#' && i > 0 &&
          std::isspace(static_cast<unsigned char>(v[i - 1]))) {
        v.resize(i);
        break;
      }
    }
    v = trim(v);
    if (v.size() >= 2 && ((v.front() == '"' && v.back() == '"') ||
                          (v.front() == '\'' && v.back() == '\''))) {
      v = trim(v.substr(1, v.size() - 2));
    }
    return v;
  };
  {
    std::string sm = effective("server_mode", "official");
    std::string wu = effective("ws_url", "");
    if (trim(sm) == "custom" && trim(wu).empty()) {
      r.json(err_json("custom 模式必须填写服务器地址 ws_url"), 400);
      return;
    }
    if (trim(sm) == "custom") {
      std::string low;
      for (unsigned char c : trim(wu)) low.push_back(static_cast<char>(std::tolower(c)));
      const bool ws = low.rfind("ws://", 0) == 0 || low.rfind("wss://", 0) == 0;
      const size_t hp = low.find("://");
      const size_t end = low.find_first_of("/?#", hp == std::string::npos ? 0 : hp + 3);
      const std::string hostport = hp == std::string::npos ? "" :
          low.substr(hp + 3, end == std::string::npos ? std::string::npos : end - hp - 3);
      bool bad = hostport.empty();
      for (unsigned char c : hostport) if (c <= 0x20 || c == 0x7f) bad = true;
      if (!ws || bad) {
        r.json(err_json("custom 模式的 ws_url 必须是合法的 ws:// 或 wss:// 地址"), 400);
        return;
      }
    }
  }
  // 双助手各自独立唤醒词：相同词会造成路由歧义（核心优先ESPHome），必须在保存前拒绝。
  {
    std::string xw = effective("xiaozhi_wake_word", "小智小智");
    std::string ew = effective("esphome_wake_word", "天猫精灵");
    if (trim(xw) == trim(ew)) {
      r.json(err_json("小智与ESPHome/HA的唤醒词必须分别设置且不能相同"), 400);
      return;
    }
  }
  {
    std::string bs = effective("bt_speaker", "1");
    std::string bp = effective("bt_proxy", "0");
    std::string esp = effective("esphome", "1");
    if (trim(bs) == "1" && trim(bp) == "1") {
      r.json(err_json("蓝牙音箱(A2DP SINK)与蓝牙广播代理不能同时开启，请先关闭其中一个"), 400);
      return;
    }
    if (trim(bp) == "1" && trim(esp) != "1") {
      r.json(err_json("蓝牙广播代理需要同时开启 ESPHome API"), 400);
      return;
    }
  }

  if (!f.save(&err)) {
    r.json(err_json(err), 500);
    return;
  }
  log_info("webui: 配置已改 [%s]", changed.c_str());
  r.json("{\"ok\":true,\"changed\":[" + changed + "],\"need_restart\":true}");
}

void api_restart(const Request &req, Response &r) {
  if (!auth_ok(req)) {
    r.json(err_json("token 无效"), 403);
    return;
  }
  if (::access(g_cfg.restart_script.c_str(), X_OK) != 0) {
    r.json(err_json("重启脚本不存在或不可执行: " + g_cfg.restart_script), 500);
    return;
  }
  log_info("webui: 请求重启 xiaozhi");

  // 用 popen 而不是 system：重启脚本的输出要能回给页面
  const std::string cmd = g_cfg.restart_script + " 2>&1";
  std::string out;
  int rc = -1;
  FILE *p = ::popen(cmd.c_str(), "r");
  if (p != nullptr) {
    char buf[512];
    size_t n = 0;
    // 一直读到 EOF，超长的部分丢弃 —— 半路停止读取会让子进程阻塞在管道上
    while ((n = std::fread(buf, 1, sizeof(buf), p)) > 0) {
      if (out.size() < 2048) out.append(buf, n);
    }
    const int st = ::pclose(p);
    rc = (st == -1) ? -1 : WEXITSTATUS(st);
  }

  const std::string tail = tail_lines(g_cfg.xiaozhi_log, 20, 8192);
  log_info("webui: 重启脚本返回 rc=%d", rc);
  r.json("{\"ok\":" + std::string(rc == 0 ? "true" : "false") +
         ",\"rc\":" + std::to_string(rc) + ",\"out\":" + q(out) + ",\"tail\":" + q(tail) + "}");
}

// 唤醒提示音候选：扫描 prompts_dir 下的 *.wav，返回文件名（不含目录）。
// 只给文件名，前端拼成完整路径 —— 用户不需要、也不应该手填绝对路径。
void api_wavs(const Request &, Response &r) {
  std::string out = "{\"ok\":true,\"dir\":";
  out += q(g_cfg.prompts_dir);
  out += ",\"files\":[";
  DIR *d = ::opendir(g_cfg.prompts_dir.c_str());
  bool first = true;
  if (d != nullptr) {
    struct dirent *e;
    while ((e = ::readdir(d)) != nullptr) {
      const std::string n = e->d_name;
      if (n.size() < 5) continue;
      if (n.compare(n.size() - 4, 4, ".wav") != 0) continue;
      if (!first) out += ",";
      first = false;
      out += q(n);
    }
    ::closedir(d);
  }
  out += "]}";
  r.json(out);
}

void api_programs(const Request &, Response &r) {
  std::string data;
  if (read_file(g_cfg.programs_file, &data, 64 * 1024)) {
    const std::string t = trim(data);
    if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
      r.json("{\"ok\":true,\"programs\":" + t + "}");
      return;
    }
    log_warn("webui: %s 不是 JSON 数组，用内置清单", g_cfg.programs_file.c_str());
  }
  r.json("{\"ok\":true,\"programs\":[{\"id\":\"xiaozhi\",\"label\":\"小智\","
         "\"conf\":\"/data/xiaozhi/xiaozhi.conf\",\"actions\":[\"restart\"]}]}");
}

// ---------------- 静态文件 ----------------

bool path_safe(const std::string &p) {
  if (p.empty() || p[0] != '/') return false;
  if (p.find("..") != std::string::npos) return false;
  if (p.find('\\') != std::string::npos) return false;
  return true;
}

void serve_static(const Request &req, Response &r) {
  if (req.method != "GET") {
    r.text("method not allowed\n", 405);
    return;
  }
  if (g_www_real.empty()) {
    r.text("www 目录不存在\n", 500);
    return;
  }
  std::string rel = req.path;
  if (rel == "/") rel = "/index.html";
  if (!path_safe(rel)) {
    r.text("forbidden\n", 403);
    return;
  }

  const std::string full = g_cfg.www_dir + rel;
  char rp[PATH_MAX];
  if (::realpath(full.c_str(), rp) == nullptr) {
    r.text("not found\n", 404);
    return;
  }
  // 必须真的在 www 目录之内：前缀相同但下一个字符不是 '/' 的（如 www2）不算
  const std::string real(rp);
  const bool inside =
      (real == g_www_real) ||
      (real.size() > g_www_real.size() && real.compare(0, g_www_real.size(), g_www_real) == 0 &&
       real[g_www_real.size()] == '/');
  if (!inside) {
    r.text("forbidden\n", 403);
    return;
  }

  std::string data;
  if (!read_file(real, &data, 2u << 20)) {
    r.text("read error\n", 500);
    return;
  }
  r.status = 200;
  r.ctype = mime_type(real);
  r.body = data;
}

}  // namespace

int main(int argc, char **argv) {
  std::string conf_path = "/data/xiaozhi/webui/webui.conf";
  int opt_port = -1;
  std::string opt_www;

  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--conf") == 0 && i + 1 < argc) {
      conf_path = argv[++i];
    } else if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
      opt_port = std::atoi(argv[++i]);
    } else if (std::strcmp(argv[i], "--www") == 0 && i + 1 < argc) {
      opt_www = argv[++i];
    } else if (std::strcmp(argv[i], "--help") == 0) {
    std::printf("用法: %s [--conf 路径] [--port 端口] [--www 静态目录]\n", argv[0]);
      return 0;
    }
  }

  load_cfg(conf_path);
  if (opt_port > 0) g_cfg.port = opt_port;
  if (!opt_www.empty()) g_cfg.www_dir = opt_www;

  log_init(g_cfg.log_file);
  g_start_ms = now_ms();

  char root[PATH_MAX];
  if (::realpath(g_cfg.www_dir.c_str(), root) != nullptr) {
    g_www_real = root;
  } else {
    log_warn("webui: 静态目录不存在: %s", g_cfg.www_dir.c_str());
  }

  log_info("webui: version=%s conf=%s www=%s", XW_VERSION, conf_path.c_str(), g_cfg.www_dir.c_str());

  {
    char pid[32];
    std::snprintf(pid, sizeof(pid), "%d\n", static_cast<int>(::getpid()));
    if (!write_file_atomic(g_cfg.pid_file, pid, 0644)) {
      log_warn("webui: 写 pid 文件失败: %s", g_cfg.pid_file.c_str());
    }
  }

  struct sigaction sa {};
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  ::sigaction(SIGINT, &sa, nullptr);
  ::sigaction(SIGTERM, &sa, nullptr);
  ::signal(SIGPIPE, SIG_IGN);

  Server srv;
  if (!srv.start(g_cfg.bind, g_cfg.port)) {
    log_error("webui: 启动失败（端口 %d 是否被占用？）", g_cfg.port);
    return 1;
  }
  allow_port(g_cfg.port);

  srv.route("GET", "/api/health", api_health);
  srv.route("GET", "/api/status", api_status);
  srv.route("POST", "/api/report", api_report);
  srv.route("POST", "/api/volume", api_volume);
  srv.route("POST", "/api/assistant", api_assistant);
  srv.route("POST", "/api/alarms", api_alarms);
  srv.route("POST", "/api/voiceprint", api_voiceprint);
  srv.route("POST", "/api/calibrate", api_calibrate);
  srv.route("GET", "/api/led", api_led);
  srv.route("POST", "/api/led", api_led);
  srv.route("POST", "/api/radio", api_radio);
  srv.route("GET", "/api/airplay", api_airplay);
  srv.route("POST", "/api/airplay", api_airplay);
  srv.route("GET", "/api/config", api_config_get);
  srv.route("POST", "/api/config", api_config_post);
  srv.route("POST", "/api/restart", api_restart);
  srv.route("GET", "/api/programs", api_programs);
  srv.route("GET", "/api/wavs", api_wavs);
  srv.fallback(serve_static);

  std::thread th([&srv] { srv.loop(); });

  while (!g_quit) ::usleep(200 * 1000);

  log_info("webui: 收到退出信号");
  srv.stop();
  if (th.joinable()) th.join();
  ::unlink(g_cfg.pid_file.c_str());
  return 0;
}
