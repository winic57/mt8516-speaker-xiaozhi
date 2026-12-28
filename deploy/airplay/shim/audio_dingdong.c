// audio_dingdong.c —— shairport-sync 自定义输出后端：把 PCM 写入叮咚宿主的 FIFO，
// 并通过共享内存提供 delay()/flush()/stats()，使其完整参与 AirPlay 2 同步闭环：
//   - delay(): 叮咚下游（160ms预缓冲 + audio_bus AirPlay路 + ALSA未播）真实排队帧数
//   - flush(): 通知叮咚立即清空预缓冲/AirPlay路/FIFO，再等 ack（修暂停/切歌延迟）
//   - stats(): 输出帧计数 + 测量时刻（让 Output FPS / Av Sync Error 有真值）
// 输出格式固定 S32_LE / 44100 / 2ch（与叮咚 xz_airplay 读端一致，无重采样前瞻）。
#include "audio.h"
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "airplay_sync.h"

static const char *kDefaultFifo = "/tmp/xz-airplay-unified/airplay.pcm";
static const char *kDefaultShm = "/tmp/xz-airplay-unified/airplay_state.shm";
static char g_fifo_name[256] = "";
static char g_shm_name[256] = "";
static int g_fd = -1;
static dingdong_airplay_shm_t *g_shm = NULL;
static unsigned int g_bytes_per_frame = 8;
static uint64_t g_frames_sent = 0;
static int g_break_flag = 0;

