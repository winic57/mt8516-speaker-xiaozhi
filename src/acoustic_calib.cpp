// acoustic_calib.cpp —— 叮咚声学校准实现（上游 x1va v0.9.0 算法移植 + 本地控制适配）
#include "acoustic_calib.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace acoustic_calib {
namespace {

constexpr int kRate = 16000;
constexpr int kCh = 8;
constexpr size_t kSweepFrames = 32000;    // 2秒200→4000Hz
constexpr size_t kCaptureFrames = 56000;  // 3.5秒，含播放缓冲与尾音

Config g_cfg;
std::mutex g_mu;
std::condition_variable g_cv;
std::thread g_thr;
std::atomic<bool> g_run{false};
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_request{false};
int g_state = 0;  // 0 idle, 1 collecting, 2 analyzing
std::vector<int16_t> g_raw;
std::vector<int16_t> g_sweep;
std::string g_status = "未校准", g_pending = "未校准";
bool g_changed = false;
long long g_begin_ms = 0;
Snapshot g_result;

long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void set_status_locked(const std::string &s) {
  g_status = s;
  g_pending = s;
  g_changed = true;
}

void make_sweep(std::vector<int16_t> *out) {
  out->resize(kSweepFrames);
  double phase = 0.0;
  for (size_t i = 0; i < kSweepFrames; i++) {
    const double frac = static_cast<double>(i) / kSweepFrames;
    const double f = 200.0 + (4000.0 - 200.0) * frac;
    phase += 2.0 * 3.141592653589793 * f / kRate;
    (*out)[i] = static_cast<int16_t>(std::lround(9000.0 * std::sin(phase)));
  }
}

void build_sweep() {
  if (g_sweep.empty()) make_sweep(&g_sweep);
}

bool write_json(const std::string &path, const std::string &json) {
  const std::string tmp = path + ".tmp";
  FILE *f = std::fopen(tmp.c_str(), "wb");
  if (!f) return false;
  bool ok = std::fwrite(json.data(), 1, json.size(), f) == json.size();
  if (ok) {
    std::fflush(f);
#if !defined(_WIN32)
    fsync(fileno(f));
#endif
  }
  std::fclose(f);
  if (!ok) {
    std::remove(tmp.c_str());
    return false;
  }
  if (std::rename(tmp.c_str(), path.c_str()) != 0) {
    std::remove(tmp.c_str());
    return false;
  }
  return true;
}

// 纯分析：输入只读，不触碰全局状态/文件，便于主机合成信号回归。
bool analyze_core(const std::vector<int16_t> &raw, const std::vector<int16_t> &sweep,
                  Snapshot *out) {
  if (out == nullptr) return false;
  const size_t frames = raw.size() / kCh;
  if (frames < 16000 || raw.size() != frames * kCh) return false;
  Snapshot r;
  r.frames = static_cast<int>(frames);
  const size_t blk = 320;  // 20ms
  std::vector<size_t> active;
  for (size_t f = 0; f + blk <= frames; f += blk) {
    double s = 0.0;
    for (size_t i = 0; i < blk; i++) {
      const double v = raw[(f + i) * kCh + 7];
      s += v * v;
    }
    if (std::sqrt(s / blk) > 120.0) active.push_back(f);
  }
  const bool have_active = active.size() >= 10;
  auto each_frame = [&](auto fn) {
    if (have_active) {
      for (size_t f0 : active)
        for (size_t i = 0; i < blk; i++) fn(f0 + i);
    } else {
      for (size_t i = 0; i < frames; i++) fn(i);
    }
  };
  r.active_blocks = static_cast<int>(active.size());
  double mic_rms[6] = {};
  long long clip[6] = {};
  size_t cnt = 0;
  each_frame([&](size_t f) {
    for (int c = 0; c < 6; c++) {
      const int v = raw[f * kCh + c];
      mic_rms[c] += static_cast<double>(v) * v;
      if (v >= 32000 || v <= -32000) clip[c]++;
    }
    cnt++;
  });
  if (cnt == 0) cnt = 1;
  for (int c = 0; c < 6; c++) {
    mic_rms[c] = std::sqrt(mic_rms[c] / cnt);
    r.mic_rms[c] = mic_rms[c];
    r.clip[c] = clip[c];
  }
  double tmp_rms[6];
  for (int c = 0; c < 6; c++) tmp_rms[c] = mic_rms[c];
  std::sort(tmp_rms, tmp_rms + 6);
  const double med_rms = tmp_rms[3];
  for (int c = 0; c < 6; c++) {
    r.mic_rel_db[c] =
        20.0 * std::log10(std::max(mic_rms[c], 1.0) / std::max(med_rms, 1.0));
  }
  // 6麦两两Pearson相关（降采样2；均值/方差分母使用实际参与样本数）。
  double corr_min = 1.0, corr_max = -1.0;
  for (int a = 0; a < 6; a++) {
    for (int b = a + 1; b < 6; b++) {
      double sa = 0, sb = 0, sab = 0, saa = 0, sbb = 0;
      long n = 0, used = 0;
      each_frame([&](size_t f) {
        if ((n & 1) == 0) {
          const double x = raw[f * kCh + a], y = raw[f * kCh + b];
          sa += x;
          sb += y;
          sab += x * y;
          saa += x * x;
          sbb += y * y;
          used++;
        }
        n++;
      });
      if (used < 2) {
        corr_min = std::min(corr_min, 0.0);
        corr_max = std::max(corr_max, 0.0);
        continue;
      }
      const double va = std::max(0.0, saa - sa * sa / used);
      const double vb = std::max(0.0, sbb - sb * sb / used);
      const double cov = sab - sa * sb / used;
      const double den = std::sqrt(std::max(1e-9, va * vb));
      const double cc = den > 1e-9 ? cov / den : 0.0;
      corr_min = std::min(corr_min, cc);
      corr_max = std::max(corr_max, cc);
    }
  }
  r.corr_min = corr_min;
  r.corr_max = corr_max;
  // 麦间相对时延（ch1..5 vs ch0，整数lag ±8；16k下72mm孔径最大约1.7样本）。
  std::vector<double> x0, xm;
  x0.reserve(16000);
  xm.reserve(16000);
  for (int m = 1; m < 6; m++) {
    x0.clear();
    xm.clear();
    each_frame([&](size_t f) {
      if (x0.size() < 16000) {
        x0.push_back(raw[f * kCh]);
        xm.push_back(raw[f * kCh + m]);
      }
    });
    double best = -1e300;
    int best_lag = 0;
    const int n = static_cast<int>(std::min(x0.size(), xm.size()));
    for (int lag = -8; lag <= 8; lag++) {
      double s = 0.0;
      const int lo = std::max(0, -lag), hi = n - std::max(0, lag);
      for (int i = lo; i < hi; i++) s += x0[i] * xm[i + lag];
      if (s > best) {
        best = s;
        best_lag = lag;
      }
    }
    r.mic_lag[m] = best_lag;
  }
  // ch7回采 vs 已知扫频：正滞后0..4000样本（0..250ms）归一化互相关。
  int ref_lag = -1;
  double ref_corr = 0.0;
  {
    const int N = 8000;
    const int maxlag = 4000;
    const int fr = static_cast<int>(frames);
    if (fr > maxlag + N && static_cast<int>(sweep.size()) >= N) {
      double best = -1e300;
      int best_lag = 0;
      for (int lag = 0; lag <= maxlag; lag++) {
        double s = 0.0;
        for (int k = 0; k < N; k++)
          s += static_cast<double>(sweep[k]) * raw[(k + lag) * kCh + 7];
        if (s > best) {
          best = s;
          best_lag = lag;
        }
      }
      double e1 = 0, e2 = 0;
      for (int k = 0; k < N; k++) {
        const double a = sweep[k], b = raw[(k + best_lag) * kCh + 7];
        e1 += a * a;
        e2 += b * b;
      }
      ref_lag = best_lag;
      ref_corr = best / std::sqrt(std::max(1e-9, e1 * e2));
    }
  }
  r.ref_delay_samples = ref_lag;
  r.ref_delay_ms = ref_lag >= 0 ? ref_lag * 1000.0 / kRate : -1.0;
  r.ref_corr = ref_corr;
  r.has_result = true;
  *out = r;
  return true;
}

std::string result_json(const Snapshot &r) {
  char buf[2048];
  const int n = std::snprintf(
      buf, sizeof(buf),
      "{\n  \"version\": 1,\n  \"frames\": %d,\n  \"active_blocks\": %d,\n"
      "  \"mic_rms\": [%.1f, %.1f, %.1f, %.1f, %.1f, %.1f],\n"
      "  \"mic_rel_db\": [%.2f, %.2f, %.2f, %.2f, %.2f, %.2f],\n"
      "  \"mic_lag\": [0, %d, %d, %d, %d, %d],\n"
      "  \"clip\": [%lld, %lld, %lld, %lld, %lld, %lld],\n"
      "  \"corr_min\": %.4f,\n  \"corr_max\": %.4f,\n"
      "  \"ref_delay_samples\": %d,\n  \"ref_delay_ms\": %.2f,\n  \"ref_corr\": %.4f\n}\n",
      r.frames, r.active_blocks, r.mic_rms[0], r.mic_rms[1], r.mic_rms[2], r.mic_rms[3],
      r.mic_rms[4], r.mic_rms[5], r.mic_rel_db[0], r.mic_rel_db[1], r.mic_rel_db[2],
      r.mic_rel_db[3], r.mic_rel_db[4], r.mic_rel_db[5], r.mic_lag[1], r.mic_lag[2],
      r.mic_lag[3], r.mic_lag[4], r.mic_lag[5], r.clip[0], r.clip[1], r.clip[2], r.clip[3],
      r.clip[4], r.clip[5], r.corr_min, r.corr_max, r.ref_delay_samples, r.ref_delay_ms,
      r.ref_corr);
  if (n <= 0 || n >= static_cast<int>(sizeof(buf))) return {};
  return std::string(buf, static_cast<size_t>(n));
}

void analyze(std::vector<int16_t> raw) {
  Snapshot r;
  std::string msg;
  if (!analyze_core(raw, g_sweep, &r)) {
    msg = "校准失败：采集时间不足";
  } else {
    const std::string js = result_json(r);
    if (js.empty() || !write_json(g_cfg.out_path, js)) {
      msg = "校准失败：写 JSON 失败";
    } else {
      char sbuf[240];
      std::snprintf(sbuf, sizeof(sbuf),
                    "校准完成：ref_delay=%d (%.1fms) corr=%.2f，麦间相关 %.2f~%.2f",
                    r.ref_delay_samples, r.ref_delay_ms, r.ref_corr, r.corr_min, r.corr_max);
      msg = sbuf;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        g_result = r;
      }
    }
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    set_status_locked(msg);
    g_state = 0;
  }
  std::printf("[calib] %s\n", msg.c_str());
  std::fflush(stdout);
}

