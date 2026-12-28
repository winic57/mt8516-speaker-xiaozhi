// alsa_io.cpp —— dlopen 版 ALSA 封装
#include "alsa_io.h"

#include <dlfcn.h>
#include <errno.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>

namespace audio {

namespace {

// ALSA 常量（与 alsa/pcm.h 一致；这里只用到几个）
constexpr int kStreamPlayback = 0;
constexpr int kStreamCapture = 1;
constexpr int kAccessRwInterleaved = 3;
constexpr int kFormatS16LE = 2;
constexpr int kFormatS32LE = 10;

// 所有用到的 libasound 符号
struct AlsaApi {
  int (*open)(void **, const char *, int, int);
  int (*close)(void *);
  size_t (*hw_params_sizeof)(void);
  int (*hw_params_any)(void *, void *);
  int (*hw_params_set_access)(void *, void *, int);
  int (*hw_params_set_format)(void *, void *, int);
  int (*hw_params_set_channels)(void *, void *, unsigned);
  int (*hw_params_set_rate_near)(void *, void *, unsigned *, int *);
  int (*hw_params_set_period_size_near)(void *, void *, unsigned long *, int *);
  int (*hw_params_set_buffer_size_near)(void *, void *, unsigned long *);
  int (*hw_params_get_rate)(void *, unsigned *, int *);
  int (*hw_params_get_channels)(void *, unsigned *);
  int (*hw_params_get_period_size)(void *, unsigned long *, int *);
  int (*hw_params_get_buffer_size)(void *, unsigned long *);
  int (*hw_params)(void *, void *);
  int (*sw_params_current)(void *, void *);
  long (*readi)(void *, void *, unsigned long);
  long (*writei)(void *, const void *, unsigned long);
  int (*prepare)(void *);
  int (*drain)(void *);
  int (*recover)(void *, int, int);
  // 2026-11-27 新增：阻塞写的"逃逸口"与自愈手段
  int (*nonblock)(void *, int);
  int (*wait)(void *, int);
  int (*pcm_delay)(void *, long *);
  int (*drop)(void *);
  const char *(*strerror)(int);

