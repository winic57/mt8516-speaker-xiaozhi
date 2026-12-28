// audio_bus.cpp —— 三路音频总线的实现
//
// 设计要点（都是踩过坑之后定的）
// 1) 三路各自有独立 ring，某一路满只丢本路最旧的，不牵连其它路。
// 2) 增益必须逐帧线性渐变（ramp），不能整块突变：S32 满量程从 1 跳到 0 是明显的
//    DC 阶跃，扬声器会"咔哒"一声。降 5ms / 升 200ms（值由调用方给）。
// 3) gain=0 时**照常出队**、样本乘 0。停止出队会让该路 ring 溢出、帧号停住，
//    恢复播放就得重新对齐 —— 那就退回"丢弃"方案了（见 v0.3 §4.2.3）。
// 4) 求和后必须 clamp：三路同时满量程相加会溢出 int32，不裁会变成刺耳的破音。
#include "audio_bus.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace audio_bus {
namespace {

// 溢出告警用的路名（与 Src 枚举顺序一致）
const char *const kSrcName[kSrcCount] = {"Voice", "Media", "Sendspin", "AirPlay", "BtAudio"};

long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// 单路环形缓冲（交织 S32）
struct Ring {
  std::vector<int32_t> buf;
  size_t cap = 0;   // 容量（帧）
  size_t head = 0;  // 读位置（帧）
  size_t used = 0;  // 已占用（帧）

  void init(size_t frames) {
    cap = frames ? frames : 1;
    buf.assign(cap * kCh, 0);
    head = 0;
    used = 0;
  }

  void push(const int32_t *src, size_t frames) {
    if (!src || frames == 0) return;
    // 一次塞进来的比容量还多：只保留最后 cap 帧
    if (frames >= cap) {
      src += (frames - cap) * kCh;
      frames = cap;
      head = 0;
      used = 0;
    }
    // 满了丢最旧
    if (used + frames > cap) {
      size_t drop = used + frames - cap;
      head = (head + drop) % cap;
      used -= drop;
    }
    size_t tail = (head + used) % cap;
    size_t first = cap - tail;
    if (first > frames) first = frames;
    std::memcpy(&buf[tail * kCh], src, first * kCh * sizeof(int32_t));
    if (frames > first) {
      std::memcpy(&buf[0], src + first * kCh, (frames - first) * kCh * sizeof(int32_t));
    }
    used += frames;
  }

  // 取最多 frames 帧到 dst，返回实际取到的帧数
  size_t pop(int32_t *dst, size_t frames) {
    size_t n = std::min(frames, used);
    if (n == 0) return 0;
    size_t first = cap - head;
    if (first > n) first = n;
    std::memcpy(dst, &buf[head * kCh], first * kCh * sizeof(int32_t));
    if (n > first) std::memcpy(dst + first * kCh, &buf[0], (n - first) * kCh * sizeof(int32_t));
    head = (head + n) % cap;
    used -= n;
    return n;
  }

  void clear() {
    head = 0;
    used = 0;
  }
};

// 逐帧线性增益
struct Gain {
  float target = 1.0f;
  float cur = 1.0f;
  float step = 0.0f;   // 每帧增量
  int remain = 0;      // 还剩多少帧到目标

  void set(float g, int ramp_ms) {
    if (g < 0.0f) g = 0.0f;
    if (g > 1.0f) g = 1.0f;
    target = g;
    int frames = static_cast<int>(static_cast<long long>(ramp_ms) * kRate / 1000);
    if (frames <= 0) {
      cur = g;
      step = 0.0f;
      remain = 0;
      return;
    }
    step = (g - cur) / static_cast<float>(frames);
    remain = frames;
  }

  // 取当前值并推进一帧（内联，热路径）
  inline float next() {
    float v = cur;
    if (remain > 0) {
      cur += step;
      if (--remain == 0) cur = target;
    }
    return v;
  }
};

std::mutex g_mu;
Ring g_ring[kSrcCount];
Gain g_gain[kSrcCount];       // 仲裁层（duck / 静音键）
Gain g_base[kSrcCount];       // 用户层（MA 音量），与仲裁层相乘
Gain g_device;                // 设备层（叮咚 12 档主音量），对所有路生效
uint64_t g_out_frame = 0;
bool g_inited = false;

// mix 的临时缓冲（单线程调用，静态即可，避免每块分配）
int32_t g_tmp[kSrcCount][2048 * kCh];

inline int32_t clamp_s32(double v) {
  // 用 long long 收一下，避免 double → int32 的未定义行为
  if (v > 2147483520.0) return 2147483520;   // 略小于 INT32_MAX，防止后续相加再溢出
  if (v < -2147483520.0) return -2147483520;
  return static_cast<int32_t>(v);
}

}  // namespace

