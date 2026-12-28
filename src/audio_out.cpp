// audio_out.cpp —— 单线程持有 hw:0,0，三路总线求和后播放
//
// 历史：2026-10 之前是"一个 FIFO 装所有出声"，clear() 会连音乐一起清掉。
// 现在拆成 Voice / Media / Sendspin 三路（实现见 audio_bus.cpp），
// 本文件只负责"开设备 + 线程 + 把三路混合结果写进 ALSA"。
#include "audio_out.h"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>
#include <vector>

#include <unistd.h>

#include "alsa_io.h"
#include "audio_bus.h"

namespace audio_out {
namespace {

constexpr int kRate = 44100;
constexpr int kCh = 2;
// 与 x1va 0.8.4 / x1-airplay 一致：1024 帧 × 6 period ≈ 139ms 缓冲。
// 原来的 880×4 ≈ 80ms 太小，调度抖动就会抽空。
constexpr size_t kChunkFrames = 1024;
constexpr unsigned kPeriods = 6;

// ★ 判断"真的播完了"不能只看队列是否为空：
//   writer 把数据写进 ALSA 缓冲后队列就空了，但硬件还要放 80ms（880 帧 × 4 period）。
//   所以额外记录"最后一块数据写进缓冲的时刻 + 该块时长"，busy() 用它兜住尾巴。
//   （不直接查 snd_pcm_delay：那是拿 pcm 句柄并发调用，ALSA 不保证线程安全。）
std::atomic<long long> g_last_write_ms{0};
std::atomic<size_t> g_last_write_frames{0};
// 最近一次"真的混进了内容"（队列非空）的时刻。
// 改为连续写静音之后，g_last_write_ms 会一直刷新，不能再拿它判断"是否在播"，
// 否则 busy() 永远为真（绿灯常亮、tts stop 时序错乱）。x1va 里叫 g_last_content_ms。
std::atomic<long long> g_last_content_ms{0};

// 每路各自的"最后一次有内容"时刻（busy(Src) 用）。
// 不能共用一个时间戳：音乐一直在播会把全局时间戳一直刷新，于是 busy(Voice)
// 永远为假 —— 反过来说，若共用 Voice 的时间戳，又会把音乐误判成"还在响"。
std::atomic<long long> g_last_content_ms_src[audio_bus::kSrcCount]{};
// 全局播放禁用（HA 的"播放禁用"开关）：所有出声内容在入口就被丢掉，
// 比逐个调用点判断可靠 —— 提示音/TTS/音乐都走 push。
std::atomic<bool> g_muted{false};
std::atomic<bool> g_mic_muted{false};  // 设备静音键（本地），与 HA 开关独立
// 最近一次"有人往队列里塞数据"的时刻。LED 判断"正在播"要用它而不是 busy()：
// TTS 流是一小块一小块到的，busy() 会在块与块之间瞬间变 false，
// 直接拿 busy() 驱动状态灯会让绿灯一闪一闪（实测）。
std::atomic<long long> g_last_push{0};

std::mutex g_mu;
std::condition_variable g_cv;
bool g_run = false;
// writer 在阻塞写之外不看锁，只轮询这个标志，所以必须是原子量。
std::atomic<bool> g_stop{false};

std::thread g_thr;
audio::PcmOut g_out;
std::atomic<bool> g_open{false};
std::atomic<uint32_t> g_snap_seq{0};
std::atomic<uint64_t> g_snap_stamp_raw{0};
std::atomic<uint64_t> g_snap_delay_frames{0};
char g_err[160] = {0};
std::string g_dev = "hw:0,0";  // 自愈重开 PCM 时要复用同一个设备名

long long mono_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// 关掉重开：用于 DMA 冻结、或 write 出现不可恢复的错误。
// 调用前 g_open 置 false，避免 writer 同时往里写。
bool reopen_locked() {
  g_open = false;
  g_out.close();
  if (g_out.open(g_dev.c_str(), kRate, kCh, kChunkFrames, kPeriods)) {
    g_open = true;
    printf("[aout] PCM 已重开: %s\n", g_dev.c_str());
    return true;
  }
  printf("[aout] PCM 重开失败: %s\n", g_out.last_error());
  return false;
}

void writer() {
  std::vector<int32_t> chunk(kChunkFrames * kCh, 0);
  unsigned last_underruns = 0;
  long long t_last_report = mono_ms();
  int consec_timeouts = 0;      // 连续"等不到空位"次数
  long long t_first_timeout = 0;
  int soft_recovers = 0;        // 本轮内的软恢复次数
  int open_retry = 0;

  while (!g_stop.load()) {
    if (!g_open.load()) {
      // 设备没打开：每 2 秒试一次重开，别空转烧 CPU
      if (++open_retry >= 100) {
        open_retry = 0;
        reopen_locked();
      }
      usleep(20000);
      continue;
    }

    // ★ 每轮固定写满一块（队列空的部分由 mix 填静音）。
    //   旧写法"等到有数据才写"会让喂数据速度只有实时的 46%（x1va 0.8.4 实测），
    //   表现为连环 XRUN、TTS 断续，最终可能把 DMA 拖死。
    // 各路积压要在 mix 之前取：mix 会把它们消费掉。
    const size_t q_voice = audio_bus::queued_frames(audio_bus::Src::Voice);
    const size_t q_media = audio_bus::queued_frames(audio_bus::Src::Media);
    const size_t q_send = audio_bus::queued_frames(audio_bus::Src::Sendspin);
    const size_t q_air = audio_bus::queued_frames(audio_bus::Src::AirPlay);
    const size_t q_bt = audio_bus::queued_frames(audio_bus::Src::BtAudio);
    const bool has_content = (q_voice + q_media + q_send + q_air + q_bt) > 0;
    audio_bus::mix(chunk.data(), kChunkFrames);
    if (has_content) {
      const long long now_content = mono_ms();
      g_last_content_ms = now_content;
      // 分路记账（busy(Src) 依赖它，见 audio_out.h 的说明）
      if (q_voice > 0) g_last_content_ms_src[0] = now_content;
      if (q_media > 0) g_last_content_ms_src[1] = now_content;
      if (q_send > 0) g_last_content_ms_src[2] = now_content;
      if (q_air > 0) g_last_content_ms_src[3] = now_content;
      if (q_bt > 0) g_last_content_ms_src[4] = now_content;
    }

    const int rc = g_out.write(chunk.data(), kChunkFrames);
    if (rc == -2) {
      // 200ms 没有空位：设备没在消费。连续 8 次（≈1.6s）判为 DMA 冻结。
      if (consec_timeouts == 0) t_first_timeout = mono_ms();
      if (++consec_timeouts >= 8) {
        printf("[aout] DMA 停滞 %lldms，软恢复\n", mono_ms() - t_first_timeout);
        if (g_out.drop() != 0 || ++soft_recovers >= 3) {
          printf("[aout] 软恢复无效，重开 PCM\n");
          reopen_locked();
          soft_recovers = 0;
        }
        consec_timeouts = 0;
      }
      continue;  // 本块已丢弃，继续下一轮（不阻塞、不刷屏）
    }
    if (rc < 0) {
      printf("[aout] write 失败(%d)，重开 PCM\n", rc);
      reopen_locked();
      usleep(20000);
      continue;
    }
    consec_timeouts = 0;
    soft_recovers = 0;
    // write 返回 = 这块数据刚进 ALSA 缓冲（尚未播出）。记下时刻给 busy() 估算尾巴。
    g_last_write_ms = mono_ms();
    g_last_write_frames = kChunkFrames;
    // writer独占PCM句柄；只把snd_pcm_delay结果通过seqlock快照交给AirPlay同步读取。
    {
      long ad = 0;
      uint64_t al = 0;
      if (g_out.delay_frames(&ad) && ad > 0) al = static_cast<uint64_t>(ad);
      timespec ts{};
      clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
      const uint64_t stamp = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
                             static_cast<uint64_t>(ts.tv_nsec);
      const uint32_t s = g_snap_seq.load(std::memory_order_relaxed);
      g_snap_seq.store(s + 1, std::memory_order_release);
      g_snap_stamp_raw.store(stamp, std::memory_order_relaxed);
      g_snap_delay_frames.store(al, std::memory_order_relaxed);
      g_snap_seq.store(s + 2, std::memory_order_release);
    }

    // 每 5 秒报一次 underrun / 超时增量（只在有变化时打，避免刷屏）。
    long long now = mono_ms();
    if (now - t_last_report >= 5000) {
      unsigned u = g_out.underruns();
      if (u != last_underruns) {
        printf("[aout] underrun +%u (total %u)\n", u - last_underruns, u);
        last_underruns = u;
      }
      t_last_report = now;
    }
  }
  if (g_open.load()) {
    // 退出时不要 drain：DMA 冻结时 drain 会永久阻塞（实测进程只能 kill -9）。
    g_out.drop();
    g_out.close();
    g_open = false;
  }
}

}  // namespace

bool read_delay_snapshot(DelaySnapshot *out) {
  if (!out) return false;
  for (int i = 0; i < 8; ++i) {
    const uint32_t s1 = g_snap_seq.load(std::memory_order_acquire);
    if (s1 & 1u) {
      usleep(50);
      continue;
    }
    const uint64_t st = g_snap_stamp_raw.load(std::memory_order_relaxed);
    const uint64_t d = g_snap_delay_frames.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (s1 == g_snap_seq.load(std::memory_order_relaxed)) {
      out->stamp_raw_ns = st;
      out->delay_frames = d;
      out->seq = s1;
      return st != 0;
    }
  }
  return false;
}

bool start(const char *dev) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_run) return true;
  audio_bus::init_default();
  g_dev = dev ? dev : "hw:0,0";
  // 设备被别的进程短暂占用是常态（上一轮还没释放完），重试几次比直接放弃好
  for (int i = 0; i < 10 && !g_open.load(); i++) {
    if (g_out.open(g_dev.c_str(), kRate, kCh, kChunkFrames, kPeriods)) {
      g_open = true;
    } else {
      snprintf(g_err, sizeof(g_err), "%s", g_out.last_error());
      usleep(200000);
    }
  }
  if (!g_open.load()) {
    printf("[aout] open %s failed: %s\n", g_dev.c_str(), g_err);
    return false;
  }
  g_stop = false;
  g_run = true;
  g_thr = std::thread(writer);
  printf("[aout] speaker ready: %s 44100/2ch/S32 (%u frames x %u periods)\n", g_dev.c_str(),
         static_cast<unsigned>(kChunkFrames), kPeriods);
  return true;
}