  bool ok() const {
    return open && close && hw_params_sizeof && hw_params_any && hw_params_set_access &&
           hw_params_set_format && hw_params_set_channels && hw_params_set_rate_near && hw_params &&
           readi && writei && prepare && drain && strerror &&
           nonblock && wait && drop;
  }
};

AlsaApi g_api;
bool g_tried = false;

bool load_alsa() {
  if (g_tried) return g_api.ok();
  g_tried = true;
  // 先试 soname，再试带版本号的文件名（设备上是 /usr/lib64/libasound.so.2）
  void *h = dlopen("libasound.so.2", RTLD_NOW);
  if (!h) h = dlopen("/usr/lib64/libasound.so.2", RTLD_NOW);
  if (!h) h = dlopen("/usr/lib/libasound.so.2", RTLD_NOW);
  if (!h) {
    fprintf(stderr, "[alsa] dlopen failed: %s\n", dlerror());
    return false;
  }
#define BIND(field, name) \
  g_api.field = reinterpret_cast<decltype(g_api.field)>(dlsym(h, name))
  BIND(open, "snd_pcm_open");
  BIND(close, "snd_pcm_close");
  BIND(hw_params_sizeof, "snd_pcm_hw_params_sizeof");
  BIND(hw_params_any, "snd_pcm_hw_params_any");
  BIND(hw_params_set_access, "snd_pcm_hw_params_set_access");
  BIND(hw_params_set_format, "snd_pcm_hw_params_set_format");
  BIND(hw_params_set_channels, "snd_pcm_hw_params_set_channels");
  BIND(hw_params_set_rate_near, "snd_pcm_hw_params_set_rate_near");
  BIND(hw_params_set_period_size_near, "snd_pcm_hw_params_set_period_size_near");
  BIND(hw_params_set_buffer_size_near, "snd_pcm_hw_params_set_buffer_size_near");
  BIND(hw_params_get_rate, "snd_pcm_hw_params_get_rate");
  BIND(hw_params_get_channels, "snd_pcm_hw_params_get_channels");
  BIND(hw_params_get_period_size, "snd_pcm_hw_params_get_period_size");
  BIND(hw_params_get_buffer_size, "snd_pcm_hw_params_get_buffer_size");
  BIND(hw_params, "snd_pcm_hw_params");
  BIND(readi, "snd_pcm_readi");
  BIND(writei, "snd_pcm_writei");
  BIND(prepare, "snd_pcm_prepare");
  BIND(drain, "snd_pcm_drain");
  BIND(recover, "snd_pcm_recover");
  BIND(nonblock, "snd_pcm_nonblock");
  BIND(wait, "snd_pcm_wait");
  BIND(pcm_delay, "snd_pcm_delay");
  BIND(drop, "snd_pcm_drop");
  BIND(strerror, "snd_strerror");
#undef BIND
  if (!g_api.ok()) {
    fprintf(stderr, "[alsa] missing symbols in libasound\n");
    return false;
  }
  return true;
}

// hw_params 是"不透明结构"，用 snd_pcm_hw_params_sizeof() 拿到大小后自己分配
struct ParamsHolder {
  void *p = nullptr;
  ParamsHolder() {
    if (!load_alsa()) return;
    size_t sz = g_api.hw_params_sizeof();
    p = ::calloc(1, sz);
  }
  ~ParamsHolder() { ::free(p); }
  bool ok() const { return p != nullptr; }
};

bool config_pcm(void *pcm, unsigned rate, unsigned channels, int format, unsigned period_frames,
                unsigned buffer_periods, std::string *err) {
  ParamsHolder hw;
  if (!hw.ok()) {
    *err = "no alsa";
    return false;
  }
  int rc = g_api.hw_params_any(pcm, hw.p);
  if (rc < 0) {
    *err = g_api.strerror(rc);
    return false;
  }
  if ((rc = g_api.hw_params_set_access(pcm, hw.p, kAccessRwInterleaved)) < 0 ||
      (rc = g_api.hw_params_set_format(pcm, hw.p, format)) < 0 ||
      (rc = g_api.hw_params_set_channels(pcm, hw.p, channels)) < 0) {
    *err = g_api.strerror(rc);
    return false;
  }
  // 显式指定周期与缓冲，避免默认缓冲过小导致 overrun（实测会大量丢帧）
  unsigned long period = period_frames;
  int pd = 0;
  g_api.hw_params_set_period_size_near(pcm, hw.p, &period, &pd);
  unsigned long buffer = period * buffer_periods;
  g_api.hw_params_set_buffer_size_near(pcm, hw.p, &buffer);

  unsigned r = rate;
  int dir = 0;
  if ((rc = g_api.hw_params_set_rate_near(pcm, hw.p, &r, &dir)) < 0 ||
      (rc = g_api.hw_params(pcm, hw.p)) < 0) {
    *err = g_api.strerror(rc);
    return false;
  }
  if (r != rate) {
    char buf[96];
    snprintf(buf, sizeof(buf), "rate adjusted %u -> %u", rate, r);
    *err = buf;
    // 上层固定按请求采样率计帧/时钟，不能接受内核悄悄改采样率后继续播放。
    return false;
  }
  // 再读回已提交的hw_params，不能只信set_*_near的入参或请求值。
  unsigned ar = 0, ac = 0;
  int ad = 0;
  if (g_api.hw_params_get_rate) {
    if ((rc = g_api.hw_params_get_rate(hw.p, &ar, &ad)) < 0 || ar != rate) {
      *err = rc < 0 ? g_api.strerror(rc) : "实测采样率与请求不符";
      return false;
    }
  }
  if (g_api.hw_params_get_channels) {
    if ((rc = g_api.hw_params_get_channels(hw.p, &ac)) < 0 || ac != channels) {
      *err = rc < 0 ? g_api.strerror(rc) : "实测声道数与请求不符";
      return false;
    }
  }
  unsigned long ap = 0, ab = 0;
  if (g_api.hw_params_get_period_size) {
    if ((rc = g_api.hw_params_get_period_size(hw.p, &ap, &ad)) < 0 || ap == 0) {
      *err = rc < 0 ? g_api.strerror(rc) : "实测period为0";
      return false;
    }
  }
  if (g_api.hw_params_get_buffer_size) {
    if ((rc = g_api.hw_params_get_buffer_size(hw.p, &ab)) < 0 || ab < period_frames) {
      *err = rc < 0 ? g_api.strerror(rc) : "实测buffer不足以容纳写入周期";
      return false;
    }
  }
  if (g_api.hw_params_get_period_size && g_api.hw_params_get_buffer_size && ap > ab) {
    *err = "实测period大于buffer";
    return false;
  }
  fprintf(stderr, "[alsa] negotiated %uhz/%uch format=%d period=%lu buffer=%lu frames\n", ar, ac,
          format, ap, ab);
  return true;
}

}  // namespace

PcmIn::~PcmIn() { close(); }

bool PcmIn::open(const char *dev, unsigned rate, unsigned channels, unsigned period_frames,
                unsigned buffer_periods) {
  close();
  if (!load_alsa()) {
    err_ = "libasound not available";
    return false;
  }
  int rc = g_api.open(&pcm_, dev, kStreamCapture, 0);
  if (rc < 0) {
    pcm_ = nullptr;
    err_ = g_api.strerror(rc);
    return false;
  }
  if (!config_pcm(pcm_, rate, channels, kFormatS32LE, period_frames, buffer_periods, &err_)) {
    g_api.close(pcm_);
    pcm_ = nullptr;
    return false;
  }
  rate_ = rate;
  channels_ = channels;
  g_api.prepare(pcm_);
  return true;
}

long PcmIn::read(int32_t *buf, size_t frames) {
  if (!pcm_) return -1;
  long got = g_api.readi(pcm_, buf, frames);
  if (got < 0) {
    // XRUN / ESTRPIPE 等：交给 recover，成功则重试一次
    int rc = g_api.recover(pcm_, static_cast<int>(got), 0);
    if (rc < 0) {
      err_ = g_api.strerror(static_cast<int>(got));
      return got;
    }
    got = g_api.readi(pcm_, buf, frames);
  }
  return got;
}

void PcmIn::close() {
  if (pcm_) {
    g_api.close(pcm_);
    pcm_ = nullptr;
  }
}

PcmOut::~PcmOut() { close(); }

bool PcmOut::open(const char *dev, unsigned rate, unsigned channels, unsigned period_frames,
                  unsigned buffer_periods) {
  close();
  if (!load_alsa()) {
    err_ = "libasound not available";
    return false;
  }
  int rc = g_api.open(&pcm_, dev, kStreamPlayback, 0);
  if (rc < 0) {
    pcm_ = nullptr;
    err_ = g_api.strerror(rc);
    return false;
  }
  if (!config_pcm(pcm_, rate, channels, kFormatS32LE, period_frames, buffer_periods, &err_)) {
    g_api.close(pcm_);
    pcm_ = nullptr;
    return false;
  }
  g_api.prepare(pcm_);
  // 非阻塞 + snd_pcm_wait：write 的语义仍是"写满一块才返回"（节奏由 ALSA 决定），
  // 但每次无空位时最多等 200ms 就返回，避免 DMA 冻结时线程永久阻塞。
  if (g_api.nonblock(pcm_, 1) < 0) {
    // 阻塞模式没有总超时保护，DMA异常时会把唯一writer永久卡死；宁可重开/降级也不接受。
    err_ = "snd_pcm_nonblock 设置失败";
    g_api.close(pcm_);
    pcm_ = nullptr;
    return false;
  }
  return true;
}

// 写超时（毫秒）。200ms ≈ 9 个 period，足够覆盖调度抖动，又能在卡死时快速返回。
static const int kWriteWaitMs = 200;
static const long long kWriteDeadlineMs = 1000;

int PcmOut::write(const int32_t *buf, size_t frames) {
  if (!pcm_) return -1;
  size_t done = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kWriteDeadlineMs);
  auto wait_for_space = [&]() -> int {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return g_api.wait(pcm_, static_cast<int>(rem > kWriteWaitMs ? kWriteWaitMs : (rem < 1 ? 1 : rem)));
  };
  while (done < frames) {
    if (std::chrono::steady_clock::now() >= deadline) {
      timeouts_++;
      return -2;
    }
    long w = g_api.writei(pcm_, buf + done * 2, frames - done);
    if (w == 0) {
      int wr = wait_for_space();
      if (wr <= 0) {
        if (wr < 0) err_ = g_api.strerror(wr);
        timeouts_++;
        return -2;
      }
      continue;
    }
    if (w < 0) {
      // EAGAIN：非阻塞写没有空位。等最多 200ms，超时即认为设备不再消费。
      // 注意 EAGAIN 绝不能交给 recover()（那会误解为 XRUN），也不计入 underrun。
      if (w == -EAGAIN) {
        int wr = wait_for_space();
        if (wr <= 0) {
          if (wr < 0) err_ = g_api.strerror(wr);
          timeouts_++;
          return -2;  // 本块丢弃，由调用方决定是否自愈
        }
        continue;
      }
      int rc = g_api.recover(pcm_, static_cast<int>(w), 0);
      if (rc < 0) {
        err_ = g_api.strerror(static_cast<int>(w));
        return static_cast<int>(w);
      }
      underruns_++;  // 走到这里说明发生了 -EPIPE（缓冲被抽空）并被 recover 回来
      continue;
    }
    done += static_cast<size_t>(w);
  }
  return 0;
}