// 无锁版本：只给已经持有 g_mu 的内部调用者用（std::mutex 不可重入，
// 在锁内再调带锁的 init() 会直接死锁 —— 单测第一条就撞上了）。
void init_locked(size_t voice_frames, size_t media_frames, size_t sendspin_frames,
                 size_t airplay_frames, size_t bt_frames) {
  g_ring[0].init(voice_frames);
  g_ring[1].init(media_frames);
  g_ring[2].init(sendspin_frames);
  g_ring[3].init(airplay_frames);
  g_ring[4].init(bt_frames);
  for (int i = 0; i < kSrcCount; i++) {
    g_gain[i].target = 1.0f;
    g_gain[i].cur = 1.0f;
    g_gain[i].step = 0.0f;
    g_gain[i].remain = 0;
    g_base[i].target = 1.0f;
    g_base[i].cur = 1.0f;
    g_base[i].step = 0.0f;
    g_base[i].remain = 0;
  }
  g_device.target = 1.0f;
  g_device.cur = 1.0f;
  g_device.step = 0.0f;
  g_device.remain = 0;
  g_out_frame = 0;
  g_inited = true;
}

void init_default_locked() {
  // ★ 容量必须明显大于 media.cpp 的流控阈值（1200ms），否则会频繁见底。
  //   第一版给 Media 只留 1.2s，与阈值撞在一起 → 实测 ALSA underrun（音乐断续）。
  //   原来单 ring 是 8 秒，三路拆开后各路互不牵连。
  // ★ Voice 必须放得下"整段推入的提示音"：prompt::play() 是把整个 WAV 一次性 push
  //   进来的（不分块），而 Ring::push 超容量时只保留最后 cap 帧 → 从头截断。
  //   v0.5.0 拆三路时按内存预算给了 Voice 1.5s（假设"Voice 都是小碎块"：对 HA 的
  //   TTS 流成立，对提示音不成立），于是 startup 1.97s / timer 6.74s 都被截得只剩尾巴
  //   （2026-11-02 用户报告"启动提示音只剩语音助手、定时只播一次"）。
  //   给 8s：最长提示音 6.74s 放得下，内存约 2.8MB（设备可用 190MB、进程占 24MB）。
  //   以后若有更长的提示音，push() 会打溢出告警，不再静默截断。
  init_locked(static_cast<size_t>(kRate) * 8,  // Voice    8.0s（提示音整段推入，要放得下最长一条）
              static_cast<size_t>(kRate) * 3,      // Media    3.0s（URL 音乐，要扛住 HTTP 抖动）
              // Sendspin 8.0s：服务器会一次性把客户端缓冲灌满（实测 lead 可达 2 秒），
              // 队列小了就得"限速读"，音频全堆在 socket 里，连时钟应答都被堵在后面
              // （实测 RTT 1.4~2.5s 全是我们自己造成的，有的设备因此拿不到可信基准）。
              // 设备内存余量 190MB、进程只占 24MB，8 秒缓冲（约 2.8MB）完全负担得起。
              static_cast<size_t>(kRate) * 8,
              // AirPlay：shairport pipe 后端持续实时写 FIFO，3 秒足以吸收调度抖动。
              static_cast<size_t>(kRate) * 3,
              // 蓝牙A2DP：原厂btservice实时解码经FIFO桥接，4秒吸收手机/调度突发。
              static_cast<size_t>(kRate) * 4);
}

void init(size_t voice_frames, size_t media_frames, size_t sendspin_frames,
          size_t airplay_frames, size_t bt_frames) {
  std::lock_guard<std::mutex> lk(g_mu);
  init_locked(voice_frames, media_frames, sendspin_frames, airplay_frames, bt_frames);
}

void init_default() {
  std::lock_guard<std::mutex> lk(g_mu);
  init_default_locked();
}

void push(Src s, const int32_t *pcm, size_t frames) {
  int i = static_cast<int>(s);
  if (i < 0 || i >= kSrcCount) return;
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_inited) init_default_locked();
  Ring &r = g_ring[i];
  // ★ 溢出告警。Ring::push 有两种丢数据：frames > cap 时"截掉开头"（整段推入的
  //   提示音就是这样被砍的），队列满时"丢掉最旧"。以前两种都静默，导致
  //   v0.5.0~v0.5.14 的"启动提示音只剩语音助手"查了很久。限流：每路每 5 秒最多一条。
  if (frames > r.cap || r.used + frames > r.cap) {
    static long long last_warn_ms[kSrcCount] = {0};
    long long now = now_ms();
    if (now - last_warn_ms[i] >= 5000) {
      last_warn_ms[i] = now;
      printf("[aout] warn: %s 推入 %zums，容量 %zums 已存 %zums → %s\n", kSrcName[i],
             frames * 1000 / kRate, r.cap * 1000 / kRate, r.used * 1000 / kRate,
             frames > r.cap ? "截掉开头（提示音会不完整）" : "丢掉最旧数据");
    }
  }
  r.push(pcm, frames);
}