static uint64_t mono_ns(clockid_t clk) {
  struct timespec ts;
  if (clock_gettime(clk, &ts) != 0) return 0;
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void open_shm(void) {
  if (g_shm) return;
  int fd = open(g_shm_name, O_RDWR);
  if (fd < 0) {
    debug(1, "dingdong: cannot open shm \"%s\": %s", g_shm_name, strerror(errno));
    return;
  }
  void *p = mmap(NULL, DINGDONG_AP_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED) {
    debug(1, "dingdong: mmap shm failed: %s", strerror(errno));
    return;
  }
  g_shm = (dingdong_airplay_shm_t *)p;
  debug(1, "dingdong: shm attached \"%s\" magic=0x%08x", g_shm_name, g_shm->magic);
}

static void close_fd(void) {
  if (g_fd >= 0) {
    close(g_fd);
    g_fd = -1;
  }
}

static int open_fifo(void) {
  if (g_fd >= 0) return 0;
  int fd = open(g_fifo_name, O_WRONLY | O_NONBLOCK);
  if (fd < 0) {
    if (errno != ENXIO)
      debug(1, "dingdong: open fifo \"%s\" failed: %s", g_fifo_name, strerror(errno));
    return -1;
  }
  int flags = fcntl(fd, F_GETFL);
  if (flags >= 0) fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  g_fd = fd;
  return 0;
}

// 读取 {stamp, delay} 快照（seqlock；写端每 5ms 左右更新一次）
static int read_snapshot(uint64_t *stamp_raw_ns, uint64_t *delay_frames) {
  if (!g_shm) return -1;
  for (int i = 0; i < 8; i++) {
    uint32_t s1 = g_shm->seq;
    if (s1 & 1u) {
      usleep(50);
      continue;
    }
    __sync_synchronize();
    uint64_t st = g_shm->stamp_raw_ns;
    uint64_t d = g_shm->delay_frames;
    __sync_synchronize();
    uint32_t s2 = g_shm->seq;
    if (s1 == s2) {
      *stamp_raw_ns = st;
      *delay_frames = d;
      return 0;
    }
  }
  return -1;
}

// 当前下游剩余延迟（44100 帧域）；失败返回 -1
static long current_delay_frames(void) {
  uint64_t stamp = 0, d44 = 0;
  if (read_snapshot(&stamp, &d44) != 0) return -1;
  if (stamp == 0) return 0;
  uint64_t now = mono_ns(CLOCK_MONOTONIC_RAW);
  if (now > stamp) {
    uint64_t elapsed = now - stamp;
    if (elapsed > 1000000000ull) elapsed = 1000000000ull;  // sanity 1s
    uint64_t dec = elapsed * 44100ull / 1000000000ull;
    if (dec >= d44)
      d44 = 0;
    else
      d44 -= dec;
  }
  return (long)d44;
}

static int init(int argc, char **argv) {
  const char *str = NULL;
  // 160ms预缓冲 + audio_bus/ALSA，稳态约300ms；实际值由delay()持续反馈。
  config.audio_backend_buffer_desired_length = 0.3;
  config.audio_backend_latency_offset = 0;
  parse_audio_options("dingdong", (1 << SPS_FORMAT_S32_LE), (1 << SPS_RATE_44100), (1 << 2));
  if (config.cfg != NULL) {
    if (config_lookup_non_empty_string(config.cfg, "dingdong.fifo_name", &str)) {
      snprintf(g_fifo_name, sizeof(g_fifo_name), "%s", str);
    }
    if (config_lookup_non_empty_string(config.cfg, "dingdong.shm_name", &str)) {
      snprintf(g_shm_name, sizeof(g_shm_name), "%s", str);
    }
  }
  if (g_fifo_name[0] == 0) snprintf(g_fifo_name, sizeof(g_fifo_name), "%s", kDefaultFifo);
  if (g_shm_name[0] == 0) snprintf(g_shm_name, sizeof(g_shm_name), "%s", kDefaultShm);
  (void)argc;
  (void)argv;
  debug(1, "dingdong: backend init fifo=\"%s\" shm=\"%s\"", g_fifo_name, g_shm_name);
  return 0;
}

static void deinit(void) {
  close_fd();
  if (g_shm) {
    munmap(g_shm, DINGDONG_AP_SHM_SIZE);
    g_shm = NULL;
  }
}

static void help(void) {
  printf("    The \"dingdong\" backend writes S32_LE/44100/2ch PCM to a FIFO and provides "
         "delay/flush/stats via a shared-memory block with the dingdong host.\n");
}

static int prepare(void) {
  open_shm();
  open_fifo();
  g_frames_sent = 0;
  g_break_flag = 0;
  if (g_shm) g_shm->active = 1;
  return 0;
}

static int32_t get_configuration(unsigned int channels, unsigned int rate, unsigned int format) {
  return search_for_suitable_configuration(channels, rate, format, NULL);
}

static int configure(int32_t requested_encoded_format, char **channel_map) {
  int response = 0;
  unsigned int bytes_per_sample =
      sps_format_sample_size(FORMAT_FROM_ENCODED_FORMAT(requested_encoded_format));
  if (bytes_per_sample == 0) {
    debug(1, "dingdong: unknown output format.");
    bytes_per_sample = 4;
    response = EINVAL;
  }
  g_bytes_per_frame = bytes_per_sample * CHANNELS_FROM_ENCODED_FORMAT(requested_encoded_format);
  if (channel_map) *channel_map = NULL;
  return response;
}

static int play(void *buf, int samples, __attribute__((unused)) int sample_type,
                __attribute__((unused)) uint32_t timestamp,
                __attribute__((unused)) uint64_t playtime) {
  if (samples <= 0 || buf == NULL) return 0;
  if (g_fd < 0 && open_fifo() != 0) return 0;
  size_t total = (size_t)samples * g_bytes_per_frame;
  const char *p = (const char *)buf;
  while (total > 0) {
    ssize_t n = write(g_fd, p, total);
    if (n > 0) {
      p += n;
      total -= (size_t)n;
      continue;
    }
    if (n < 0 && (errno == EINTR)) continue;
    if (n < 0 && errno == EPIPE) {  // 读端不在（xiaozhi 重启中）：关掉，下次重开
      close_fd();
      return 0;
    }
    debug(1, "dingdong: write fifo failed: %s", strerror(errno));
    close_fd();
    return 0;
  }
  g_frames_sent += (uint64_t)samples;
  if (g_shm) g_shm->in_bytes_written += (uint64_t)samples * g_bytes_per_frame;
  return 0;
}

static void flush(void) {
  open_shm();
  long flushed = current_delay_frames();
  if (flushed < 0) flushed = 0;
  if (g_shm) {
    uint32_t e = g_shm->flush_epoch + 1;
    if (e == 0) e = 1;
    __sync_synchronize();
    g_shm->flush_epoch = e;
    // 等 xiaozhi 清完下游（最多 200ms）
    uint64_t t0 = mono_ns(CLOCK_MONOTONIC_RAW);
    while (g_shm->ack_epoch != e) {
      uint64_t now = mono_ns(CLOCK_MONOTONIC_RAW);
      if (now - t0 > 200000000ull) break;
      usleep(1000);
    }
  }
  if ((uint64_t)flushed <= g_frames_sent)
    g_frames_sent -= (uint64_t)flushed;
  else
    g_frames_sent = 0;
  g_break_flag = 1;
  debug(1, "dingdong: flush (discard %ld frames, sent now %llu)", flushed,
        (unsigned long long)g_frames_sent);
}

static void stop(void) {
  flush();
  close_fd();
  if (g_shm) g_shm->active = 0;
}

static int is_running(void) { return 0; }

static int delay(long *the_delay) {
  open_shm();
  long d = current_delay_frames();
  if (d < 0) d = 0;
  if (the_delay) *the_delay = d;
  return 0;
}

static int stats(uint64_t *raw_measurement_time, uint64_t *corrected_measurement_time,
                 uint64_t *the_delay, uint64_t *frames_sent_to_dac) {
  open_shm();
  long d = current_delay_frames();
  if (d < 0) d = 0;
  if (raw_measurement_time) *raw_measurement_time = mono_ns(CLOCK_MONOTONIC_RAW);
  if (corrected_measurement_time) *corrected_measurement_time = mono_ns(CLOCK_MONOTONIC);
  if (the_delay) *the_delay = (uint64_t)d;
  if (frames_sent_to_dac) *frames_sent_to_dac = g_frames_sent;
  int ret = g_break_flag;
  g_break_flag = 0;
  return ret;
}

audio_output audio_dingdong = {.name = "dingdong",
                           .help = &help,
                           .init = &init,
                           .deinit = &deinit,
                           .prepare = &prepare,
                           .get_configuration = &get_configuration,
                           .configure = &configure,
                           .stop = &stop,
                           .is_running = &is_running,
                           .flush = &flush,
                           .delay = &delay,
                           .stats = &stats,
                           .play = &play,
                           .volume = NULL,
                           .parameters = NULL,
                           .mute = NULL};