void worker_main() {
  while (g_run.load()) {
    std::vector<int16_t> raw;
    {
      std::unique_lock<std::mutex> lk(g_mu);
      g_cv.wait(lk, [] { return !g_run.load() || g_state == 2; });
      if (!g_run.load()) break;
      raw.swap(g_raw);
      g_state = 2;
    }
    analyze(std::move(raw));
  }
}

}  // namespace

bool start(const Config &cfg) {
  if (g_run.load()) return true;
  g_cfg = cfg;
  build_sweep();
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_state = 0;
    g_raw.clear();
    g_result = Snapshot{};
    g_status = "未校准";
    g_pending = "未校准";
    g_changed = true;
    g_begin_ms = 0;
  }
  g_request.store(false);
  g_run.store(true);
  g_enabled.store(true);
  g_thr = std::thread(worker_main);
  std::printf("[calib] 已启用（输出 %s）\n", g_cfg.out_path.c_str());
  std::fflush(stdout);
  return true;
}

void stop() {
  if (!g_run.exchange(false)) return;
  g_cv.notify_all();
  if (g_thr.joinable()) g_thr.join();
  g_enabled.store(false);
  g_request.store(false);
  std::lock_guard<std::mutex> lk(g_mu);
  g_raw.clear();
  g_state = 0;
}

