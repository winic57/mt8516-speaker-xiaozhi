#include "xz_airplay.h"

#include "audio_bus.h"
#include "audio_out.h"
#include "airplay_sync.h"
#include "xz_log.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <string>
#include <sys/stat.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace xz_airplay {
namespace {
std::atomic<bool> g_run{false};
std::atomic<bool> g_playing{false};
std::atomic<bool> g_ducking{false};
std::atomic<float> g_duck{0.2f};
std::atomic<unsigned long long> g_frames{0};
std::atomic<unsigned long long> g_pushes{0};
std::atomic<unsigned long long> g_received_frames{0};
std::atomic<unsigned long long> g_silent_frames{0};
std::atomic<long long> g_last_frame_ms{0};
std::mutex g_err_mu;
std::string g_error;
std::thread g_thread;
dingdong_airplay_shm_t *g_shm = nullptr;
uint32_t g_ack_epoch = 0;
constexpr const char *kShmPath = "/tmp/xz-airplay-unified/airplay_state.shm";

long long now_ms() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}
void set_error(const std::string &e) {
  std::lock_guard<std::mutex> lk(g_err_mu);
  g_error = e;
}
bool ensure_parent(const std::string &path) {
  const size_t slash = path.find_last_of('/');
  if (slash == std::string::npos || slash == 0) return true;
  const std::string dir = path.substr(0, slash);
  // 仅两级 /tmp/xz-airplay-unified，固定路径，不跟随外部输入。
  if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return false;
  return true;
}

