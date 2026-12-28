#include "xz_bt_audio.h"

#include "audio_bus.h"
#include "xz_config.h"
#include "xz_log.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace xz_bt_audio {
namespace {

constexpr const char *kDir = "/tmp/xz-bt";
constexpr const char *kFifo = "/tmp/xz-bt/bt.pcm";
constexpr const char *kHelper = "/data/xiaozhi/bt/bt_audio_helper";
constexpr const char *kAsound = "/data/xiaozhi/bt/asound.conf";
constexpr const char *kStdout = "/tmp/xz-bt/stdout.log";

std::atomic<bool> g_run{false};
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_ducking{false};
std::atomic<float> g_duck{0.2f};
std::atomic<int> g_child{-1};
std::atomic<unsigned long long> g_frames{0};
std::atomic<unsigned long long> g_pushes{0};
std::atomic<unsigned long long> g_received{0};
std::atomic<unsigned long long> g_silent{0};
std::atomic<unsigned long long> g_restarts{0};
std::atomic<long long> g_last_frame_ms{0};
std::thread g_thread;
// g_life_mu串行化start/stop；g_spawn_mu保护reader“判g_run→fork→登记g_child”。
// stop不持g_spawn_mu等待join，避免死锁；先清g_run，join后再取最终PID。
std::mutex g_life_mu;
std::mutex g_spawn_mu;
std::mutex g_info_mu;
std::string g_name;
std::string g_error;

long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void set_error(const std::string &e) {
  std::lock_guard<std::mutex> lk(g_info_mu);
  g_error = e;
}

pid_t spawn_helper() {
  pid_t pid = ::fork();
  if (pid != 0) return pid;
  ::setpgid(0, 0);
  int dn = ::open("/dev/null", O_RDONLY);
  if (dn >= 0) {
    ::dup2(dn, 0);
    if (dn > 0) ::close(dn);
  }
  int out = ::open(kStdout, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out >= 0) {
    ::dup2(out, 1);
    ::dup2(out, 2);
    if (out > 2) ::close(out);
  }
  if (!g_name.empty()) ::setenv("XZ_BT_NAME", g_name.c_str(), 1);
  ::execl(kHelper, "bt_audio_helper", static_cast<char *>(nullptr));
  ::_exit(127);
}

void read_fifo_loop() {
  int rfd = ::open(kFifo, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  int keep = -1;
  if (rfd >= 0) keep = ::open(kFifo, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
  if (rfd < 0 || keep < 0) {
    set_error(std::string("open BT FIFO: ") + std::strerror(errno));
    xz_log::error("bt_audio: 无法打开桥接FIFO %s: %s", kFifo, std::strerror(errno));
    if (rfd >= 0) ::close(rfd);
    if (keep >= 0) ::close(keep);
    return;
  }
  xz_log::info("bt_audio: PCM桥接FIFO就绪 %s（S32_LE/44100/2ch -> audio_bus::BtAudio）", kFifo);
  std::vector<uint8_t> carry;
  carry.reserve(4096);
  std::vector<uint8_t> buf(32768);
  long long next_restart_ms = 0;

  auto reap_and_maybe_restart = [&]() {
    std::lock_guard<std::mutex> spawn_lk(g_spawn_mu);
    const int pid = g_child.load();
    if (pid > 0) {
      int st = 0;
      const pid_t w = ::waitpid(pid, &st, WNOHANG);
      if (w == pid) {
        g_child.store(-1);
        if (!g_run.load()) return;
        g_restarts.fetch_add(1);
        const int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        set_error("蓝牙助手退出(code=" + std::to_string(code) + ")，准备重启");
        xz_log::warn("bt_audio: 助手PID%d退出(code=%d)，2秒后重启", pid, code);
        next_restart_ms = now_ms() + 2000;
      }
    }
    if (g_run.load() && g_child.load() < 0 && now_ms() >= next_restart_ms) {
      const pid_t np = spawn_helper();
      if (np > 0) {
        g_child.store(np);
        set_error("");
        xz_log::info("bt_audio: 助手已启动 PID%d", static_cast<int>(np));
      } else {
        set_error(std::string("fork bt helper: ") + std::strerror(errno));
        next_restart_ms = now_ms() + 3000;
      }
    }
  };

  while (g_run.load()) {
    pollfd p{rfd, POLLIN, 0};
    const int pr = ::poll(&p, 1, 100);
    if (pr > 0 && (p.revents & POLLIN)) {
      for (;;) {
        const ssize_t n = ::read(rfd, buf.data(), buf.size());
        if (n > 0) {
          carry.insert(carry.end(), buf.begin(), buf.begin() + n);
          const size_t fl = carry.size() / 8;
          if (fl > 0) {
            std::vector<int32_t> pcm(fl * 2);
            std::memcpy(pcm.data(), carry.data(), fl * 8);
            g_received.fetch_add(fl);
            constexpr int64_t kSignalPeak = 65536;
            bool has_signal = false;
            for (size_t i = 0; i < fl * 2; ++i) {
              int64_t v = pcm[i];
              if (v < 0) v = -v;
              if (v > kSignalPeak) {
                has_signal = true;
                break;
              }
            }
            if (has_signal) {
              audio_bus::push(audio_bus::Src::BtAudio, pcm.data(), fl);
              g_frames.fetch_add(fl);
              g_pushes.fetch_add(1);
              g_last_frame_ms.store(now_ms());
            } else {
              g_silent.fetch_add(fl);
            }
            const size_t used = fl * 8;
            if (used < carry.size()) std::memmove(carry.data(), carry.data() + used, carry.size() - used);
            carry.resize(carry.size() - used);
          }
        } else {
          if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            set_error(std::string("read BT FIFO: ") + std::strerror(errno));
          }
          break;
        }
      }
    } else if (pr > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
      carry.clear();
    }
    reap_and_maybe_restart();
  }
  ::close(rfd);
  ::close(keep);
}

}  // namespace

bool start(const xz_config::Config &cfg, const char *version) {
  std::lock_guard<std::mutex> life(g_life_mu);
  (void)version;
  g_enabled.store(cfg.bt_speaker != 0);
  {
    std::lock_guard<std::mutex> lk(g_info_mu);
    g_name = cfg.bt_name;
    g_error.clear();
    if (g_name.empty()) g_name = cfg.dlna_name;
    if (g_name.empty()) {
      std::string tail;
      for (char c : xz_config::read_wlan_mac()) {
        if (std::isxdigit(static_cast<unsigned char>(c))) {
          tail.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
      }
      if (tail.size() > 6) tail = tail.substr(tail.size() - 6);
      g_name = tail.empty() ? "小智音箱" : ("小智音箱-" + tail);
    }
  }
  if (!cfg.bt_speaker) {
    xz_log::info("bt_audio: 未启用（bt_speaker=0）");
    return true;
  }
  if (g_run.exchange(true)) return true;
  if (::access(kHelper, X_OK) != 0 || ::access(kAsound, R_OK) != 0) {
    set_error("缺少/data/xiaozhi/bt/bt_audio_helper或asound.conf");
    xz_log::warn("bt_audio: 缺少蓝牙助手或桥接ALSA配置，蓝牙音箱不可用");
    g_run.store(false);
    g_enabled.store(false);
    return false;
  }
  ::mkdir(kDir, 0755);
  ::unlink(kFifo);
  ::unlink("/tmp/xz-bt/helper.log");
  if (::mkfifo(kFifo, 0600) != 0 && errno != EEXIST) {
    set_error(std::string("mkfifo BT PCM: ") + std::strerror(errno));
    xz_log::error("bt_audio: mkfifo %s 失败: %s", kFifo, std::strerror(errno));
    g_run.store(false);
    g_enabled.store(false);
    return false;
  }
  g_duck.store(cfg.dlna_duck);
  g_ducking.store(false);
  g_frames.store(0);
  g_pushes.store(0);
  g_received.store(0);
  g_silent.store(0);
  g_restarts.store(0);
  g_last_frame_ms.store(0);
  const pid_t pid = spawn_helper();
  if (pid < 0) {
    set_error(std::string("fork bt helper: ") + std::strerror(errno));
    xz_log::error("bt_audio: 启动蓝牙助手失败: %s", std::strerror(errno));
    g_run.store(false);
    g_enabled.store(false);
    return false;
  }
  g_child.store(pid);
  g_thread = std::thread(read_fifo_loop);
  std::string name;
  {
    std::lock_guard<std::mutex> lk(g_info_mu);
    name = g_name;
  }
  xz_log::info("bt_audio: 已启用蓝牙音箱A2DP SINK [%s]，助手PID%d，统一总线音量/静音/duck",
               name.c_str(), static_cast<int>(pid));
  return true;
}

void stop() {
  std::lock_guard<std::mutex> life(g_life_mu);
  g_enabled.store(false);
  g_run.store(false);
  int pid = -1;
  {
    // stop先清g_run：reader若尚未取得g_spawn_mu，之后只会看到false不再spawn。
    // 若它已在fork/登记中，这里等它登记完，拿到的一定是最终PID。
    std::lock_guard<std::mutex> spawn_lk(g_spawn_mu);
    pid = g_child.load();
    if (pid > 0) ::kill(pid, SIGTERM);
  }
  if (g_thread.joinable()) g_thread.join();
  if (pid > 0) {
    int st = 0;
    bool reaped = false;
    for (int i = 0; i < 70; ++i) {
      const pid_t w = ::waitpid(pid, &st, WNOHANG);
      if (w == pid || (w < 0 && errno == ECHILD)) {
        reaped = true;
        break;
      }
      ::usleep(100000);
    }
    if (!reaped) {
      ::kill(pid, SIGKILL);
      while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
      xz_log::warn("bt_audio: 助手未在7秒内优雅退出，已强杀");
    }
  }
  g_child.store(-1);
  audio_bus::clear(audio_bus::Src::BtAudio);
  g_ducking.store(false);
  xz_log::info("bt_audio: 已停止（信号 %llu 帧 / 静音丢弃 %llu 帧 / 助手重启 %llu 次）",
               g_frames.load(), g_silent.load(), g_restarts.load());
}

void set_duck(bool on) {
  if (g_ducking.exchange(on) == on) return;
  if (!g_run.load()) return;
  audio_bus::set_gain(audio_bus::Src::BtAudio, on ? g_duck.load() : 1.0f, on ? 150 : 300);
  if (on && playing()) {
    xz_log::info("bt_audio: 会话中 -> 蓝牙音乐压到 %.0f%%（不暂停）",
                 static_cast<double>(g_duck.load()) * 100.0);
  }
}

bool running() { return g_run.load() && g_child.load() > 0; }
bool playing() {
  const long long last = g_last_frame_ms.load();
  return running() && last > 0 && now_ms() - last < 500;
}

Status status() {
  Status s;
  s.enabled = g_enabled.load();
  s.pid = g_child.load();
  s.running = g_run.load() && s.pid > 0;
  s.playing = playing();
  s.ducking = g_ducking.load();
  s.frames = g_frames.load();
  s.pushes = g_pushes.load();
  s.received_frames = g_received.load();
  s.silent_frames = g_silent.load();
  s.restarts = g_restarts.load();
  s.buffer_ms = static_cast<int>(audio_bus::queued_ms(audio_bus::Src::BtAudio));
  std::lock_guard<std::mutex> lk(g_info_mu);
  s.name = g_name;
  s.last_error = g_error;
  return s;
}

}  // namespace xz_bt_audio