bool enabled() { return g_enabled.load(); }

bool begin(std::vector<int16_t> *sweep_out) {
  if (!g_enabled.load()) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_state != 0) return false;
  g_raw.clear();
  g_state = 1;
  g_begin_ms = now_ms();
  if (sweep_out) *sweep_out = g_sweep;
  set_status_locked("校准中：正在播放 2 秒扫频并采集 8ch，请保持安静…");
  return true;
}

void request() {
  if (g_enabled.load()) g_request.store(true);
}

bool take_request() { return g_request.exchange(false); }

bool busy() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_state != 0;
}

bool collecting() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_state == 1;
}

void reject(const std::string &reason) {
  std::string msg;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_state != 0) return;
    set_status_locked("校准未开始：" + reason);
    msg = g_status;
  }
  std::printf("[calib] %s\n", msg.c_str());
  std::fflush(stdout);
}

void abort(const std::string &reason) {
  std::string msg;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_state == 1) {
      g_state = 0;
      g_raw.clear();
      set_status_locked("校准已取消：" + reason);
      msg = g_status;
      changed = true;
    }
  }
  if (changed) {
    std::printf("[calib] %s\n", msg.c_str());
    std::fflush(stdout);
  }
}

void feed_raw(const int16_t *pcm8ch, size_t frames) {
  if (!g_enabled.load() || pcm8ch == nullptr || frames == 0) return;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_state != 1) return;
  g_raw.insert(g_raw.end(), pcm8ch, pcm8ch + frames * kCh);
  if (g_raw.size() / kCh >= kCaptureFrames) {
    g_state = 2;
    g_cv.notify_one();
  }
}

bool take_status(std::string *status) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_changed) return false;
  if (status) *status = g_pending;
  g_changed = false;
  return true;
}

std::string status_text() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_status;
}

Snapshot snapshot() {
  std::lock_guard<std::mutex> lk(g_mu);
  Snapshot s = g_result;
  s.enabled = g_enabled.load();
  s.busy = g_state != 0;
  s.status = g_status;
  return s;
}

void tick() {
  if (!g_enabled.load()) return;
  std::string msg;
  bool timed_out = false;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_state == 1 && g_begin_ms > 0 && now_ms() - g_begin_ms > 8000) {
      g_state = 0;
      g_raw.clear();
      set_status_locked("校准失败：8 秒内未采集到数据");
      msg = g_status;
      timed_out = true;
    }
  }
  if (timed_out) {
    std::printf("[calib] %s\n", msg.c_str());
    std::fflush(stdout);
  }
}

bool analyze_pcm_for_test(const int16_t *pcm8ch, size_t frames, Snapshot *out) {
  if (pcm8ch == nullptr || frames == 0) return false;
  std::vector<int16_t> sweep;
  make_sweep(&sweep);
  std::vector<int16_t> raw(pcm8ch, pcm8ch + frames * kCh);
  return analyze_core(raw, sweep, out);
}

}  // namespace acoustic_calib