void stop() {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_run) return;
    g_stop = true;
  }
  g_cv.notify_all();
  if (g_thr.joinable()) g_thr.join();
  std::lock_guard<std::mutex> lk(g_mu);
  g_run = false;
  g_last_write_ms = 0;
  g_last_write_frames = 0;
  g_last_content_ms = 0;
  for (auto &ts : g_last_content_ms_src) ts = 0;
  audio_bus::reset();
}

bool ready() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_run && g_open.load();
}

const char *last_error() { return g_err; }

bool push_s32(Src src, const int32_t *pcm, size_t frames) {
  if (!pcm || frames == 0) return false;
  if (muted()) return true;  // 播放被禁用/静音键：当已消费，调用方不必特殊处理
  g_last_push = mono_ms();
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_run) return false;
  }
  audio_bus::push(static_cast<audio_bus::Src>(src), pcm, frames);
  g_cv.notify_one();
  return true;
}

bool push_s16_mono_16k(Src src, const int16_t *pcm, size_t frames) {
  if (!pcm || frames == 0) return false;
  if (muted()) return true;
  // 16000 -> 44100 线性插值，单声道复制成双声道
  static const double kRatio = static_cast<double>(kRate) / 16000.0;
  size_t out_n = static_cast<size_t>(frames * kRatio);
  std::vector<int32_t> tmp(out_n * kCh);
  for (size_t i = 0; i < out_n; i++) {
    double x = i / kRatio;
    size_t i0 = static_cast<size_t>(x);
    double frac = x - i0;
    double s0 = pcm[i0 < frames ? i0 : frames - 1];
    double s1 = pcm[(i0 + 1) < frames ? (i0 + 1) : frames - 1];
    int32_t v = static_cast<int32_t>((s0 + (s1 - s0) * frac) * 65536.0);
    tmp[i * 2] = v;
    tmp[i * 2 + 1] = v;
  }
  return push_s32(src, tmp.data(), out_n);
}