void clear(Src s) {
  int i = static_cast<int>(s);
  if (i < 0 || i >= kSrcCount) return;
  std::lock_guard<std::mutex> lk(g_mu);
  g_ring[i].clear();
}

void clear_all() {
  std::lock_guard<std::mutex> lk(g_mu);
  for (int i = 0; i < kSrcCount; i++) g_ring[i].clear();
}

void set_gain(Src s, float g, int ramp_ms) {
  int i = static_cast<int>(s);
  if (i < 0 || i >= kSrcCount) return;
  std::lock_guard<std::mutex> lk(g_mu);
  g_gain[i].set(g, ramp_ms);
}

float gain_target(Src s) {
  int i = static_cast<int>(s);
  if (i < 0 || i >= kSrcCount) return 0.0f;
  std::lock_guard<std::mutex> lk(g_mu);
  return g_gain[i].target;
}

float gain_current(Src s) {
  int i = static_cast<int>(s);
  if (i < 0 || i >= kSrcCount) return 0.0f;
  std::lock_guard<std::mutex> lk(g_mu);
  return g_gain[i].cur;
}

void set_base_gain(Src s, float g, int ramp_ms) {
  int i = static_cast<int>(s);
  if (i < 0 || i >= kSrcCount) return;
  std::lock_guard<std::mutex> lk(g_mu);
  g_base[i].set(g, ramp_ms);
}

float base_gain_target(Src s) {
  int i = static_cast<int>(s);
  if (i < 0 || i >= kSrcCount) return 0.0f;
  std::lock_guard<std::mutex> lk(g_mu);
  return g_base[i].target;
}

float base_gain_current(Src s) {
  int i = static_cast<int>(s);
  if (i < 0 || i >= kSrcCount) return 0.0f;
  std::lock_guard<std::mutex> lk(g_mu);
  return g_base[i].cur;
}

void set_device_gain(float g, int ramp_ms) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_device.set(g, ramp_ms);
}

float device_gain_target() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_device.target;
}

float device_gain_current() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_device.cur;
}

size_t mix(int32_t *out, size_t frames) {
  if (!out || frames == 0) return 0;
  // 调用方（writer 线程）用的是 kChunkFrames=1024，这里给到 2048 的余量
  if (frames > 2048) frames = 2048;

  size_t got[kSrcCount] = {};
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_inited) init_default_locked();
    for (int i = 0; i < kSrcCount; i++) got[i] = g_ring[i].pop(g_tmp[i], frames);
  }

  // 所有路逐帧求和。即使某路 gain=0 也推进数据（pop 已出队），保持时间线连续。
  std::lock_guard<std::mutex> lk(g_mu);
  float cur[kSrcCount];
  bool ramp[kSrcCount];
  for (int i = 0; i < kSrcCount; i++) {
    cur[i] = g_gain[i].cur * g_base[i].cur;
    ramp[i] = g_gain[i].remain > 0 || g_base[i].remain > 0;
  }
  const bool ramp_d = g_device.remain > 0;
  for (size_t f = 0; f < frames; f++) {
    float cg[kSrcCount];
    for (int i = 0; i < kSrcCount; i++) {
      cg[i] = ramp[i] ? g_gain[i].next() * g_base[i].next() : cur[i];
    }
    const float dv = ramp_d ? g_device.next() : g_device.cur;
    for (int c = 0; c < kCh; c++) {
      double sum = 0.0;
      for (int i = 0; i < kSrcCount; i++) {
        if (f < got[i]) sum += static_cast<double>(g_tmp[i][f * kCh + c]) * cg[i] * dv;
      }
      out[f * kCh + c] = clamp_s32(sum);
    }
  }

  g_out_frame += frames;
  return frames;
}

size_t queued_frames(Src s) {
  int i = static_cast<int>(s);
  if (i < 0 || i >= kSrcCount) return 0;
  std::lock_guard<std::mutex> lk(g_mu);
  return g_ring[i].used;
}

size_t queued_ms(Src s) {
  return queued_frames(s) * 1000 / kRate;
}

size_t queued_frames_total() {
  std::lock_guard<std::mutex> lk(g_mu);
  size_t n = 0;
  for (int i = 0; i < kSrcCount; i++) n += g_ring[i].used;
  return n;
}

uint64_t out_frame() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_out_frame;
}

void reset() {
  std::lock_guard<std::mutex> lk(g_mu);
  for (int i = 0; i < kSrcCount; i++) {
    g_ring[i].clear();
    g_gain[i].target = 1.0f;
    g_gain[i].cur = 1.0f;
    g_gain[i].step = 0.0f;
    g_gain[i].remain = 0;
    g_base[i].target = 1.0f;
    g_base[i].cur = 1.0f;
    g_base[i].step = 0.0f;
    g_base[i].remain = 0;
  }
  g_device.target = 1.0f;
  g_device.cur = 1.0f;
  g_device.step = 0.0f;
  g_device.remain = 0;
  g_out_frame = 0;
}

}  // namespace audio_bus