bool create_sync_shm() {
  int fd = ::open(kShmPath, O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return false;
  if (::ftruncate(fd, DINGDONG_AP_SHM_SIZE) != 0) {
    ::close(fd);
    return false;
  }
  void *p = ::mmap(nullptr, DINGDONG_AP_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  ::close(fd);
  if (p == MAP_FAILED) return false;
  g_shm = static_cast<dingdong_airplay_shm_t *>(p);
  g_shm->seq = 0;
  g_shm->stamp_raw_ns = 0;
  g_shm->delay_frames = 0;
  g_shm->in_bytes_written = 0;
  g_shm->in_bytes_read = 0;
  g_shm->flush_epoch = 0;
  g_shm->ack_epoch = 0;
  g_shm->active = 0;
  g_shm->reserved = 0;
  __sync_synchronize();
  g_shm->magic = DINGDONG_AP_SHM_MAGIC;
  g_ack_epoch = 0;
  return true;
}

uint64_t raw_ns_now() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

void reader(const std::string &path) {
  int rfd = -1, keep = -1;
  std::vector<uint8_t> carry;
  carry.reserve(4096);
  std::vector<uint8_t> buf(32768);
  // shairport pipe后端按实时节奏输出小块；不能把纯数字静音块从时间线中删掉，
  // 也不能收到一小块就立刻送总线（实测ring仅12~41ms，抖动即抽空→补零→再突响）。
  // 新流/欠载恢复先在本地攒160ms再送入；正常播放期间静音也原样送入，只有
  // 长时间空载后的静音才丢弃，避免空闲时一直占着AirPlay路和混音锁。
  constexpr size_t kPrebufferFrames = 44100 * 160 / 1000;
  constexpr size_t kLowWaterFrames = 441;              // ~10ms，ring已耗尽/接近耗尽
  constexpr uint64_t kIdleSilentFrames = 44100 * 1200 / 1000;  // 连续1.2s空载静音
  std::vector<int32_t> pending;
  pending.reserve(kPrebufferFrames + 8192);
  bool stream_active = false;
  uint64_t silent_run_frames = 0;
  // 把“下一帧实际何时可听”的全部下游积压告诉shairport：本地预缓冲、audio_bus、
  // ALSA未播帧、FIFO尚未读出的字节。所有项均为44.1k域帧数。
  auto publish_delay_now = [&]() {
    if (!g_shm) return;
    audio_out::DelaySnapshot snap;
    const uint64_t now = raw_ns_now();
    uint64_t alsa = 0;
    if (audio_out::read_delay_snapshot(&snap)) {
      alsa = snap.delay_frames;
      if (now > snap.stamp_raw_ns) {
        uint64_t elapsed = now - snap.stamp_raw_ns;
        if (elapsed > 1000000000ull) elapsed = 1000000000ull;
        const uint64_t dec = elapsed * 44100ull / 1000000000ull;
        alsa = dec >= alsa ? 0 : alsa - dec;
      }
    }
    const uint64_t ring = static_cast<uint64_t>(audio_bus::queued_frames(audio_bus::Src::AirPlay));
    const uint64_t pending_frames = static_cast<uint64_t>(pending.size() / 2);
    const uint64_t wr = g_shm->in_bytes_written;
    const uint64_t rd = g_shm->in_bytes_read;
    const uint64_t fifo = (wr > rd) ? ((wr - rd) / 8ull) : 0ull;
    const uint64_t delay = pending_frames + ring + alsa + fifo;
    const uint32_t sq = g_shm->seq;
    if ((sq & 1u) == 0) {
      g_shm->seq = sq + 1;
      __sync_synchronize();
      g_shm->stamp_raw_ns = now;
      g_shm->delay_frames = delay;
      __sync_synchronize();
      g_shm->seq = sq + 2;
    }
  };
  while (g_run.load()) {
    // shairport flush()：暂停/切歌/seek时清掉预缓冲、ring和FIFO残留，回ack解除阻塞。
    if (g_shm) {
      const uint32_t e = g_shm->flush_epoch;
      if (e != g_ack_epoch) {
        pending.clear();
        stream_active = false;
        silent_run_frames = 0;
        audio_bus::clear(audio_bus::Src::AirPlay);
        if (rfd >= 0) {
          uint8_t tmp[4096];
          while (::read(rfd, tmp, sizeof(tmp)) > 0) {
          }
        }
        __sync_synchronize();
        g_ack_epoch = e;
        g_shm->ack_epoch = e;
        publish_delay_now();
      }
    }
    if (rfd < 0) {
      rfd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);
      if (rfd >= 0) keep = ::open(path.c_str(), O_WRONLY | O_NONBLOCK);
      if (rfd < 0 || keep < 0) {
        set_error(std::string("open FIFO: ") + std::strerror(errno));
        if (rfd >= 0) ::close(rfd);
        if (keep >= 0) ::close(keep);
        rfd = keep = -1;
        ::usleep(500000);
        continue;
      }
      set_error("");
      xz_log::info("airplay: 统一输入 FIFO 就绪 %s（S32_LE/44100/2ch -> audio_bus::Src::AirPlay）",
                   path.c_str());
    }
    pollfd p{rfd, POLLIN, 0};
    const int pr = ::poll(&p, 1, 100);
    if (pr <= 0) continue;
    if (p.revents & POLLIN) {
      const ssize_t n = ::read(rfd, buf.data(), buf.size());
      if (n > 0) {
        if (g_shm) g_shm->in_bytes_read += static_cast<uint64_t>(n);
        carry.insert(carry.end(), buf.begin(), buf.begin() + n);
        const size_t fl = carry.size() / 8;  // 1 frame = 2ch * S32 = 8 bytes
        if (fl > 0) {
          // shairport 在握手失败/空载时也可能持续向 pipe 写数字静音。只把有实际
          // 信号能量的块送入统一混音，避免占 AirPlay ring/CPU 或把静音误报为播放。
          // S32 满幅约 2.147e9；阈值65536约-90dBFS，可滤掉数字填充/低位抖动，
          // 远低于正常音乐与语音幅度。真机用峰值约1.18e8的测试音验证。
          constexpr int64_t kSignalPeak = 65536;
          const int32_t *pcm = reinterpret_cast<const int32_t *>(carry.data());
          bool has_signal = false;
          for (size_t i = 0; i < fl * 2; ++i) {
            int64_t v = pcm[i];
            if (v < 0) v = -v;
            if (v > kSignalPeak) {
              has_signal = true;
              break;
            }
          }
          g_received_frames.fetch_add(fl);
          if (!stream_active) {
            if (!pending.empty() || has_signal) {
              pending.insert(pending.end(), pcm, pcm + fl * 2);
            } else {
              // 空载纯静音：不进入待播队列。
              g_silent_frames.fetch_add(fl);
            }
            const size_t ready = pending.size() / 2;
            if (ready >= kPrebufferFrames) {
              audio_bus::push(audio_bus::Src::AirPlay, pending.data(), ready);
              g_frames.fetch_add(ready);
              g_pushes.fetch_add(1);
              g_last_frame_ms.store(now_ms());
              pending.clear();
              stream_active = true;
              silent_run_frames = 0;
            }
          } else {
            const size_t queued = audio_bus::queued_frames(audio_bus::Src::AirPlay);
            if (queued < kLowWaterFrames) {
              // 发生了超过预缓冲的断粮：ring里的旧流已播空。恢复时重新攒预缓冲，
              // 不把碎块继续贴到空ring上造成连续爆音。
              stream_active = false;
              silent_run_frames = 0;
              if (!has_signal) {
                g_silent_frames.fetch_add(fl);
              } else {
                pending.clear();
                pending.insert(pending.end(), pcm, pcm + fl * 2);
                // 若当前块本身已够预缓冲，下一次直接走上面补发（这里显式处理）。
                if (fl >= kPrebufferFrames) {
                  audio_bus::push(audio_bus::Src::AirPlay, pending.data(), fl);
                  g_frames.fetch_add(fl);
                  g_pushes.fetch_add(1);
                  g_last_frame_ms.store(now_ms());
                  pending.clear();
                  stream_active = true;
                }
              }
            } else {
              // 活跃流中的数字静音必须保留，否则采样时间线被压缩，恢复信号时硬切爆音。
              audio_bus::push(audio_bus::Src::AirPlay, pcm, fl);
              g_frames.fetch_add(fl);
              g_pushes.fetch_add(1);
              if (has_signal) {
                g_last_frame_ms.store(now_ms());
                silent_run_frames = 0;
              } else {
                silent_run_frames += fl;
                if (silent_run_frames >= kIdleSilentFrames) {
                  stream_active = false;
                  silent_run_frames = 0;
                }
              }
            }
          }
          const size_t used = fl * 8;
          if (used < carry.size()) std::memmove(carry.data(), carry.data() + used, carry.size() - used);
          carry.resize(carry.size() - used);
        }
        publish_delay_now();
      } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        set_error(std::string("read FIFO: ") + std::strerror(errno));
      }
    }
    if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      if (rfd >= 0) ::close(rfd);
      if (keep >= 0) ::close(keep);
      rfd = keep = -1;
      std::fill(carry.begin(), carry.end(), 0);
      carry.clear();
      ::usleep(200000);
    }
  }
  if (rfd >= 0) ::close(rfd);
  if (keep >= 0) ::close(keep);
}
}  // namespace