size_t queued_ms(Src src) { return audio_bus::queued_ms(static_cast<audio_bus::Src>(src)); }

// 声卡欠载累计（writer 线程在 write 失败时累加，这里只读，做诊断够用）
unsigned underruns() { return g_out.underruns(); }

// "尾巴"的时长：最后一块本身 + ALSA 缓冲里排队的 + 声学余量。
// 单路（busy(Src)）与全局（busy()）都用这一份，避免两处算法漂移。
static long long tail_ms() {
  return static_cast<long long>(kChunkFrames) * 1000 / kRate +
         kPeriods * 1000 * kChunkFrames / kRate + 98;
}

bool busy() {
  if (audio_bus::queued_frames_total() > 0) return true;  // 总线里还有没写进 ALSA 的
  if (!g_open.load()) return false;
  // ★ 必须用"最后一块**有内容**的数据"，不能用 g_last_write_ms：
  //   改成连续写静音后，g_last_write_ms 每 23ms 就刷新一次，busy() 会永远为真。
  long long t = g_last_content_ms.load();
  if (t == 0) return false;
  // 尾巴由三部分组成：
  //   23ms  最后一块本身（kChunkFrames）
  //   139ms ALSA 缓冲里更早排队的（kPeriods × kChunkFrames）
  //   98ms  声学余量——**ALSA 播完不等于房间安静**：
  //         功放/DSP 余震 + 空气传播 ~3ms + 房间混响尾（12-03 实测 ≤80ms）
  //         + 采集侧 1 个 period（20ms）的回看。
  //         2026-12-07 实测：只算前两项（163ms）时，008 仍有 2/3 的尾音案例
  //         在"busy 已变假"之后被收录，说明这 98ms 是真实存在的。
  return (mono_ms() - t) < tail_ms();
}

