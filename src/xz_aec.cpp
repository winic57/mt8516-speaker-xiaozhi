// xz_aec.cpp —— DTLN-aec 两级模型推理（TFLM + NEON）
#include "xz_aec.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/schema/schema_generated.h"
#include "xz_log.h"

namespace aec {
namespace {

constexpr int kFFT = 512;
constexpr int kBins = kFFT / 2 + 1;    // 257
constexpr int kShift = 128;            // 8ms @16k
constexpr int kDelay = kFFT - kShift;  // 384

// ---------- radix-2 FFT ----------
void fft(float *re, float *im, int n, bool inverse) {
  for (int i = 1, j = 0; i < n; i++) {
    int bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
  }
  for (int len = 2; len <= n; len <<= 1) {
    const double ang = 2 * M_PI / len * (inverse ? 1 : -1);
    const float wr = static_cast<float>(std::cos(ang));
    const float wi = static_cast<float>(std::sin(ang));
    for (int i = 0; i < n; i += len) {
      float cr = 1, ci = 0;
      for (int k = 0; k < len / 2; k++) {
        const float ur = re[i + k], ui = im[i + k];
        const float vr = re[i + k + len / 2] * cr - im[i + k + len / 2] * ci;
        const float vi = re[i + k + len / 2] * ci + im[i + k + len / 2] * cr;
        re[i + k] = ur + vr;
        im[i + k] = ui + vi;
        re[i + k + len / 2] = ur - vr;
        im[i + k + len / 2] = ui - vi;
        const float ncr = cr * wr - ci * wi;
        ci = cr * wi + ci * wr;
        cr = ncr;
      }
    }
  }
  if (inverse) {
    for (int i = 0; i < n; i++) { re[i] /= n; im[i] /= n; }
  }
}

void rfft512(const float *x, float *re, float *im) {
  float br[kFFT], bi[kFFT];
  for (int i = 0; i < kFFT; i++) { br[i] = x[i]; bi[i] = 0; }
  fft(br, bi, kFFT, false);
  for (int i = 0; i < kBins; i++) { re[i] = br[i]; im[i] = bi[i]; }
}

void irfft512(const float *re, const float *im, float *out) {
  float br[kFFT], bi[kFFT];
  br[0] = re[0]; bi[0] = 0;
  br[kBins - 1] = re[kBins - 1]; bi[kBins - 1] = 0;
  for (int i = 1; i < kBins - 1; i++) {
    br[i] = re[i]; bi[i] = im[i];
    br[kFFT - i] = re[i]; bi[kFFT - i] = -im[i];
  }
  fft(br, bi, kFFT, true);
  for (int i = 0; i < kFFT; i++) out[i] = br[i];
}

struct Net {
  tflite::MicroMutableOpResolver<20> resolver;
  std::vector<uint8_t> model_buf;
  std::vector<uint8_t> arena;
  const tflite::Model *model = nullptr;
  tflite::MicroInterpreter *interp = nullptr;

  bool load(const char *path, size_t arena_bytes) {
    FILE *f = std::fopen(path, "rb");
    if (f == nullptr) {
      xz_log::warn("aec: 打开模型失败 %s", path);
      return false;
    }
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    model_buf.resize(static_cast<size_t>(sz));
    const bool ok = std::fread(model_buf.data(), 1, model_buf.size(), f) == model_buf.size();
    std::fclose(f);
    if (!ok) {
      xz_log::warn("aec: 读模型失败 %s", path);
      return false;
    }
    model = tflite::GetModel(model_buf.data());
    if (model->version() != TFLITE_SCHEMA_VERSION) {
      xz_log::warn("aec: schema 不匹配 %d != %d", model->version(), TFLITE_SCHEMA_VERSION);
      return false;
    }
    arena.resize(arena_bytes);
    interp = new tflite::MicroInterpreter(model, resolver, arena.data(), arena.size());
    if (interp->AllocateTensors() != kTfLiteOk) {
      xz_log::warn("aec: AllocateTensors 失败 %s", path);
      return false;
    }
    return true;
  }