bool start(float duck_gain, const char *fifo) {
  if (g_run.exchange(true)) return true;
  const std::string path = fifo != nullptr ? fifo : "/tmp/xz-airplay-unified/airplay.pcm";
  g_duck.store(duck_gain);
  g_ducking.store(false);
  g_frames.store(0);
  g_pushes.store(0);
  g_received_frames.store(0);
  g_silent_frames.store(0);
  g_last_frame_ms.store(0);
  g_playing.store(false);
  set_error("");
  if (!ensure_parent(path) || ::mkfifo(path.c_str(), 0600) != 0) {
    if (errno != EEXIST) {
      set_error(std::string("mkfifo: ") + std::strerror(errno));
      xz_log::warn("airplay: 无法创建 FIFO %s: %s", path.c_str(), std::strerror(errno));
      g_run.store(false);
      return false;
    }
  }
  if (g_shm) {
    ::munmap(g_shm, DINGDONG_AP_SHM_SIZE);
    g_shm = nullptr;
  }
  if (!create_sync_shm()) {
    xz_log::warn("airplay: 同步共享内存创建失败（shairport将无法补偿下游延迟）");
  }
  g_thread = std::thread(reader, path);
  xz_log::info("airplay: 统一音频接收已启动 %s", path.c_str());
  return true;
}

void stop() {
  if (!g_run.exchange(false)) return;
  if (g_thread.joinable()) g_thread.join();
  if (g_shm) {
    g_shm->active = 0;
    ::munmap(g_shm, DINGDONG_AP_SHM_SIZE);
    g_shm = nullptr;
  }
  audio_bus::clear(audio_bus::Src::AirPlay);
  g_playing.store(false);
  g_ducking.store(false);
  xz_log::info("airplay: 统一音频接收已停止（信号 %llu 帧 / 静音丢弃 %llu 帧）",
               g_frames.load(), g_silent_frames.load());
}

bool running() { return g_run.load(); }
bool playing() { return g_run.load() && g_playing.load(); }

void set_duck(bool on) {
  if (g_ducking.exchange(on) == on) return;
  if (!g_run.load()) return;
  audio_bus::set_gain(audio_bus::Src::AirPlay, on ? g_duck.load() : 1.0f, on ? 150 : 300);
  if (on && g_playing.load()) {
    xz_log::info("airplay: 会话中 -> AirPlay 压到 %.0f%%（不暂停）",
                 static_cast<double>(g_duck.load()) * 100.0);
  }
}

Status status() {
  Status s;
  s.running = g_run.load();
  const long long now = now_ms();
  const long long last = g_last_frame_ms.load();
  s.playing = s.running && g_frames.load() > 0 && last > 0 && now - last < 500;
  g_playing.store(s.playing);
  s.ducking = g_ducking.load();
  s.buffer_ms = static_cast<int>(audio_bus::queued_ms(audio_bus::Src::AirPlay));
  s.frames = g_frames.load();
  s.pushes = g_pushes.load();
  s.received_frames = g_received_frames.load();
  s.silent_frames = g_silent_frames.load();
  {
    std::lock_guard<std::mutex> lk(g_err_mu);
    s.last_error = g_error;
  }
  return s;
}

}  // namespace xz_airplay