bool busy(Src src) {
  const int idx = static_cast<int>(src);
  if (idx < 0 || idx >= audio_bus::kSrcCount) return false;
  if (audio_bus::queued_frames(static_cast<audio_bus::Src>(src)) > 0) return true;
  if (!g_open.load()) return false;
  const long long t = g_last_content_ms_src[idx].load();
  if (t == 0) return false;
  return (mono_ms() - t) < tail_ms();
}

void clear(Src src) {
  audio_bus::clear(static_cast<audio_bus::Src>(src));
  g_cv.notify_all();
}

void clear_all() {
  audio_bus::clear_all();
  g_cv.notify_all();
}

void set_muted(bool m) {
  g_muted = m;
  // ★ 只清 Voice/Media，**不清 Sendspin**（2026-12-20 加 Sendspin 时改）：
  //   Sendspin 的静音语义是"增益 0 静默消费"（由 xz_volume 联动 xz_sendspin
  //   拉增益），清队列会破坏它的 playtime/时间轴；Voice/Media 走 push 守卫丢弃新数据，
  //   已排队的必须当场清掉，否则解除静音瞬间突涌。
  if (m) {
    audio_bus::clear(audio_bus::Src::Voice);
    audio_bus::clear(audio_bus::Src::Media);
  }
  printf("[aout] output %s\n", m ? "MUTED (playback disabled)" : "unmuted");
}

// 设备静音键（本地静音）。与 HA 的 output_mute 各自独立，任一为真即静音。
// Voice/Media：清空已排队数据 + push 守卫丢弃新数据（v0.5.2 语义不变）。
// Sendspin：**不清队列**，走"静默消费"（增益归零，帧照常消费）—— 见函数内注释。
void set_mic_muted(bool m) {
  g_mic_muted = m;
  if (m) {
    // ★ 只清 Voice/Media，**保留 Sendspin 的队列**（复核确认的修正）：
    //   Sendspin 的静音语义是"静默消费"（帧照常进总线、增益归零，v0.5.3），
    //   队列若被清掉，playtime 与真实播放位置就脱节 —— 靠补静音自愈会多一次
    //   无声 gap、gap 计数虚高。Voice/Media 走 push 守卫（静音期间新数据被丢），
    //   已排队的必须当场清掉，否则解除静音瞬间突涌。
    audio_bus::clear(audio_bus::Src::Voice);
    audio_bus::clear(audio_bus::Src::Media);
  }
  printf("[aout] mic-mute %s\n", m ? "on (local silent)" : "off");
}

bool muted() { return g_muted.load() || g_mic_muted.load(); }
bool output_muted() { return g_muted.load(); }

long long last_push_ms() { return g_last_push.load(); }

uint64_t out_frame() { return audio_bus::out_frame(); }

size_t latency_us() {
  // TODO(Step 3)：用 snd_pcm_delay 取"已写未播"的精确值，供 Sendspin 的
  // target_frame 对齐使用。现在返回 0 表示"未实现" —— 调用方必须当作
  // "拿不到这个信息"处理，不要当成真的 0 延迟。
  return 0;
}

void set_gain(Src src, float g, int ramp_ms) {
  audio_bus::set_gain(static_cast<audio_bus::Src>(src), g, ramp_ms);
}

float gain(Src src) { return audio_bus::gain_target(static_cast<audio_bus::Src>(src)); }

}  // namespace audio_out