  void add_ops() {
    resolver.AddFullyConnected();
    resolver.AddConv2D();
    resolver.AddAdd();
    resolver.AddMul();
    resolver.AddSub();
    resolver.AddLog();
    resolver.AddRsqrt();
    resolver.AddMean();
    resolver.AddStridedSlice();
    resolver.AddSplit();
    resolver.AddConcatenation();
    resolver.AddPack();
    resolver.AddUnpack();
    resolver.AddReshape();
    resolver.AddTanh();
    resolver.AddLogistic();
    resolver.AddSquare();
    resolver.AddSquaredDifference();
  }
};

// ---------- 线性 AEC（NLMS，L=512）----------
// 作用：先把回声压掉 ~13 dB，让后面的神经网络只需处理残余。
// 实测：单独第一级 22.8 dB / 双讲 SIR +5；线性+第一级 30.7 dB / SIR +13。
constexpr int kTaps = 512;
// 近端语音判据（供本地打断使用）：块级 ratio = ypow / (ypow + epow)。
// 纯回声收敛后 y≈mic、e≈0 → ratio→1；近端有人说话时 e 含人声 → ratio 显著下降。
// -1 表示本块无效（冷启动 / 参考能量不足），调用方不得据此判断。
// 为什么不用 rms：设备实测 AEC 后残余回声 rms 可达 888，真插话 1077，只差 2 dB，
// 绝对阈值在物理上不可分（0.7.6 日志：回声 888 触发打断、人声 1263 也触发）。
float g_near_ratio = -1.f;
// 诊断计数：滤波器复位次数 / 权重限幅次数。由 take_reset_count() 每 5 秒取走并清零。
// 复位次数是判断"参数在真实语音上是否稳定"的直接指标：
//   修复前实测 374 次/20 秒（每 160ms 一次，滤波器永远学不会），修复后 2 次。
std::atomic<int> g_reset_count{0};
std::atomic<int> g_weight_clamps{0};
// 保护跨线程读取的能量/基线统计；只覆盖诊断字段，不改变滤波算法。
std::mutex g_stats_mu;
// 一次 process() 调用（= 一个 60ms 帧 = 7.5 个 128 块）内的最小值。
// 单块 ratio 抖动大，用整帧最小值才能反映"这 60ms 里有没有近端语音"。
float g_batch_ratio_min = 1.f;
int g_batch_ratio_n = 0;
struct LinearAec {
  float w[kTaps];
  float hist[kTaps + kShift];   // 前 kTaps 是历史，后 kShift 是本块
  float energy = 1e-6f;
  // 步长 0.03：原 0.05 在平稳白噪上没问题，但在语音（大量弱音节）上会发散。
  // 设备真实录音离线复现（播真人语音 20 秒）：
  //   mu=0.05 + e2下限1e-4 → reset 374 次，线性 ERLE +3.2 dB
  //   mu=0.03 + e2下限1e-2 → reset 2 次，线性 ERLE +17.3 dB（+NN 35.9 dB）
  // 白噪对照从 16.7 降到 15.8，代价可接受；换来语音上不再发散。
  float mu = 0.03f;
  int warmup_ = 0;   // 冷启动块计数（前 2 秒不做双讲冻结）
  int blocks_since_reset = 0;   // 复位后跑过多少块：重新收敛期内不判发散
  void reset() {
    std::memset(w, 0, sizeof(w));
    std::memset(hist, 0, sizeof(hist));
    energy = 1e-6f;
    warmup_ = 0;
    blocks_since_reset = 0;
    g_reset_count.fetch_add(1, std::memory_order_relaxed);
  }
  // 自检：权重一旦出现非有限值立即复位，避免污染输出
  bool healthy() const {
    for (int i = 0; i < kTaps; i++) {
      if (!(w[i] == w[i]) || w[i] > 1e6f || w[i] < -1e6f) return false;
    }
    return true;
  }
  // 处理一块：ref/mic 各 kShift 个样本，输出写入 out
  //
  // 两遍式块 NLMS + 双讲检测（2026-12-03 修复）：
  // 第一版逐样本更新且无 DTD，实测用户一说话滤波就发散（ERLE 30→7 dB），
  // 因为近端语音被当成"没消干净的回声"参与了自适应。
  // 现在按块统计回声估计能量与误差能量，派生出块级步长：
  //   回声占优（没有近端语音）→ 步长≈mu，正常收敛
  //   误差占优（有人说话）    → 步长压到 2%，近似冻结，避免被语音带偏
  void process_block(const float *ref, const float *mic, float *out) {
    blocks_since_reset++;
    std::memmove(hist, hist + kShift, kTaps * sizeof(float));
    for (int i = 0; i < kShift; i++) hist[kTaps + i] = ref[i];

    // 第一遍：算回声估计与误差，累计能量
    float ybuf[kShift];
    float e2buf[kShift];   // 逐样本窗口能量（Bug 修复：原来第二遍只有最后一个值）
    float ypow = 0.f, epow = 0.f;
    float e2_last_raw = 0.f;   // 最后样本的真实窗口能量，用于判断"有没有参考信号"
    for (int i = 0; i < kShift; i++) {
      const float *win = hist + i;
      // 每样本精确重算窗口能量。
      // 曾经用增量（e2 += add² - sub²），float 累积漂移会把它拖到 0 或负数，
      // 除以 (e2+1e-6) 直接把滤波器炸成 NaN（实测 ERLE=nan）。
      // 512 次乘加 × 128 样本 = 65K/块，相对整块开销可忽略，值得换稳定。
      float e2_raw = 0.f;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      // 与上方回声估计相同的NEON点积：每块省约65K次标量乘加的窗口能量部分。
      // 只改变浮点归约顺序；归一化分母仍钳位到>=1e-2，不改变NLMS更新公式。
      float32x4_t e0 = vdupq_n_f32(0.f), e1 = e0, e2 = e0, e3 = e0;
      int ej = 0;
      for (; ej + 15 < kTaps; ej += 16) {
        e0 = vfmaq_f32(e0, vld1q_f32(win + ej), vld1q_f32(win + ej));
        e1 = vfmaq_f32(e1, vld1q_f32(win + ej + 4), vld1q_f32(win + ej + 4));
        e2 = vfmaq_f32(e2, vld1q_f32(win + ej + 8), vld1q_f32(win + ej + 8));
        e3 = vfmaq_f32(e3, vld1q_f32(win + ej + 12), vld1q_f32(win + ej + 12));
      }
      e2_raw = vaddvq_f32(vaddq_f32(vaddq_f32(e0, e1), vaddq_f32(e2, e3)));
      for (; ej < kTaps; ej++) e2_raw += win[ej] * win[ej];
#else
      for (int j = 0; j < kTaps; j++) e2_raw += win[j] * win[j];
#endif
      // 归一化下限 1e-2（原 1e-4）。原因有实测：
      //   语音有大量弱音节/静音窗口，e2≈1e-4 时 g = mu*e/e2 被放大上万倍，
      //   权重爆掉 → 发散保护每 160ms 复位一次，滤波器永远学不会。
      //   设备真实录音（播真人语音 20 秒）离线复现：
      //     1e-4 → reset 374 次，线性 ERLE 3.2 dB
      //     1e-2 → reset   2 次，线性 ERLE 17.3 dB（+NN 35.9 dB）
      e2buf[i] = e2_raw > 1e-2f ? e2_raw : 1e-2f;
      if (i == kShift - 1) e2_last_raw = e2_raw;
      float y = 0.f;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      float32x4_t a0 = vdupq_n_f32(0.f), a1 = a0, a2 = a0, a3 = a0;
      int j = 0;
      for (; j + 15 < kTaps; j += 16) {
        a0 = vfmaq_f32(a0, vld1q_f32(win + j), vld1q_f32(w + j));
        a1 = vfmaq_f32(a1, vld1q_f32(win + j + 4), vld1q_f32(w + j + 4));
        a2 = vfmaq_f32(a2, vld1q_f32(win + j + 8), vld1q_f32(w + j + 8));
        a3 = vfmaq_f32(a3, vld1q_f32(win + j + 12), vld1q_f32(w + j + 12));
      }
      y = vaddvq_f32(vaddq_f32(vaddq_f32(a0, a1), vaddq_f32(a2, a3)));
      for (; j < kTaps; j++) y += win[j] * w[j];
#else
      for (int j = 0; j < kTaps; j++) y += win[j] * w[j];
#endif
      ybuf[i] = y;
      const float err = mic[i] - y;
      out[i] = err;
      ypow += y * y;
      epow += err * err;
    }

    // 双讲判据：误差能量显著高于回声估计能量 → 有人在说话，按 ratio 缩放步长
    // 冷启动保护：刚开始跑时回声估计 y≈0，DTD 会误判"有人说话"把步长压死，
    // 导致永远收敛不了（实测 ERLE 停在 15 dB 就是这个原因）。
    // 前 250 块（2 秒）用全步长抢收敛，之后再启用双讲冻结。
    // 参考能量不足时冻结自适应：ref 无信号就没有回声可消，更新只会引入噪声。
    // 判断必须用"原始窗口能量"：e2buf 已被 1e-2 下限钳位，拿它判断恒成立。
    // 阈值 1e-2 ≈ 参考 RMS -47 dBFS（sqrt(1e-2/512)），低于此认为没有回声。
    if (e2_last_raw < 1e-2f) {
      g_near_ratio = -1.f;   // 没有参考能量：本块 ratio 无意义
      return;   // 只输出误差，不更新权重
    }

    float mu_eff = mu;
    if (warmup_ < 250) {
      warmup_++;
      g_near_ratio = -1.f;   // 冷启动期 y≈0，ratio 必然偏低，不能当近端判据
    } else {
      const float ratio = ypow / (ypow + epow + 1e-9f);
      g_near_ratio = ratio;
      if (ratio < g_batch_ratio_min) g_batch_ratio_min = ratio;
      g_batch_ratio_n++;
      if (ratio < 1.f) mu_eff = mu * ratio;
      // 强双讲（ratio < 0.1）时完全冻结：近端语音占绝对优势，任何更新都是在
      // 拿用户的声音去拟合回声路径。原来的 2% 下限在长双讲下会累积漂移，
      // 是"用户一说话权重就被带偏、随后判发散"的来源之一。
      // 纯回声段 ratio ≈ 1，正常学习不受影响。
      if (ratio < 0.1f) mu_eff = 0.f;
    }

    // 第二遍：用统一步长更新权重
    for (int i = 0; i < kShift; i++) {
      const float *win = hist + i;
      float g = mu_eff * (mic[i] - ybuf[i]) / e2buf[i];
      if (!(g == g) || !(g > -1e3f && g < 1e3f)) g = 0.f;   // NaN/异常步长直接不动
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
      const float32x4_t gv = vdupq_n_f32(g);
      for (int j = 0; j < kTaps; j += 4) {
        vst1q_f32(w + j, vfmaq_f32(vld1q_f32(w + j), gv, vld1q_f32(win + j)));
      }
#else
      for (int j = 0; j < kTaps; j++) w[j] += g * win[j];
#endif
    }

    // 权重限幅：块末检查一次最大绝对值，超限才整体钳位。
    // 正常收敛时 |w| 远小于 1（离线验证限幅 1.0/2.0 与不限幅结果完全相同），
    // 这里只作安全网：防止某次异常更新把权重推到几十，靠发散保护兜底太晚。
    float wmax = 0.f;
    for (int j = 0; j < kTaps; j++) {
      const float a = w[j] < 0.f ? -w[j] : w[j];
      if (a > wmax) wmax = a;
    }
    if (wmax > 2.f) {
      for (int j = 0; j < kTaps; j++) {
        if (w[j] > 2.f) w[j] = 2.f;
        else if (w[j] < -2.f) w[j] = -2.f;
      }
      g_weight_clamps.fetch_add(1, std::memory_order_relaxed);
    }
  }
  // 唯一暖机计数：只在参考能量足够的有效块递增，reset()归零。
  bool warming_up() const { return warmup_ < 250; }
};
LinearAec g_linear;

// 实测统计：进 AEC 的能量 vs 出 AEC 的能量（只在播放期间累计）
double g_in_energy = 0.0;
double g_out_energy = 0.0;
// 双讲估算：按输出能量基线把块分成"只有残余回声"和"有人说话"两类
double g_out_silent = 0.0;
double g_out_speech = 0.0;
double g_out_base = 0.0;   // 输出块的滑动基线（安静段）

bool g_ready = false;
std::atomic<long> g_last_us{0};
Net g_net1, g_net2;

// AEC热路径窗口统计。写端只有encode线程；取/偷看使用原子读改写，避免心跳与状态接口竞态。
// 每块正常预算8ms；250us桶覆盖0..15999us，最后一桶为>=16000us。
constexpr long kUsBucketWidth = 250;
constexpr size_t kUsFineBuckets = 64;
constexpr size_t kUsBuckets = kUsFineBuckets + 1;
std::array<std::atomic<uint64_t>, kUsBuckets> g_us_hist{};
std::atomic<uint64_t> g_stat_blocks{0}, g_stat_sum_us{0}, g_stat_max_us{0};
std::atomic<uint64_t> g_over4ms{0}, g_over6ms{0}, g_over8ms{0};
std::atomic<uint64_t> g_nn_runs{0}, g_nn_skips{0}, g_nn_fail{0};

void record_block_us(long us) {
  if (us < 0) us = 0;
  g_last_us.store(us, std::memory_order_relaxed);
  g_stat_blocks.fetch_add(1, std::memory_order_relaxed);
  g_stat_sum_us.fetch_add(static_cast<uint64_t>(us), std::memory_order_relaxed);
  uint64_t prev = g_stat_max_us.load(std::memory_order_relaxed);
  while (static_cast<uint64_t>(us) > prev &&
         !g_stat_max_us.compare_exchange_weak(prev, static_cast<uint64_t>(us),
                                              std::memory_order_relaxed))
    ;
  if (us > 4000) g_over4ms.fetch_add(1, std::memory_order_relaxed);
  if (us > 6000) g_over6ms.fetch_add(1, std::memory_order_relaxed);
  if (us > 8000) g_over8ms.fetch_add(1, std::memory_order_relaxed);
  size_t bucket = static_cast<size_t>(us / kUsBucketWidth);
  if (bucket >= kUsBuckets) bucket = kUsBuckets - 1;
  g_us_hist[bucket].fetch_add(1, std::memory_order_relaxed);
}

template <bool Reset>
BlockStats read_block_stats() {
  auto take = [](std::atomic<uint64_t> &v) -> uint64_t {
    return Reset ? v.exchange(0, std::memory_order_relaxed) : v.load(std::memory_order_relaxed);
  };
  uint64_t hist[kUsBuckets];
  for (size_t i = 0; i < kUsBuckets; ++i) hist[i] = take(g_us_hist[i]);
  BlockStats s;
  s.blocks = take(g_stat_blocks);
  const uint64_t sum = take(g_stat_sum_us);
  s.max_us = take(g_stat_max_us);
  s.over4ms = take(g_over4ms);
  s.over6ms = take(g_over6ms);
  s.over8ms = take(g_over8ms);
  s.nn_runs = take(g_nn_runs);
  s.nn_skips = take(g_nn_skips);
  s.nn_fail = take(g_nn_fail);
  s.avg_us = s.blocks ? sum / s.blocks : 0;
  uint64_t stride = 0;
  for (size_t i = 0; i < kUsBuckets; ++i) stride += hist[i];
  // 95分位保守上界；并发偷看时hist与blocks可能相差边界样本，以实际累计数兜底。
  const uint64_t target = (stride * 95 + 99) / 100;
  uint64_t acc = 0;
  for (size_t i = 0; i < kUsBuckets; ++i) {
    acc += hist[i];
    if (acc >= target && target > 0) {
      s.p95_us = (i == kUsBuckets - 1) ? s.max_us
                                       : static_cast<uint64_t>((i + 1) * kUsBucketWidth - 1);
      break;
    }
  }
  return s;
}

// 张量缓存（init 时定位一次，避免每帧查）
TfLiteTensor *g_i1_mic = nullptr, *g_i1_ref = nullptr, *g_i1_state = nullptr;
TfLiteTensor *g_o1_mask = nullptr, *g_o1_state = nullptr;
TfLiteTensor *g_i2_est = nullptr, *g_i2_ref = nullptr, *g_i2_state = nullptr;
TfLiteTensor *g_o2_out = nullptr, *g_o2_state = nullptr;

// 运行状态
float g_win_mic[kFFT];
float g_win_ref[kFFT];
float g_out_acc[kFFT];
int16_t g_blk_mic[kShift];
int16_t g_blk_ref[kShift];
int g_pend = 0;
int16_t g_fifo[kDelay];   // 输出延迟队列（对齐 384 样本）
int g_fifo_pos = 0;
float g_mre[kBins], g_mim[kBins], g_lre[kBins], g_lim[kBins];

inline int16_t fifo_pop() {
  const int16_t v = g_fifo[g_fifo_pos];
  g_fifo[g_fifo_pos] = 0;
  g_fifo_pos = (g_fifo_pos + 1) % kDelay;
  return v;
}

void run_block() {
  std::lock_guard<std::mutex> stats_lk(g_stats_mu);
  // 1) 线性 AEC（float 域，128 样本）
  float ref_f[kShift], mic_f[kShift], lin_f[kShift];
  for (int i = 0; i < kShift; i++) {
    ref_f[i] = static_cast<float>(g_blk_ref[i]) / 32768.0f;
    mic_f[i] = static_cast<float>(g_blk_mic[i]) / 32768.0f;
    g_in_energy += static_cast<double>(mic_f[i]) * mic_f[i];
  }

  // 参考能量 + "突增"检测（2026-12-05）。
  // 实测（002，06:17:17-19）：ch7 从 11 跳到 1952（177 倍）后立刻被判发散 3 次。
  // 那不是真发散，是"回声突然出现、权重还没跟上"的瞬态：
  // 此时 y≈0，输出≈输入，比值轻易冲过 2.25。
  // 处理：从静音（rms<91，归一化能量<1e-4）突增 8 倍以上，视为句子/播放起始，
  // 接下来 4 块（约 32ms）不判发散，给滤波器适应时间。
  double ref_e = 0.0;
  for (int i = 0; i < kShift; i++) ref_e += static_cast<double>(ref_f[i]) * ref_f[i];
  static double prev_ref_e = 0.0;
  static int ref_jump_cool = 0;
  if (ref_jump_cool > 0) {
    ref_jump_cool--;
  } else if (ref_e > prev_ref_e * 8.0 && prev_ref_e < 1e-4) {
    ref_jump_cool = 3;
  }
  prev_ref_e = ref_e;

  // 注意：参考静音的判断已移到线性 AEC 之后（见下方）。
  // 原因（2026-12-04）：原来在算完能量就 return，线性 AEC 也不执行，
  // 句间 200~500ms 静音时滤波器与窗都停住，恢复时窗是"半零半信号"，
  // 实测反复触发 发散（230%~1118%）。线性必须无条件跑，只跳过 NN。
  // 发散保护：线性输出若比输入还大（放大而非消除），说明滤波器在发散。
  // 实测过：启动瞬态时输出被放大到削顶，10 秒满幅噪声送给服务端，打断全废。
  // 判定用能量比，超过 1.5 倍立即复位并旁路本块（宁可这次不消回声）。
  double e_in = 0.0, e_out = 0.0;
  for (int i = 0; i < kShift; i++) {
    e_in += static_cast<double>(mic_f[i]) * mic_f[i];
  }
  g_linear.process_block(ref_f, mic_f, lin_f);
  for (int i = 0; i < kShift; i++) {
    e_out += static_cast<double>(lin_f[i]) * lin_f[i];
  }
  if (e_out > e_in * 2.25 && e_in > 1e-6) {   // 输出能量 > 2.25×输入 → 疑似发散
    // "误差变大"有四种原因，只有第一种该复位：
    //   a) 滤波器真发散（权重爆掉）→ 必须复位；
    //   b) 用户正在说话，近端语音进了误差 → 正常，复位会毁掉收敛；
    //   c) 刚复位、正在重新收敛 → e_out 天然偏大，此时判必然误判；
    //   d) TTS 句子/播放起始，回声突然出现、权重还没跟上 → 单块瞬态。
    // 实测（002，06:17:17-19）：ch7 从 11 跳到 1952 后连环复位 3 次
    // （360%→915%→257%），期间 ratio 全是 -1、上传的是旁路的原始回声，
    // 直接导致服务端 ASR 只识别出"点号哎"。
    const bool ratio_valid = (g_near_ratio >= 0.f);          // -1 = 判据不可用
    const bool near_end = ratio_valid && g_near_ratio < 0.5f; // b) 双讲
    const bool cooling = (ref_jump_cool > 0) ||               // d) 起始瞬态
                         (g_linear.blocks_since_reset <= 100);  // c) 复位后 0.8 秒
    static int diverge_run = 0;
    if (!ratio_valid || near_end || cooling) {
      diverge_run = 0;
    } else if (++diverge_run >= 2) {
      static int diverge_cnt = 0;
      diverge_cnt++;
      if (diverge_cnt <= 5) {
        xz_log::warn("aec: 线性滤波器发散（出/入=%d%%），已复位",
                     static_cast<int>(100.0 * e_out / (e_in + 1e-12)));
      }
      diverge_run = 0;
      g_linear.reset();
      for (int i = 0; i < kShift; i++) lin_f[i] = mic_f[i];   // 旁路
    }
  }
  if (!g_linear.healthy()) {
    xz_log::warn("aec: 线性滤波器发散，已复位");
    g_linear.reset();
    std::memset(lin_f, 0, sizeof(lin_f));
    for (int i = 0; i < kShift; i++) lin_f[i] = mic_f[i];
  }

  // 2) 窗口左移 128，追加线性输出与参考（写真实数据，不填零）
  std::memmove(g_win_mic, g_win_mic + kShift, (kFFT - kShift) * sizeof(float));
  std::memmove(g_win_ref, g_win_ref + kShift, (kFFT - kShift) * sizeof(float));
  for (int i = 0; i < kShift; i++) {
    g_win_mic[kFFT - kShift + i] = lin_f[i];
    g_win_ref[kFFT - kShift + i] = ref_f[i];
  }

  // 3) 参考静音（聆听期 / TTS 句间停顿）：只跳过 NN 推理。
  //    线性 AEC 已经在上面执行完，权重与窗都是连续的。
  //    **输出送原始 mic**（仍经 384 延迟 FIFO，保持时间轴连续）：
  //    2026-12-06 实测，写线性结果 mic−y 会让聆听期识别明显变差
  //    （"小满"→"小马/小买/小板"，而插话走 NN 时反而正确），说明静音期
  //    y 并不为 0，等于给原始信号叠了一层失真。
  //    g_out_acc 清零，避免上一次播放的尾巴在恢复时与新信号叠加。
  {
    double re = 0.0;
    for (int i = 0; i < kShift; i++) re += static_cast<double>(ref_f[i]) * ref_f[i];
    if (re < 1e-3) {   // ≈ 参考 RMS -30 dBFS；播放期实测 ≥ -25 dBFS
      g_nn_skips.fetch_add(1, std::memory_order_relaxed);
      for (int i = 0; i < kShift; i++) {
        const int16_t s = g_blk_mic[i];
        g_fifo[(g_fifo_pos + kDelay - kShift + i) % kDelay] = s;
        // 静音块也计入输出能量：否则 take_erle_db 只有输入没有输出，
        // 句间停顿会被算成"无穷大的抑制"，拉高 5 秒 ERLE 的读数。
        const double ov = static_cast<double>(s) / 32768.0;
        g_out_energy += ov * ov;
      }
      std::memset(g_out_acc, 0, sizeof(g_out_acc));
      return;
    }
  }

  rfft512(g_win_mic, g_mre, g_mim);
  rfft512(g_win_ref, g_lre, g_lim);

  std::memcpy(g_i1_mic->data.f, g_mre, kBins * sizeof(float));
  std::memcpy(g_i1_ref->data.f, g_lre, kBins * sizeof(float));
  if (g_net1.interp->Invoke() != kTfLiteOk) {
    // 推理失败必须旁路，否则 FIFO 断流、输出卡死。宁可这一次不消回声。
    static bool warned = false;
    g_nn_fail.fetch_add(1, std::memory_order_relaxed);
    if (!warned) {
      warned = true;
      xz_log::warn("aec: 推理失败，已旁路（本次仅线性输出）");
    }
    std::memcpy(g_out_acc + (kFFT - kShift), lin_f, kShift * sizeof(float));
    for (int i = 0; i < kShift; i++) {
      float v = g_out_acc[i] * 32768.0f;
      if (v > 32767.f) v = 32767.f;
      if (v < -32768.f) v = -32768.f;
      g_fifo[(g_fifo_pos + kDelay - kShift + i) % kDelay] = static_cast<int16_t>(v);
    }
    std::memmove(g_out_acc, g_out_acc + kShift, (kFFT - kShift) * sizeof(float));
    for (int i = kFFT - kShift; i < kFFT; i++) g_out_acc[i] = 0.f;
    return;
  }
  g_nn_runs.fetch_add(1, std::memory_order_relaxed);
  const float *mask = g_o1_mask->data.f;
  std::memcpy(g_i1_state->data.f, g_o1_state->data.f, g_i1_state->bytes);

  // 3) 掩蔽 + 重叠相加（只跑第一级：实测 22.8 dB，两级 22.4 dB，省 2/3 算力）
  float ere[kBins], eim[kBins];
  for (int i = 0; i < kBins; i++) {
    ere[i] = g_mre[i] * mask[i];
    eim[i] = g_mim[i] * mask[i];
  }
  float est[kFFT];
  irfft512(ere, eim, est);

  for (int i = 0; i < kFFT; i++) g_out_acc[i] += est[i];
  double blk_out_e = 0.0;
  for (int i = 0; i < kShift; i++) {
    float v = g_out_acc[i] * 32768.0f;
    if (v > 32767.f) v = 32767.f;
    if (v < -32768.f) v = -32768.f;
    g_fifo[(g_fifo_pos + kDelay - kShift + i) % kDelay] = static_cast<int16_t>(v);
    const double ov = static_cast<double>(v) / 32768.0;
    g_out_energy += ov * ov;
    blk_out_e += ov * ov;
  }
  std::memmove(g_out_acc, g_out_acc + kShift, (kFFT - kShift) * sizeof(float));
  for (int i = kFFT - kShift; i < kFFT; i++) g_out_acc[i] = 0.f;

  // 双讲分类：基线用"低于当前基线 1.5 倍"的块做慢速 EMA
  if (g_out_base <= 0.0) {
    g_out_base = blk_out_e;
  } else if (blk_out_e < g_out_base * 1.5) {
    g_out_base = 0.995 * g_out_base + 0.005 * blk_out_e;
  }
  if (g_out_base > 0.0 && blk_out_e > g_out_base * 4.0) {
    g_out_speech += blk_out_e - g_out_base;   // 超出的部分视为语音
  } else {
    g_out_silent += blk_out_e;
  }
}

}  // namespace

bool init(const char *model1_path, const char *model2_path) {
  if (g_ready) return true;
  g_net1.add_ops();
  if (!g_net1.load(model1_path, 512 * 1024)) return false;
  // 第二级不再使用（实测：只跑第一级 ERLE 22.8 dB，两级 22.4 dB，白花 3 倍算力）
  (void)model2_path;

  auto pick_state_in = [](tflite::MicroInterpreter *it) {
    for (int i = 0; i < it->inputs_size(); i++) {
      if (it->input(i)->dims->size == 4) return it->input(i);
    }
    return static_cast<TfLiteTensor *>(nullptr);
  };
  auto pick_state_out = [](tflite::MicroInterpreter *it) {
    for (int i = 0; i < it->outputs_size(); i++) {
      if (it->output(i)->dims->size == 4) return it->output(i);
    }
    return static_cast<TfLiteTensor *>(nullptr);
  };

  // 模型1：两个 257 维输入（mic / ref）+ 状态；模型2：两个 512 维 + 状态
  g_i1_state = pick_state_in(g_net1.interp);
  g_o1_state = pick_state_out(g_net1.interp);
  for (int i = 0; i < g_net1.interp->inputs_size(); i++) {
    TfLiteTensor *t = g_net1.interp->input(i);
    if (t == g_i1_state) continue;
    if (g_i1_mic == nullptr) g_i1_mic = t; else g_i1_ref = t;
  }
  g_o1_mask = g_net1.interp->output(0);
  for (int i = 0; i < g_net1.interp->outputs_size(); i++) {
    if (g_net1.interp->output(i)->dims->size == 3) g_o1_mask = g_net1.interp->output(i);
  }

  if (g_i1_mic == nullptr || g_i1_ref == nullptr || g_i1_state == nullptr ||
      g_o1_mask == nullptr || g_o1_state == nullptr) {
    xz_log::warn("aec: 张量定位失败（输入/输出形状与预期不符）");
    return false;
  }
  std::memset(g_i1_state->data.f, 0, g_i1_state->bytes);
  std::memset(g_fifo, 0, sizeof(g_fifo));
  g_linear.reset();

  xz_log::info("aec: 已加载（线性 NLMS L=%d + 第一级 %dx%d）", kTaps,
               g_i1_mic->dims->data[2], g_i1_ref->dims->data[2]);
  g_ready = true;
  return true;
}

bool ready() { return g_ready; }

long last_block_us() { return g_last_us.load(std::memory_order_relaxed); }

bool warming_up() { return g_linear.warming_up(); }

// 返回自上次调用以来的实测 ERLE（dB），并把统计清零。
// 只统计播放期间，因此可反映"真实回声路径"上的抑制量。
// 双讲 SIR 估算：语音能量 / 残余回声能量（仅在播放期间累计）
float take_sir_db() {
  std::lock_guard<std::mutex> lk(g_stats_mu);
  const float sir = (g_out_silent > 0.0 && g_out_speech > 0.0)
                        ? static_cast<float>(10.0 * std::log10(g_out_speech / g_out_silent))
                        : 0.f;
  g_out_silent = g_out_speech = 0.0;
  return sir;
}

float last_near_ratio() {
  // 返回"本次 process() 那一帧"的最小 ratio；没有有效块时返回 -1。
  return g_batch_ratio_n > 0 ? g_batch_ratio_min : -1.f;
}

int take_reset_count() {
  return g_reset_count.exchange(0, std::memory_order_relaxed);
}

int take_clamp_count() {
  return g_weight_clamps.exchange(0, std::memory_order_relaxed);
}

float take_erle_db() {
  std::lock_guard<std::mutex> lk(g_stats_mu);
  if (g_in_energy <= 0.0 || g_out_energy <= 0.0) {
    g_in_energy = g_out_energy = 0.0;
    g_out_silent = g_out_speech = 0.0;
    return 0.f;
  }
  const double db = 10.0 * std::log10(g_in_energy / g_out_energy);
  g_in_energy = g_out_energy = 0.0;
  return static_cast<float>(db);
}

float peek_erle_db() {
  std::lock_guard<std::mutex> lk(g_stats_mu);
  if (g_in_energy <= 0.0 || g_out_energy <= 0.0) return 0.f;
  return static_cast<float>(10.0 * std::log10(g_in_energy / g_out_energy));
}

int peek_reset_count() { return g_reset_count.load(std::memory_order_relaxed); }

int peek_clamp_count() { return g_weight_clamps.load(std::memory_order_relaxed); }

BlockStats take_block_stats() { return read_block_stats<true>(); }
BlockStats peek_block_stats() { return read_block_stats<false>(); }

void process(int16_t *mic, const int16_t *ref, size_t n) {
  if (!g_ready) return;
  // 每帧（一次调用）重置批级 ratio 统计：调用方在返回后立刻读，语义是"这一帧"。
  g_batch_ratio_min = 1.f;
  g_batch_ratio_n = 0;

  // 长时间没有调用（>10 秒，例如会话结束到下一次唤醒）：回声路径可能已变
  // （音量、摆位），旧滤波器只会产生瞬态。全量复位，包括权重。
  // 为什么从 1.5s 提到 10s：TTS 逐句下发，句间/轮次间停顿经常超过 1.5s，
  // 原来每轮都全量复位 → 每次开播都要重新收敛 2 秒，这正是"常开"想解决的问题。
  // 房间和音量在几分钟内不会变，权重跨轮保留是安全的。
  {
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count();
    if (gap > 10000) {
      g_linear.reset();
      std::memset(g_win_mic, 0, sizeof(g_win_mic));
      std::memset(g_win_ref, 0, sizeof(g_win_ref));
      std::memset(g_out_acc, 0, sizeof(g_out_acc));
      std::memset(g_fifo, 0, sizeof(g_fifo));
      g_fifo_pos = 0;
      g_pend = 0;
      if (g_i1_state) std::memset(g_i1_state->data.f, 0, g_i1_state->bytes);
    }
    last = now;
  }

  // 冷启动旁路：前 2 秒滤波器还没收敛，输出瞬态会污染上行（实测削顶 10 秒）。
  // 这期间照样喂数据学，但输出用原始信号。
  // 必须放在上面的 gap 复位之后，否则用旧计数，旁路不生效。
  const bool bypass = g_linear.warming_up();
  size_t i = 0;
  while (i < n) {
    const size_t need = kShift - static_cast<size_t>(g_pend);
    const size_t take = (n - i < need) ? (n - i) : need;
    std::memcpy(g_blk_mic + g_pend, mic + i, take * sizeof(int16_t));
    std::memcpy(g_blk_ref + g_pend, ref + i, take * sizeof(int16_t));
    // 先输出（FIFO 里是对应 input-384 的结果）
    for (size_t k = 0; k < take; k++) {
      const int16_t v = fifo_pop();
      if (!bypass) mic[i + k] = v;   // 冷启动旁路：保留原始信号
    }
    g_pend += static_cast<int>(take);
    i += take;
    if (g_pend == kShift) {
      const auto t0 = std::chrono::steady_clock::now();
      run_block();
      g_last_us = std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - t0)
                      .count();
      record_block_us(g_last_us.load(std::memory_order_relaxed));
      g_pend = 0;
    }
  }
}

}  // namespace aec