// 丢弃未播数据并重新 prepare：用于停止和"停滞自愈"。
// 另一个线程调用时也能唤醒阻塞在 wait 里的写者（ALSA 的 drop 语义）。
int PcmOut::drop() {
  if (!pcm_) return -1;
  int rc = g_api.drop(pcm_);
  int rc2 = g_api.prepare(pcm_);
  return rc < 0 ? rc : rc2;
}

bool PcmOut::delay_frames(long *frames) {
  if (!pcm_ || !frames || !g_api.pcm_delay) return false;
  long d = 0;
  int rc = g_api.pcm_delay(pcm_, &d);
  if (rc < 0 || d < 0) return false;
  *frames = d;
  return true;
}

void PcmOut::drain() {
  if (pcm_) g_api.drain(pcm_);
}

void PcmOut::close() {
  if (pcm_) {
    g_api.close(pcm_);
    pcm_ = nullptr;
  }
}

void s32_to_s16(const int32_t *src, int16_t *dst, size_t samples) {
  for (size_t i = 0; i < samples; i++) {
    int32_t v = src[i] >> 16;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    dst[i] = static_cast<int16_t>(v);
  }
}

void extract_mono(const int32_t *src, int16_t *dst, size_t frames, unsigned channels, unsigned ch) {
  for (size_t i = 0; i < frames; i++) {
    int32_t v = src[i * channels + ch] >> 16;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    dst[i] = static_cast<int16_t>(v);
  }
}

}  // namespace audio
