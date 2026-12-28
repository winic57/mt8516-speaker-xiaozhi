// voiceprint.cpp —— 本地声纹（MFCC + GMM-UBM MAP，docs/34 P4）
//
// 算法（与离线 Python 原型逐项对齐，使用 8 个 edge-tts 中文音色验证）：
//   - 16k mono S16 → 预加重 0.97 → 25ms/10ms Hamming → 512 FFT → 40 维 log-mel
//   - DCT 取 13 维 MFCC → 全句 CMVN → Δ/ΔΔ 拼成 39 维
//   - 能量选帧（>p90-3.5，过少则 >中位数）→ 选帧上再 CMVN
//   - 优先加载独立背景 UBM（离线8个edge-tts中文音色训练的32分量对角GMM，仅约10KB统计参数）；
//     没有背景文件时才回退为用全部录入语料现场训练。单人时后者会退化成 UBM≈本人模型、LLR≈0，
//     因此真机部署必须带独立 ubm.bin；独立背景也避免新增成员时整体重训背景导致分数漂移。
//   - 每个说话人从 UBM MAP 自适应均值/权重（relevance=10），共享方差
//   - 打分：逐帧 logsumexp 得平均 log 似然，LLR = 模型 − UBM；top1/top2 阈值判未知
//
// 注意：这是经典声纹（不依赖神经网络模型/额外 10MB 权重），A35 上提取+打分毫秒级；
// 录入/重建模型在后台线程做（约 1~3 秒），不阻塞主循环与播放。
#include "voiceprint.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <direct.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace voiceprint {
namespace {

constexpr int kRate = 16000;
constexpr int kFlen = 400;       // 25ms
constexpr int kHop = 160;        // 10ms
constexpr int kNfft = 512;
constexpr int kBins = kNfft / 2 + 1;
constexpr int kNmel = 40;
constexpr int kNcoef = 13;
constexpr int kDim = kNcoef * 3;  // 39
constexpr int kGmmK = 32;
constexpr int kMaxFramesPerSpk = 1500;
constexpr uint32_t kMagic = 0x31505658u;  // "XVP1"
constexpr uint32_t kVersion = 1;

// ---- 录入/试识别采集窗口（docs/36 §2.3）----
// 录入：固定 5 秒窗口（期间说话/停顿都保留），有效语音 >= 1 秒才算成功；
// 试识别：固定 3 秒窗口，有效语音 >= 0.3 秒才提交。
constexpr int kEnrollWindowMs = 5000;
constexpr int kEnrollMinSpeechMs = 1000;
constexpr int kEnrollWallMs = 10000;  // 10 秒内没收到任何音频 → 超时失败
constexpr int kTestWindowMs = 3000;
constexpr int kTestMinSpeechMs = 300;
constexpr int kTestWallMs = 8000;

double g_fb[kNmel][kBins];
double g_win[kFlen];
double g_dct[kNcoef][kNmel];
bool g_tables_ready = false;

void init_tables() {
  if (g_tables_ready) return;
  auto hz2mel = [](double h) { return 2595.0 * std::log10(1.0 + h / 700.0); };
  auto mel2hz = [](double m) { return 700.0 * (std::pow(10.0, m / 2595.0) - 1.0); };
  const double lo = hz2mel(20.0), hi = hz2mel(kRate / 2.0);
  std::vector<double> pts(kNmel + 2);
  for (int i = 0; i < kNmel + 2; i++) pts[i] = mel2hz(lo + (hi - lo) * i / (kNmel + 1));
  int b[kNmel + 2];
  for (int i = 0; i < kNmel + 2; i++) {
    int v = static_cast<int>(std::floor((kNfft + 1) * pts[i] / kRate));
    if (v < 0) v = 0;
    if (v > kBins - 1) v = kBins - 1;
    b[i] = v;
  }
  std::memset(g_fb, 0, sizeof(g_fb));
  for (int m = 1; m <= kNmel; m++) {
    int l = b[m - 1], c = b[m], r = b[m + 1];
    for (int k = l; k <= c; k++)
      if (c > l) g_fb[m - 1][k] = static_cast<double>(k - l) / (c - l);
    for (int k = c; k <= r; k++)
      if (r > c) g_fb[m - 1][k] = static_cast<double>(r - k) / (r - c);
  }
  for (int i = 0; i < kFlen; i++)
    g_win[i] = 0.54 - 0.46 * std::cos(2.0 * 3.141592653589793 * i / (kFlen - 1));
  for (int k = 0; k < kNcoef; k++)
    for (int m = 0; m < kNmel; m++)
      g_dct[k][m] = std::cos(3.141592653589793 * k * (m + 0.5) / kNmel) *
                    std::sqrt(2.0 / kNmel);
  g_tables_ready = true;
}

void fft512(double *re, double *im) {
  constexpr int n = kNfft;
  for (int i = 1, j = 0; i < n; i++) {
    int bit = n >> 1;
    for (; j & bit; bit >>= 1) j ^= bit;
    j ^= bit;
    if (i < j) {
      std::swap(re[i], re[j]);
      std::swap(im[i], im[j]);
    }
  }
  for (int len = 2; len <= n; len <<= 1) {
    const double ang = -2.0 * 3.141592653589793 / len;
    const double wr = std::cos(ang), wi = std::sin(ang);
    for (int i = 0; i < n; i += len) {
      double cr = 1.0, ci = 0.0;
      for (int k = 0; k < len / 2; k++) {
        const double ur = re[i + k], ui = im[i + k];
        const double vr = re[i + k + len / 2] * cr - im[i + k + len / 2] * ci;
        const double vi = re[i + k + len / 2] * ci + im[i + k + len / 2] * cr;
        re[i + k] = ur + vr;
        im[i + k] = ui + vi;
        re[i + k + len / 2] = ur - vr;
        im[i + k + len / 2] = ui - vi;
        const double ncr = cr * wr - ci * wi;
        ci = cr * wi + ci * wr;
        cr = ncr;
      }
    }
  }
}

// 把 PCM 切成选帧后的 39 维归一化特征；返回帧数，帧数据平铺在 out（nframes*kDim）
int extract_features(const int16_t *pcm, size_t n, std::vector<float> *out) {
  out->clear();
  if (pcm == nullptr || n < kFlen) return 0;
  init_tables();
  std::vector<double> x(n);
  double mean = 0.0;
  for (size_t i = 0; i < n; i++) {
    x[i] = static_cast<double>(pcm[i]) / 32768.0;
    mean += x[i];
  }
  mean /= static_cast<double>(n);
  for (size_t i = 0; i < n; i++) x[i] -= mean;
  for (size_t i = n - 1; i > 0; i--) x[i] -= 0.97 * x[i - 1];

  const int nf = 1 + static_cast<int>((n - kFlen) / kHop);
  std::vector<double> cep(static_cast<size_t>(nf) * kNcoef);
  std::vector<double> en(nf);
  double re[kNfft], im[kNfft], pow_spec[kBins], mel[kNmel];
  for (int t = 0; t < nf; t++) {
    const size_t st = static_cast<size_t>(t) * kHop;
    double eng = 0.0;
    for (int i = 0; i < kFlen; i++) {
      const double v = x[st + i] * g_win[i];
      re[i] = v;
      im[i] = 0.0;
      eng += v * v;
    }
    for (int i = kFlen; i < kNfft; i++) {
      re[i] = 0.0;
      im[i] = 0.0;
    }
    en[t] = std::log(std::max(eng / kFlen, 1e-10));
    fft512(re, im);
    for (int b = 0; b < kBins; b++) pow_spec[b] = re[b] * re[b] + im[b] * im[b];
    for (int m = 0; m < kNmel; m++) {
      double s = 0.0;
      for (int b = 0; b < kBins; b++) s += g_fb[m][b] * pow_spec[b];
      mel[m] = std::log(std::max(s, 1e-10));
    }
    for (int k = 0; k < kNcoef; k++) {
      double s = 0.0;
      for (int m = 0; m < kNmel; m++) s += g_dct[k][m] * mel[m];
      cep[static_cast<size_t>(t) * kNcoef + k] = s;
    }
  }
  // 全句 CMVN
  for (int k = 0; k < kNcoef; k++) {
    double mu = 0.0;
    for (int t = 0; t < nf; t++) mu += cep[static_cast<size_t>(t) * kNcoef + k];
    mu /= nf;
    double var = 0.0;
    for (int t = 0; t < nf; t++) {
      const double d = cep[static_cast<size_t>(t) * kNcoef + k] - mu;
      var += d * d;
    }
    const double sd = std::max(std::sqrt(var / nf), 1e-6);
    for (int t = 0; t < nf; t++)
      cep[static_cast<size_t>(t) * kNcoef + k] = (cep[static_cast<size_t>(t) * kNcoef + k] - mu) / sd;
  }
  // Δ / ΔΔ
  std::vector<double> d1(static_cast<size_t>(nf) * kNcoef, 0.0);
  std::vector<double> d2(static_cast<size_t>(nf) * kNcoef, 0.0);
  if (nf >= 3) {
    for (int t = 1; t < nf - 1; t++)
      for (int k = 0; k < kNcoef; k++) {
        const size_t o = static_cast<size_t>(t) * kNcoef + k;
        d1[o] = (cep[o + kNcoef] - cep[o - kNcoef]) / 2.0;
      }
    for (int k = 0; k < kNcoef; k++) {
      d1[k] = d1[kNcoef + k];
      d1[static_cast<size_t>(nf - 1) * kNcoef + k] = d1[static_cast<size_t>(nf - 2) * kNcoef + k];
    }
    for (int t = 1; t < nf - 1; t++)
      for (int k = 0; k < kNcoef; k++) {
        const size_t o = static_cast<size_t>(t) * kNcoef + k;
        d2[o] = (d1[o + kNcoef] - d1[o - kNcoef]) / 2.0;
      }
    for (int k = 0; k < kNcoef; k++) {
      d2[k] = d2[kNcoef + k];
      d2[static_cast<size_t>(nf - 1) * kNcoef + k] = d2[static_cast<size_t>(nf - 2) * kNcoef + k];
    }
  }
  std::vector<double> feats(static_cast<size_t>(nf) * kDim);
  for (int t = 0; t < nf; t++) {
    const size_t base = static_cast<size_t>(t) * kDim;
    for (int k = 0; k < kNcoef; k++) {
      feats[base + k] = cep[static_cast<size_t>(t) * kNcoef + k];
      feats[base + kNcoef + k] = d1[static_cast<size_t>(t) * kNcoef + k];
      feats[base + 2 * kNcoef + k] = d2[static_cast<size_t>(t) * kNcoef + k];
    }
  }
  // 能量选帧：> p90-3.5
  std::vector<double> sorted(en);
  std::sort(sorted.begin(), sorted.end());
  auto pct = [&](double q) {
    const double pos = q * (nf - 1);
    const int lo = static_cast<int>(std::floor(pos));
    const double fr = pos - lo;
    if (lo + 1 < nf) return sorted[lo] + (sorted[lo + 1] - sorted[lo]) * fr;
    return sorted[nf - 1];
  };
  const double p90 = pct(0.9);
  std::vector<int> sel;
  for (int t = 0; t < nf; t++)
    if (en[t] > p90 - 3.5) sel.push_back(t);
  if (static_cast<int>(sel.size()) < 20) {
    sel.clear();
    const double p50 = pct(0.5);
    for (int t = 0; t < nf; t++)
      if (en[t] > p50) sel.push_back(t);
  }
  if (sel.size() < 3) {
    sel.clear();
    for (int t = 0; t < nf; t++) sel.push_back(t);
  }
  const int T = static_cast<int>(sel.size());
  // 选帧上再 CMVN（39 维）
  std::vector<double> mean39(kDim, 0.0), std39(kDim, 0.0);
  for (int t : sel) {
    const size_t base = static_cast<size_t>(t) * kDim;
    for (int d = 0; d < kDim; d++) mean39[d] += feats[base + d];
  }
  for (int d = 0; d < kDim; d++) mean39[d] /= T;
  for (int t : sel) {
    const size_t base = static_cast<size_t>(t) * kDim;
    for (int d = 0; d < kDim; d++) {
      const double v = feats[base + d] - mean39[d];
      std39[d] += v * v;
    }
  }
  for (int d = 0; d < kDim; d++) std39[d] = std::max(std::sqrt(std39[d] / T), 1e-6);
  out->resize(static_cast<size_t>(T) * kDim);
  for (int i = 0; i < T; i++) {
    const size_t base = static_cast<size_t>(sel[i]) * kDim;
    for (int d = 0; d < kDim; d++)
      (*out)[static_cast<size_t>(i) * kDim + d] =
          static_cast<float>((feats[base + d] - mean39[d]) / std39[d]);
  }
  return T;
}

struct Gmm {
  int K = kGmmK;
  std::vector<float> w;    // K
  std::vector<float> mu;   // K*D
  std::vector<float> var;  // K*D（UBM 有；speaker 模型共享 UBM var）
};

struct Rng {
  uint64_t s;
  explicit Rng(uint64_t seed) : s(seed ? seed : 0x9e3779b97f4a7c15ULL) {}
  uint64_t next() {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
  }
  double uni() { return (next() >> 11) * (1.0 / 9007199254740992.0); }
};

// 返回每帧 log p(x|gmm)（logsumexp），共 T 个
void log_likelihood(const float *X, int T, const Gmm &g, double *out) {
  const int K = g.K, D = kDim;
  std::vector<double> logdet(K);
  std::vector<double> invvar(static_cast<size_t>(K) * D);
  std::vector<double> logw(K);
  for (int k = 0; k < K; k++) {
    double ld = 0.0;
    for (int d = 0; d < D; d++) {
      const double v = std::max(static_cast<double>(g.var[k * D + d]), 1e-4);
      invvar[k * D + d] = 1.0 / v;
      ld += std::log(v);
    }
    logdet[k] = ld;
    logw[k] = std::log(std::max(static_cast<double>(g.w[k]), 1e-12));
  }
  for (int t = 0; t < T; t++) {
    const float *x = X + static_cast<size_t>(t) * D;
    double lg[kGmmK];
    double mx = -1e300;
    for (int k = 0; k < K; k++) {
      double s = 0.0;
      const float *m = &g.mu[k * D];
      for (int d = 0; d < D; d++) {
        const double diff = x[d] - m[d];
        s += diff * diff * invvar[k * D + d];
      }
      lg[k] = logw[k] - 0.5 * (s + logdet[k] + D * std::log(2.0 * 3.141592653589793));
      if (lg[k] > mx) mx = lg[k];
    }
    double sum = 0.0;
    for (int k = 0; k < K; k++) sum += std::exp(lg[k] - mx);
    out[t] = mx + std::log(sum);
  }
}

void compute_posteriors(const float *X, int T, const Gmm &g, std::vector<double> *post,
                        std::vector<double> *Nk) {
  const int K = g.K, D = kDim;
  std::vector<double> logdet(K), invvar(static_cast<size_t>(K) * D), logw(K);
  for (int k = 0; k < K; k++) {
    double ld = 0.0;
    for (int d = 0; d < D; d++) {
      const double v = std::max(static_cast<double>(g.var[k * D + d]), 1e-4);
      invvar[k * D + d] = 1.0 / v;
      ld += std::log(v);
    }
    logdet[k] = ld;
    logw[k] = std::log(std::max(static_cast<double>(g.w[k]), 1e-12));
  }
  post->assign(static_cast<size_t>(T) * K, 0.0);
  Nk->assign(K, 0.0);
  for (int t = 0; t < T; t++) {
    const float *x = X + static_cast<size_t>(t) * D;
    double lg[kGmmK];
    double mx = -1e300;
    for (int k = 0; k < K; k++) {
      double s = 0.0;
      const float *m = &g.mu[k * D];
      for (int d = 0; d < D; d++) {
        const double diff = x[d] - m[d];
        s += diff * diff * invvar[k * D + d];
      }
      lg[k] = logw[k] - 0.5 * (s + logdet[k] + D * std::log(2.0 * 3.141592653589793));
      if (lg[k] > mx) mx = lg[k];
    }
    double sum = 0.0;
    for (int k = 0; k < K; k++) sum += std::exp(lg[k] - mx);
    for (int k = 0; k < K; k++) {
      const double p = std::exp(lg[k] - mx) / sum;
      (*post)[static_cast<size_t>(t) * K + k] = p;
      (*Nk)[k] += p;
    }
  }
}

Gmm train_gmm(const float *X, int T) {
  Gmm g;
  g.w.assign(kGmmK, 1.0f / kGmmK);
  g.mu.assign(static_cast<size_t>(kGmmK) * kDim, 0.0f);
  g.var.assign(static_cast<size_t>(kGmmK) * kDim, 0.5f);
  Rng rng(0x1234567u);
  // kmeans++
  std::vector<int> idx;
  idx.push_back(static_cast<int>(rng.next() % T));
  std::vector<double> mind(T, 1e300);
  for (int k = 1; k < kGmmK; k++) {
    const float *c = X + static_cast<size_t>(idx.back()) * kDim;
    double total = 0.0;
    for (int t = 0; t < T; t++) {
      double d = 0.0;
      const float *x = X + static_cast<size_t>(t) * kDim;
      for (int j = 0; j < kDim; j++) {
        const double df = x[j] - c[j];
        d += df * df;
      }
      if (d < mind[t]) mind[t] = d;
      total += mind[t];
    }
    double r = rng.uni() * total, acc = 0.0;
    int pick = T - 1;
    for (int t = 0; t < T; t++) {
      acc += mind[t];
      if (acc >= r) {
        pick = t;
        break;
      }
    }
    idx.push_back(pick);
  }
  for (int k = 0; k < kGmmK; k++)
    std::memcpy(&g.mu[k * kDim], X + static_cast<size_t>(idx[k]) * kDim, kDim * sizeof(float));
  // Lloyd 5 轮
  std::vector<int> lab(T);
  for (int it = 0; it < 5; it++) {
    for (int t = 0; t < T; t++) {
      const float *x = X + static_cast<size_t>(t) * kDim;
      double best = 1e300;
      int bk = 0;
      for (int k = 0; k < kGmmK; k++) {
        double d = 0.0;
        const float *m = &g.mu[k * kDim];
        for (int j = 0; j < kDim; j++) {
          const double df = x[j] - m[j];
          d += df * df;
        }
        if (d < best) {
          best = d;
          bk = k;
        }
      }
      lab[t] = bk;
    }
    std::vector<double> acc(static_cast<size_t>(kGmmK) * kDim, 0.0);
    std::vector<int> cnt(kGmmK, 0);
    for (int t = 0; t < T; t++) {
      const float *x = X + static_cast<size_t>(t) * kDim;
      for (int j = 0; j < kDim; j++) acc[lab[t] * kDim + j] += x[j];
      cnt[lab[t]]++;
    }
    for (int k = 0; k < kGmmK; k++)
      if (cnt[k] > 0)
        for (int j = 0; j < kDim; j++)
          g.mu[k * kDim + j] = static_cast<float>(acc[k * kDim + j] / cnt[k]);
  }
  // EM 12 轮
  std::vector<double> post, Nk;
  for (int it = 0; it < 12; it++) {
    compute_posteriors(X, T, g, &post, &Nk);
    for (int k = 0; k < kGmmK; k++) {
      const double n = Nk[k] + 1e-8;
      g.w[k] = static_cast<float>(n / T);
      for (int j = 0; j < kDim; j++) {
        double sum = 0.0;
        for (int t = 0; t < T; t++) sum += post[static_cast<size_t>(t) * kGmmK + k] * X[t * kDim + j];
        g.mu[k * kDim + j] = static_cast<float>(sum / n);
      }
    }
    for (int k = 0; k < kGmmK; k++) {
      const double n = Nk[k] + 1e-8;
      for (int j = 0; j < kDim; j++) {
        double sum = 0.0;
        for (int t = 0; t < T; t++) {
          const double df = X[t * kDim + j] - g.mu[k * kDim + j];
          sum += post[static_cast<size_t>(t) * kGmmK + k] * df * df;
        }
        g.var[k * kDim + j] = static_cast<float>(std::max(sum / n, 0.05));
      }
    }
  }
  return g;
}

Gmm map_adapt(const Gmm &ubm, const float *X, int T) {
  std::vector<double> post, Nk;
  compute_posteriors(X, T, ubm, &post, &Nk);
  Gmm m = ubm;
  const double r = 10.0;
  double wsum = 0.0;
  std::vector<double> alpha(kGmmK);
  for (int k = 0; k < kGmmK; k++) {
    alpha[k] = Nk[k] / (Nk[k] + r);
    wsum += alpha[k] * (Nk[k] / T) + (1.0 - alpha[k]) * ubm.w[k];
  }
  for (int k = 0; k < kGmmK; k++) {
    const double n = Nk[k] + 1e-8;
    const double w = alpha[k] * (Nk[k] / T) + (1.0 - alpha[k]) * ubm.w[k];
    m.w[k] = static_cast<float>(std::max(w / std::max(wsum, 1e-12), 1e-8));
    for (int j = 0; j < kDim; j++) {
      double sum = 0.0;
      for (int t = 0; t < T; t++) sum += post[static_cast<size_t>(t) * kGmmK + k] * X[t * kDim + j];
      const double emp = sum / n;
      m.mu[k * kDim + j] =
          static_cast<float>(alpha[k] * emp + (1.0 - alpha[k]) * ubm.mu[k * kDim + j]);
    }
  }
  (void)wsum;
  return m;
}

double avg_ll(const float *X, int T, const Gmm &g) {
  std::vector<double> ll(T);
  log_likelihood(X, T, g, ll.data());
  double s = 0.0;
  for (int t = 0; t < T; t++) s += ll[t];
  return s / T;
}

// ---------------- 数据库/运行时状态 ----------------

struct Speaker {
  std::string name;
  std::vector<float> frames;  // nframes * kDim
};

std::mutex g_mu;
std::condition_variable g_cv;
std::thread g_worker;
std::atomic<bool> g_run{false};
std::atomic<bool> g_enabled{false};
Config g_cfg;
std::vector<Speaker> g_spks;
Gmm g_ubm;
// 独立背景UBM：来自离线8音色统计，仅保存参数、不保存原始音频，也不含真人语料。
Gmm g_bg_ubm;
bool g_bg_ok = false;
std::vector<Gmm> g_models;
bool g_models_ok = false;
uint64_t g_model_gen = 0;

// 识别只读不可变快照：worker在锁内取shared_ptr，特征提取和整段GMM打分都在锁外；
// 回锁发布时比较generation，旧模型的迟到结果不能覆盖新模型状态。
struct Recognizer {
  std::vector<Gmm> models;
  Gmm ubm;
  std::vector<std::string> names;
  double min_score = 0.0;
  double min_margin = 0.0;
};
std::shared_ptr<const Recognizer> g_recognizer;

std::vector<int16_t> g_turn_buf;
bool g_collect = false;
// 说话中增量识别：只在当前上行会话内发布，generation防止上一轮迟到结果覆盖。
uint64_t g_turn_gen = 0;
uint64_t g_turn_live_inflight_gen = 0;
size_t g_turn_live_acc = 0;
std::vector<int16_t> g_enroll_buf;
bool g_enroll_active = false;
std::string g_enroll_name;
int g_enroll_speech_ms = 0, g_enroll_total_ms = 0;
bool g_enroll_started = false;
long long g_enroll_wall_ms = 0;
int g_enroll_state = 0;  // 0 idle | 1 recording | 2 training | 3 success | 4 failed
int g_last_enroll_speech_ms = 0, g_last_enroll_frames = 0;

// 试识别（3 秒窗口，不推 HA / 不落盘）
std::vector<int16_t> g_test_buf;
bool g_test_active = false;
int g_test_total_ms = 0, g_test_speech_ms = 0;
long long g_test_wall_ms = 0;
int g_test_state = 0;  // 0 idle | 1 recording | 2 analyzing | 3 done | 4 failed
std::string g_test_name, g_test_msg;
float g_test_score = 0.0f, g_test_margin = 0.0f;
bool g_test_match = false;

// 最近一次对话识别结果（含"未知"的最高分候选）
bool g_has_last = false;
std::string g_last_result, g_last_top;
float g_last_score = 0.0f, g_last_margin = 0.0f;

std::string g_status, g_pending_status;
bool g_status_changed = false;
std::string g_speaker, g_pending_speaker;
bool g_speaker_changed = false;

enum class JobType { Init, Turn, TurnLive, Enroll, Delete, Clear, Rename, Test };
struct Job {
  JobType type;
  std::string name;
  std::string new_name;
  uint64_t turn_gen = 0;
  int speech_ms = 0;  // Enroll：有效语音时长（给网页提示用）
  std::vector<int16_t> pcm;
};
std::deque<Job> g_jobs;

long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void set_status_locked(const std::string &s) {
  g_status = s;
  g_pending_status = s;
  g_status_changed = true;
  printf("[voiceprint] %s\n", s.c_str());
  fflush(stdout);
}

bool db_save(const std::vector<Speaker> &spks) {
  // 目录存在性：只建最后一级目录（/data/x1va 已存在）
  const std::string &p = g_cfg.db_path;
  const size_t slash = p.find_last_of('/');
  if (slash != std::string::npos && slash > 0) {
    const std::string dir = p.substr(0, slash);
#if defined(_WIN32)
    _mkdir(dir.c_str());
#else
    mkdir(dir.c_str(), 0755);
#endif
  }
  const std::string tmp = p + ".tmp";
  FILE *f = fopen(tmp.c_str(), "wb");
  if (!f) {
    printf("[voiceprint] 无法写 %s\n", tmp.c_str());
    return false;
  }
  uint32_t hdr[4] = {kMagic, kVersion, static_cast<uint32_t>(spks.size()), kDim};
  bool ok = fwrite(hdr, 4, 4, f) == 4;
  for (const auto &s : spks) {
    const uint32_t nl = static_cast<uint32_t>(s.name.size());
    const uint32_t nf = static_cast<uint32_t>(s.frames.size() / kDim);
    ok = ok && fwrite(&nl, 4, 1, f) == 1 && fwrite(s.name.data(), 1, nl, f) == nl &&
         fwrite(&nf, 4, 1, f) == 1 &&
         fwrite(s.frames.data(), sizeof(float), s.frames.size(), f) == s.frames.size();
  }
  if (ok) {
    ok = fflush(f) == 0;
#ifndef _WIN32
    if (ok && fsync(fileno(f)) != 0) ok = false;
#endif
  }
  if (fclose(f) != 0) ok = false;
  if (!ok) {
    remove(tmp.c_str());
    printf("[voiceprint] 写临时库/fsync 失败，保留旧库\n");
    return false;
  }
#if defined(_WIN32)
  remove(p.c_str());
#endif
  if (rename(tmp.c_str(), p.c_str()) != 0) {
    printf("[voiceprint] rename 失败 %s\n", p.c_str());
    remove(tmp.c_str());
    return false;
  }
#ifndef _WIN32
  // 目录项也落盘，掉电后rename不会悬空；失败只影响极强断电保证，不回滚已成功的新库。
  if (slash != std::string::npos && slash > 0) {
    const std::string dir = p.substr(0, slash);
    int dfd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (dfd >= 0) { (void)fsync(dfd); close(dfd); }
  }
#endif
  return true;
}

void db_load_locked() {
  g_spks.clear();
  FILE *f = fopen(g_cfg.db_path.c_str(), "rb");
  if (!f) return;
  struct stat st{};
  if (fstat(fileno(f), &st) != 0 || st.st_size < 16) {
    printf("[voiceprint] 数据库为空/无法stat，忽略\n");
    fclose(f);
    return;
  }
  const int64_t file_size = static_cast<int64_t>(st.st_size);
  uint32_t hdr[4] = {0, 0, 0, 0};
  if (fread(hdr, 4, 4, f) != 4 || hdr[0] != kMagic || hdr[1] != kVersion || hdr[3] != kDim) {
    printf("[voiceprint] 现有数据库格式不符，忽略: %s\n", g_cfg.db_path.c_str());
    fclose(f);
    return;
  }
  if (hdr[2] > 32) {
    printf("[voiceprint] 数据库成员数异常(%u)，忽略\n", hdr[2]);
    fclose(f);
    return;
  }
  std::vector<Speaker> loaded;
  bool corrupt = false;
  for (unsigned i = 0; i < hdr[2]; i++) {
    uint32_t nl = 0, nf = 0;
    if (fread(&nl, 4, 1, f) != 1 || nl == 0 || nl > 128) { corrupt = true; break; }
    const int64_t p0 = ftello(f);
    if (p0 < 0 || p0 + 4 > file_size) { corrupt = true; break; }
    std::string name(nl, '\0');
    if (fread(&name[0], 1, nl, f) != nl) { corrupt = true; break; }
    if (fread(&nf, 4, 1, f) != 1 || nf == 0 ||
        nf > static_cast<uint32_t>(kMaxFramesPerSpk)) { corrupt = true; break; }
    const uint64_t bytes = static_cast<uint64_t>(nf) * kDim * sizeof(float);
    const int64_t p1 = ftello(f);
    if (p1 < 0 || bytes > static_cast<uint64_t>(file_size - p1)) { corrupt = true; break; }
    std::vector<float> fr(static_cast<size_t>(nf) * kDim);
    if (fread(fr.data(), sizeof(float), fr.size(), f) != fr.size()) { corrupt = true; break; }
    loaded.push_back({name, std::move(fr)});
  }
  fclose(f);
  if (corrupt) {
    printf("[voiceprint] 数据库损坏/截断，整库忽略并保留文件待人工处理\n");
    return;
  }
  g_spks = std::move(loaded);
  printf("[voiceprint] 已载入 %zu 个声纹\n", g_spks.size());
}

struct Models {
  Gmm ubm;
  std::vector<Gmm> models;
  bool ok = false;
};

bool load_bg_ubm(const std::string &path, Gmm *out) {
  FILE *f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  constexpr uint32_t kBgMagic = 0x314D4255u;  // little-endian "UBM1"
  constexpr uint32_t kBgVersion = 1;
  uint32_t hdr[4]{};
  bool ok = std::fread(hdr, sizeof(uint32_t), 4, f) == 4 && hdr[0] == kBgMagic &&
            hdr[1] == kBgVersion && hdr[2] == static_cast<uint32_t>(kGmmK) &&
            hdr[3] == static_cast<uint32_t>(kDim);
  Gmm g;
  g.w.resize(kGmmK);
  g.mu.resize(static_cast<size_t>(kGmmK) * kDim);
  g.var.resize(static_cast<size_t>(kGmmK) * kDim);
  if (ok) {
    ok = std::fread(g.w.data(), sizeof(float), g.w.size(), f) == g.w.size() &&
         std::fread(g.mu.data(), sizeof(float), g.mu.size(), f) == g.mu.size() &&
         std::fread(g.var.data(), sizeof(float), g.var.size(), f) == g.var.size();
  }
  std::fclose(f);
  if (!ok) return false;
  double wsum = 0.0;
  for (int k = 0; k < kGmmK; ++k) {
    if (!std::isfinite(g.w[k]) || g.w[k] <= 0.0f) return false;
    wsum += g.w[k];
    for (int d = 0; d < kDim; ++d) {
      const size_t i = static_cast<size_t>(k) * kDim + d;
      if (!std::isfinite(g.mu[i]) || !std::isfinite(g.var[i]) || g.var[i] <= 0.0f) return false;
    }
  }
  if (wsum < 0.99 || wsum > 1.01) return false;
  *out = std::move(g);
  return true;
}

bool build_models(const std::vector<Speaker> &spks, std::vector<Gmm> *models, Gmm *ubm,
                  const Gmm *background) {
  models->clear();
  size_t total = 0;
  for (const auto &s : spks) total += s.frames.size() / kDim;
  if (spks.empty() || total < 60) return false;
  std::vector<float> X;
  X.reserve(total * kDim);
  for (const auto &s : spks) X.insert(X.end(), s.frames.begin(), s.frames.end());
  // 有独立背景时固定UBM，不再把成员语料混入背景：单人也能得到有意义的LLR，
  // 新增/删除成员只重建各成员MAP模型，打分尺度保持稳定。
  *ubm = background ? *background : train_gmm(X.data(), static_cast<int>(total));
  models->reserve(spks.size());
  for (const auto &s : spks) {
    const int T = static_cast<int>(s.frames.size() / kDim);
    models->push_back(map_adapt(*ubm, s.frames.data(), T));
  }
  return true;
}

// 调用方必须持g_mu。仅做短拷贝/共享指针绑定，不做GMM计算。
std::shared_ptr<const Recognizer> make_recognizer_locked() {
  if (g_spks.empty() || !g_models_ok || g_models.empty() || g_models.size() != g_spks.size())
    return nullptr;
  auto r = std::make_shared<Recognizer>();
  r->models = g_models;
  r->ubm = g_ubm;
  r->names.reserve(g_spks.size());
  for (const auto &s : g_spks) r->names.push_back(s.name);
  r->min_score = g_cfg.min_score;
  r->min_margin = g_cfg.min_margin;
  return r;
}

void refresh_recognizer_locked() {
  g_recognizer = make_recognizer_locked();
  ++g_model_gen;
}

// 识别：返回名称或"未知"；top1/margin 回填；top_name 返回最高分候选（即使低于阈值）
// r为null表示当前未录入/模型不可用。纯读不可变快照，不访问全局g_models/g_ubm/g_cfg。
std::string identify_pcm_impl(const int16_t *pcm, size_t n, const Recognizer *r, float *top1,
                              float *margin, int *nframes, std::string *top_name) {
  std::vector<float> F;
  const int T = extract_features(pcm, n, &F);
  if (nframes) *nframes = T;
  if (top1) *top1 = 0.0f;
  if (margin) *margin = 0.0f;
  if (top_name) top_name->clear();
  if (T < 20) return "";
  if (r == nullptr || r->models.empty() || r->models.size() != r->names.size()) return "未知";
  const double ub = avg_ll(F.data(), T, r->ubm);
  double best = -1e300, second = -1e300;
  int bi = -1;
  for (size_t i = 0; i < r->models.size(); i++) {
    const double sc = avg_ll(F.data(), T, r->models[i]) - ub;
    if (sc > best) {
      second = best;
      best = sc;
      bi = static_cast<int>(i);
    } else if (sc > second) {
      second = sc;
    }
  }
  if (bi < 0) return "未知";
  if (top_name) *top_name = r->names[static_cast<size_t>(bi)];
  if (top1) *top1 = static_cast<float>(best);
  if (margin) *margin = static_cast<float>(r->models.size() > 1 ? best - second : best);
  if (best < r->min_score) return "未知";
  if (r->models.size() > 1 && best - second < r->min_margin) return "未知";
  return r->names[static_cast<size_t>(bi)];
}

void worker_main() {
#if !defined(_WIN32)
  // 叮咚适配：Linux 的 nice 按线程生效，只降低声纹训练/识别 worker 的 CPU 竞争，
  // 让唤醒、AEC、统一 audio_bus 与网络控制线程优先获得 CPU；主线程优先级不变。
  errno = 0;
  const int worker_nice = nice(12);
  printf("[voiceprint] worker nice -> %d%s\n", worker_nice, worker_nice < 0 ? "（设置失败）" : "");
  fflush(stdout);
#endif
  while (true) {
    Job j;
    {
      std::unique_lock<std::mutex> lk(g_mu);
      g_cv.wait(lk, [] { return !g_run.load() || !g_jobs.empty(); });
      if (!g_run.load()) break;
      j = std::move(g_jobs.front());
      g_jobs.pop_front();
    }
    if (j.type == JobType::Init) {
      // 叮咚适配：启动时只同步读库，耗时的 UBM/GMM 重建放到 worker，避免阻塞
      // 宿主进入小智/ESPHome/HA 服务。Init 是首个任务，后续任务按队列顺序执行。
      std::vector<Speaker> snap;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        snap = g_spks;
      }
      std::vector<Gmm> models;
      Gmm ubm;
      const bool built =
          !snap.empty() && build_models(snap, &models, &ubm, g_bg_ok ? &g_bg_ubm : nullptr);
      std::lock_guard<std::mutex> lk(g_mu);
      g_models = std::move(models);
      g_ubm = ubm;
      g_models_ok = built;
      refresh_recognizer_locked();
      if (!built)
        set_status_locked("声纹模型加载失败（可删除成员后重新录入）");
      else
        set_status_locked("就绪：" + std::to_string(snap.size()) + " 人");
    } else if (j.type == JobType::Turn || j.type == JobType::TurnLive) {
      const bool live = j.type == JobType::TurnLive;
      float top1 = 0, margin = 0;
      int nf = 0;
      std::string who, top;
      std::shared_ptr<const Recognizer> rec;
      uint64_t rec_gen = 0;
      bool valid = false;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        if (live && g_turn_live_inflight_gen == j.turn_gen) g_turn_live_inflight_gen = 0;
        valid = j.turn_gen == g_turn_gen && (!live || g_collect);
        if (valid) {
          rec = g_recognizer;
          rec_gen = g_model_gen;
        }
      }
      // 特征提取和GMM打分可能耗时，全部在g_mu之外；feed采集只做短锁入队。
      if (valid) who = identify_pcm_impl(j.pcm.data(), j.pcm.size(), rec.get(), &top1, &margin, &nf, &top);
      // 说话中暂定结果至少需要约0.4秒选帧；最终Turn仍沿用原阈值。
      if (live && nf < 40) who.clear();
      {
        std::lock_guard<std::mutex> lk(g_mu);
        // 训练/删除/改名可能已提交新模型：旧快照的迟到结果只丢弃，不发布说话人。
        if (valid && rec_gen == g_model_gen && j.turn_gen == g_turn_gen && !who.empty()) {
          g_has_last = true;
          g_last_result = who;
          g_last_top = top.empty() ? who : top;
          g_last_score = top1;
          g_last_margin = margin;
          g_speaker = who;
          g_pending_speaker = who;
          g_speaker_changed = true;
          printf("[voiceprint] %s: %s (top1=%.2f margin=%.2f frames=%d)\n",
                 live ? "说话中识别" : "识别", who.c_str(), top1, margin, nf);
          fflush(stdout);
        } else {
          who.clear();
        }
      }
    } else if (j.type == JobType::Enroll) {
      std::vector<float> F;
      const int T = extract_features(j.pcm.data(), j.pcm.size(), &F);
      if (T < 40) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_enroll_state = 4;
        set_status_locked("录入失败：语音太短或太小（请靠近音箱，说 2~3 句话）");
        continue;
      }
      std::vector<Speaker> snap;
      std::string err;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        // 全程只改候选快照；保存/建模成功前绝不修改在线成员/模型。
        snap = g_spks;
        int found = -1;
        for (size_t i = 0; i < snap.size(); i++)
          if (snap[i].name == j.name) found = static_cast<int>(i);
        if (found < 0 && static_cast<int>(snap.size()) >= g_cfg.max_speakers) {
          err = "录入失败：已达 8 人上限（先 delete 旧成员）";
        } else {
          if (found < 0) {
            snap.push_back({j.name, {}});
            found = static_cast<int>(snap.size()) - 1;
          }
          auto &fr = snap[found].frames;
          fr.insert(fr.end(), F.begin(), F.end());
          const size_t maxf = static_cast<size_t>(kMaxFramesPerSpk) * kDim;
          if (fr.size() > maxf) fr.erase(fr.begin(), fr.begin() + (fr.size() - maxf));
        }
      }
      if (!err.empty()) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_enroll_state = 4;
        set_status_locked(err);
        continue;
      }
      std::vector<Gmm> models;
      Gmm ubm;
      // 先算新模型再原子落盘；任一失败旧g_spks/g_models保持原样可继续识别。
      const bool built = build_models(snap, &models, &ubm, g_bg_ok ? &g_bg_ubm : nullptr);
      const bool saved = built && db_save(snap);
      if (!saved || !built) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_enroll_state = 4;
        set_status_locked(!built ? "录入失败：模型训练失败（未改动声纹库）"
                                 : "录入失败：写文件失败（未改动现有声纹）");
        continue;
      }
      {
        std::lock_guard<std::mutex> lk(g_mu);
        g_spks = std::move(snap);
        g_models = std::move(models);
        g_ubm = ubm;
        g_models_ok = true;
        refresh_recognizer_locked();
        g_enroll_state = 3;
        g_last_enroll_speech_ms = j.speech_ms;
        g_last_enroll_frames = T;
        char buf[192];
        snprintf(buf, sizeof(buf), "已录入 %s（语音 %.1f 秒，%d 帧，共 %zu 人）", j.name.c_str(),
                 j.speech_ms / 1000.0, T, g_spks.size());
        set_status_locked(buf);
      }
    } else if (j.type == JobType::Delete || j.type == JobType::Clear) {
      std::vector<Speaker> snap;
      std::string err;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        snap = g_spks;
        if (j.type == JobType::Clear) {
          snap.clear();
        } else {
          bool removed = false;
          for (auto it = snap.begin(); it != snap.end(); ++it) {
            if (it->name == j.name) {
              snap.erase(it);
              removed = true;
              break;
            }
          }
          if (!removed) err = "删除失败：没有 " + j.name;
        }
      }
      if (!err.empty()) {
        std::lock_guard<std::mutex> lk(g_mu);
        set_status_locked(err);
        continue;
      }
      std::vector<Gmm> models;
      Gmm ubm;
      const bool built =
          !snap.empty() && build_models(snap, &models, &ubm, g_bg_ok ? &g_bg_ubm : nullptr);
      // 全清/删最后一人是合法空库：built=false只是无模型可识别，不需要保存旧模型。
      const bool saved = db_save(snap);
      if (!saved) {
        std::lock_guard<std::mutex> lk(g_mu);
        set_status_locked(j.type == JobType::Clear ? "清空失败：写文件失败（现有声纹未改动）"
                                                   : "删除失败：写文件失败（现有声纹未改动）");
        continue;
      }
      std::lock_guard<std::mutex> lk(g_mu);
      g_spks = std::move(snap);
      g_models = std::move(models);
      g_ubm = ubm;
      g_models_ok = built;
      refresh_recognizer_locked();
      if (j.type == JobType::Clear)
        set_status_locked("已清空所有声纹");
      else
        set_status_locked(built ? "已删除 " + j.name
                                : "已删除 " + j.name + "（剩余成员不足，识别模型暂不可用）");
    } else if (j.type == JobType::Rename) {
      std::vector<Speaker> snap;
      int idx = -1;
      std::string err;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        for (size_t i = 0; i < g_spks.size(); i++) {
          if (g_spks[i].name == j.name) idx = static_cast<int>(i);
          if (g_spks[i].name == j.new_name && g_spks[i].name != j.name)
            err = "改名失败：已存在同名成员 " + j.new_name;
        }
        if (idx < 0) err = "改名失败：没有成员 " + j.name;
        if (err.empty()) {
          snap = g_spks;
          snap[idx].name = j.new_name;
        }
      }
      if (!err.empty()) {
        std::lock_guard<std::mutex> lk(g_mu);
        set_status_locked(err);
        continue;
      }
      const bool saved = db_save(snap);
      std::lock_guard<std::mutex> lk(g_mu);
      if (!saved) {
        set_status_locked("改名失败：写文件失败");
      } else {
        if (idx >= 0 && idx < static_cast<int>(g_spks.size())) g_spks[idx].name = j.new_name;
        refresh_recognizer_locked();
        set_status_locked("已改名：" + j.name + " → " + j.new_name);
      }
    } else if (j.type == JobType::Test) {
      float top1 = 0, margin = 0;
      int nf = 0;
      std::string who, top;
      std::shared_ptr<const Recognizer> rec;
      uint64_t rec_gen = 0;
      {
        std::lock_guard<std::mutex> lk(g_mu);
        rec = g_recognizer;
        rec_gen = g_model_gen;
      }
      who = identify_pcm_impl(j.pcm.data(), j.pcm.size(), rec.get(), &top1, &margin, &nf, &top);
      {
        std::lock_guard<std::mutex> lk(g_mu);
        if (rec_gen != g_model_gen) {
          g_test_state = 4;
          g_test_name.clear();
          g_test_score = g_test_margin = 0.0f;
          g_test_match = false;
          g_test_msg = "模型已更新，请重新试识别";
          continue;
        }
        g_test_name = top;
        g_test_score = top1;
        g_test_margin = margin;
        g_test_match = (!who.empty() && who != "未知");
        if (nf < 20) {
          g_test_state = 4;
          g_test_msg = "说话时间太短或太小（至少约 0.5 秒）";
        } else {
          g_test_state = 3;
          g_test_msg = g_test_match ? "通过" : "未通过（低于当前阈值或区分度不足）";
        }
        printf("[voiceprint] 试识别: top=%s score=%.3f margin=%.3f match=%d frames=%d\n",
               top.c_str(), top1, margin, g_test_match ? 1 : 0, nf);
        fflush(stdout);
      }
    }
  }
}

}  // namespace

bool start(const Config &cfg) {
  if (g_run.load()) return true;
  init_tables();
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_cfg = cfg;
    g_status.clear();
    g_status_changed = false;
    g_pending_status.clear();
    g_speaker.clear();
    g_pending_speaker.clear();
    g_speaker_changed = false;
    g_turn_buf.clear();
    g_enroll_buf.clear();
    g_test_buf.clear();
    g_enroll_active = false;
    g_test_active = false;
    g_enroll_state = 0;
    g_test_state = 0;
    g_enroll_name.clear();
    g_last_enroll_speech_ms = g_last_enroll_frames = 0;
    g_test_name.clear();
    g_test_msg.clear();
    g_test_score = g_test_margin = 0.0f;
    g_test_match = false;
    g_has_last = false;
    g_last_result.clear();
    g_last_top.clear();
    g_last_score = g_last_margin = 0.0f;
    g_collect = false;
    g_turn_gen = 0;
    g_turn_live_inflight_gen = 0;
    g_turn_live_acc = 0;
    g_jobs.clear();
    g_bg_ok = false;
    g_bg_ubm = Gmm();
    const size_t slash = cfg.db_path.find_last_of('/');
    const std::string bg_path =
        (slash == std::string::npos ? std::string() : cfg.db_path.substr(0, slash + 1)) + "ubm.bin";
    g_bg_ok = load_bg_ubm(bg_path, &g_bg_ubm);
    db_load_locked();
    g_models.clear();
    g_ubm = Gmm();
    g_models_ok = false;
    g_recognizer.reset();
    ++g_model_gen;
    const bool need_async_init = !g_spks.empty();
    if (g_spks.empty())
      g_status = "未录入声纹（点「录入声纹」或命令文件 enroll）";
    else
      g_status = "正在后台加载声纹模型（" + std::to_string(g_spks.size()) + " 人）…";
    if (need_async_init) {
      Job j;
      j.type = JobType::Init;
      g_jobs.push_back(std::move(j));
    }
    printf("[voiceprint] 启动：%zu 人，模型后台重建=%d，min_score=%.2f min_margin=%.2f db=%s 背景UBM=%s\n",
           g_spks.size(), need_async_init ? 1 : 0, g_cfg.min_score, g_cfg.min_margin,
           g_cfg.db_path.c_str(), g_bg_ok ? "独立" : "回退-录入语料池");
  }
  g_enabled.store(true);
  g_run.store(true);
  g_worker = std::thread(worker_main);
  return true;
}

void stop() {
  if (!g_run.exchange(false)) return;
  g_cv.notify_all();
  if (g_worker.joinable()) g_worker.join();
  g_enabled.store(false);
  std::lock_guard<std::mutex> lk(g_mu);
  g_jobs.clear();
  g_turn_buf.clear();
  g_enroll_buf.clear();
  g_test_buf.clear();
  g_enroll_active = false;
  g_test_active = false;
}

bool enabled() { return g_enabled.load(); }

void feed(const int16_t *pcm, size_t frames) {
  if (!g_enabled.load() || pcm == nullptr || frames == 0) return;
  double acc = 0.0;
  for (size_t i = 0; i < frames; i++) acc += static_cast<double>(pcm[i]) * pcm[i];
  const double rms = std::sqrt(acc / frames);
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_collect) {
    g_turn_buf.insert(g_turn_buf.end(), pcm, pcm + frames);
    const size_t cap = static_cast<size_t>(kRate) * 16;  // 最多 16 秒
    if (g_turn_buf.size() > cap)
      g_turn_buf.erase(g_turn_buf.begin(), g_turn_buf.begin() + (g_turn_buf.size() - cap));
    // 实时上行每20ms一块：累计满1秒后提交暂定识别，之后约每秒一次。
    // 仅在worker空闲时提交，低优先级推理来不及就跳过暂定更新，绝不阻塞采集。
    if (g_models_ok && g_turn_live_inflight_gen != g_turn_gen && !g_enroll_active &&
        !g_test_active) {
      g_turn_live_acc += frames;
      if (g_turn_live_acc >= static_cast<size_t>(kRate) && g_turn_buf.size() >= static_cast<size_t>(kRate)) {
        Job j;
        j.type = JobType::TurnLive;
        j.turn_gen = g_turn_gen;
        j.pcm = g_turn_buf;
        g_turn_live_inflight_gen = g_turn_gen;
        g_turn_live_acc = 0;
        g_jobs.push_back(std::move(j));
        g_cv.notify_one();
      }
    }
  }
  if (g_enroll_active) {
    g_enroll_buf.insert(g_enroll_buf.end(), pcm, pcm + frames);
    const int chunk_ms = static_cast<int>(frames * 1000 / kRate);
    g_enroll_total_ms += chunk_ms;
    if (rms > 200.0) {
      g_enroll_started = true;
      g_enroll_speech_ms += chunk_ms;
    }
    // 固定 5 秒窗口：期间说话/停顿都保留，不再「说完静音 0.9 秒就提前结束」
    if (g_enroll_total_ms >= kEnrollWindowMs) {
      g_enroll_active = false;
      Job j;
      j.type = JobType::Enroll;
      j.name = g_enroll_name;
      if (!g_enroll_started || g_enroll_speech_ms < kEnrollMinSpeechMs) {
        g_enroll_state = 4;
        if (!g_enroll_started || g_enroll_speech_ms == 0) {
          g_pending_status = "录入失败：没有检测到说话（请靠近音箱，说 2~3 句话）";
        } else {
          char mb[160];
          snprintf(mb, sizeof(mb),
                   "录入失败：有效语音太少（%.1f 秒，至少 1 秒），请靠近音箱说 2~3 句话",
                   g_enroll_speech_ms / 1000.0);
          g_pending_status = mb;
        }
        g_status = g_pending_status;
        g_status_changed = true;
        printf("[voiceprint] %s\n", g_status.c_str());
        fflush(stdout);
      } else {
        g_enroll_state = 2;  // 已交给 worker 训练
        j.speech_ms = g_enroll_speech_ms;
        j.pcm.swap(g_enroll_buf);
        g_jobs.push_back(std::move(j));
        g_cv.notify_one();
      }
      g_enroll_buf.clear();
    }
  }
  if (g_test_active) {
    g_test_buf.insert(g_test_buf.end(), pcm, pcm + frames);
    const int chunk_ms = static_cast<int>(frames * 1000 / kRate);
    g_test_total_ms += chunk_ms;
    if (rms > 200.0) g_test_speech_ms += chunk_ms;
    if (g_test_total_ms >= kTestWindowMs) {
      g_test_active = false;
      if (g_test_speech_ms < kTestMinSpeechMs) {
        g_test_state = 4;
        g_test_match = false;
        g_test_name.clear();
        g_test_score = g_test_margin = 0.0f;
        g_test_msg = (g_test_speech_ms == 0) ? "没有检测到说话（请靠近音箱）"
                                              : "说话时间太短（至少约 0.5 秒）";
        set_status_locked("试识别失败：" + g_test_msg);
      } else {
        g_test_state = 2;  // 已交给 worker 评分
        Job j;
        j.type = JobType::Test;
        j.pcm.swap(g_test_buf);
        g_jobs.push_back(std::move(j));
        g_cv.notify_one();
      }
      g_test_buf.clear();
    }
  }
}

void set_collect(bool on) {
  if (!g_enabled.load()) return;
  std::lock_guard<std::mutex> lk(g_mu);
  if (on) {
    if (!g_collect) ++g_turn_gen;
    g_collect = true;
    g_turn_buf.clear();
    g_turn_live_acc = 0;
  } else if (g_collect) {
    g_collect = false;
    g_turn_live_acc = 0;
    if (g_turn_buf.size() >= 4000) {  // ≥0.25s 才识别（短指令也能提取）
      Job j;
      j.type = JobType::Turn;
      j.turn_gen = g_turn_gen;
      j.pcm.swap(g_turn_buf);
      g_jobs.push_back(std::move(j));
      g_cv.notify_one();
    } else {
      g_turn_buf.clear();
    }
  }
}

void on_turn_end() { set_collect(false); }

bool enrolling() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_enroll_active;
}
bool wants_audio() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_enroll_active || g_test_active;
}

bool begin_enroll(const std::string &name) {
  if (!g_enabled.load() || name.empty()) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_enroll_active || g_test_active || g_enroll_state == 2 || g_test_state == 2) {
    set_status_locked("正在录入/试识别或生成模型中，请稍等");
    return false;
  }
  if (!g_spks.empty() && !g_models_ok) {
    set_status_locked("声纹模型仍在后台加载，请稍等再录入");
    return false;
  }
  bool exists = false;
  for (const auto &sp : g_spks)
    if (sp.name == name) {
      exists = true;
      break;
    }
  if (!exists && static_cast<int>(g_spks.size()) >= g_cfg.max_speakers) {
    set_status_locked("录入失败：已达 8 人上限（请先删除旧成员）");
    return false;
  }
  g_enroll_name = name.substr(0, 64);
  g_enroll_buf.clear();
  g_enroll_speech_ms = g_enroll_total_ms = 0;
  g_enroll_started = false;
  g_enroll_wall_ms = now_ms();
  g_enroll_active = true;
  g_enroll_state = 1;
  char buf[192];
  snprintf(buf, sizeof(buf), "请说 2~3 句话录入声纹：%s（采集 5 秒）", g_enroll_name.c_str());
  set_status_locked(buf);
  return true;
}

bool begin_test() {
  if (!g_enabled.load()) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_enroll_active || g_test_active || g_enroll_state == 2 || g_test_state == 2) {
    set_status_locked("正在录入/试识别或生成模型中，请稍等");
    return false;
  }
  if (g_spks.empty() || !g_models_ok) {
    g_test_state = 4;
    g_test_match = false;
    g_test_name.clear();
    g_test_score = g_test_margin = 0.0f;
    g_test_msg = g_spks.empty() ? "还没有录入任何声纹，请先录入" : "声纹模型未就绪";
    set_status_locked("试识别失败：" + g_test_msg);
    return false;
  }
  g_test_buf.clear();
  g_test_total_ms = g_test_speech_ms = 0;
  g_test_wall_ms = now_ms();
  g_test_active = true;
  g_test_state = 1;
  g_test_msg.clear();
  set_status_locked("试识别：请说一句话（采集 3 秒）");
  return true;
}

bool rename_speaker(const std::string &old_name, const std::string &new_name) {
  if (!g_enabled.load() || old_name.empty() || new_name.empty()) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_enroll_active || g_test_active || g_enroll_state == 2 || g_test_state == 2) {
    set_status_locked("正在录入/试识别中，请稍后再改名");
    return false;
  }
  Job j;
  j.type = JobType::Rename;
  j.name = old_name;
  j.new_name = new_name.substr(0, 64);
  g_jobs.push_back(std::move(j));
  g_cv.notify_one();
  return true;
}

bool clear_all() {
  if (!g_enabled.load()) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_enroll_active || g_test_active || g_enroll_state == 2 || g_test_state == 2) {
    set_status_locked("正在录入/试识别中，请稍后再试");
    return false;
  }
  Job j;
  j.type = JobType::Clear;
  g_jobs.push_back(std::move(j));
  g_cv.notify_one();
  return true;
}

bool busy() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_enroll_active || g_test_active || g_enroll_state == 2 || g_test_state == 2;
}

void web_state(WebState *out) {
  if (out == nullptr) return;
  *out = WebState();
  std::lock_guard<std::mutex> lk(g_mu);
  out->enroll_state = g_enroll_state;
  out->enroll_name = g_enroll_name;
  out->progress_ms = g_enroll_active ? g_enroll_total_ms : 0;
  out->speech_ms = g_enroll_active ? g_enroll_speech_ms : 0;
  out->window_ms = kEnrollWindowMs;
  out->last_enroll_speech_ms = g_last_enroll_speech_ms;
  out->last_enroll_frames = g_last_enroll_frames;

  out->test_state = g_test_state;
  out->test_progress_ms = g_test_active ? g_test_total_ms : 0;
  out->test_window_ms = kTestWindowMs;
  out->test_speech_ms = g_test_active ? g_test_speech_ms : 0;
  out->test_name = g_test_name;
  out->test_score = g_test_score;
  out->test_margin = g_test_margin;
  out->test_match = g_test_match;
  out->test_msg = g_test_msg;

  out->status = g_status;
  out->current_speaker = g_speaker;
  out->min_score = g_cfg.min_score;
  out->min_margin = g_cfg.min_margin;
  for (const auto &sp : g_spks) {
    WebSpeaker w;
    w.name = sp.name;
    w.frames = static_cast<int>(sp.frames.size() / kDim);
    out->speakers.push_back(std::move(w));
  }
  out->has_last = g_has_last;
  out->last_result = g_last_result;
  out->last_top = g_last_top;
  out->last_score = g_last_score;
  out->last_margin = g_last_margin;
}

bool begin_enroll_auto(std::string *used_name) {
  if (!g_enabled.load()) return false;
  std::string pick;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    for (int i = 1; i <= g_cfg.max_speakers; i++) {
      const std::string cand = "成员" + std::to_string(i);
      bool exists = false;
      for (const auto &sp : g_spks)
        if (sp.name == cand) exists = true;
      if (!exists) {
        pick = cand;
        break;
      }
    }
    if (pick.empty()) {
      set_status_locked("录入失败：8 个位置已满（先 delete 旧成员）");
      return false;
    }
  }
  if (used_name) *used_name = pick;
  return begin_enroll(pick);
}

bool delete_speaker(const std::string &name) {
  if (!g_enabled.load() || name.empty()) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  Job j;
  j.type = JobType::Delete;
  j.name = name;
  g_jobs.push_back(std::move(j));
  g_cv.notify_one();
  return true;
}

std::string speaker_list_locked();

void tick() {
  if (!g_enabled.load()) return;
  static long long last_poll = 0;
  const long long now = now_ms();
  if (now - last_poll < 500) return;
  last_poll = now;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_enroll_active && g_enroll_wall_ms > 0 && now - g_enroll_wall_ms > kEnrollWallMs) {
      g_enroll_active = false;
      g_enroll_buf.clear();
      g_enroll_state = 4;
      set_status_locked("录入超时：10 秒内没有收到麦克风音频");
    }
    if (g_test_active && g_test_wall_ms > 0 && now - g_test_wall_ms > kTestWallMs) {
      g_test_active = false;
      g_test_buf.clear();
      g_test_state = 4;
      g_test_match = false;
      g_test_name.clear();
      g_test_score = g_test_margin = 0.0f;
      g_test_msg = "超时：没有收到麦克风音频";
      set_status_locked("试识别失败：超时，没有收到麦克风音频");
    }
  }
  const char *path = "/data/x1va/voiceprint_cmd";
  FILE *f = fopen(path, "r");
  if (!f) return;
  char buf[512];
  std::vector<std::string> cmds;
  while (fgets(buf, sizeof(buf), f)) {
    std::string l(buf);
    while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
    if (!l.empty()) cmds.push_back(l);
  }
  fclose(f);
  remove(path);
  for (const auto &l : cmds) {
    if (l == "list") {
      std::lock_guard<std::mutex> lk(g_mu);
      set_status_locked("声纹列表(" + std::to_string(g_spks.size()) + ")：" + speaker_list_locked());
    } else if (l.rfind("enroll ", 0) == 0) {
      begin_enroll(l.substr(7));
    } else if (l.rfind("delete ", 0) == 0) {
      delete_speaker(l.substr(7));
    } else if (l == "clear") {
      std::lock_guard<std::mutex> lk(g_mu);
      Job j;
      j.type = JobType::Clear;
      g_jobs.push_back(std::move(j));
      g_cv.notify_one();
    }
  }
}

bool take_result(std::string *speaker) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_speaker_changed) return false;
  if (speaker) *speaker = g_pending_speaker;
  g_speaker_changed = false;
  return true;
}
bool take_status(std::string *status) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_status_changed) return false;
  if (status) *status = g_pending_status;
  g_status_changed = false;
  return true;
}
std::string status_text() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_status;
}
std::string speaker_text() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_speaker;
}
std::string speaker_list_locked() {
  std::string out;
  for (size_t i = 0; i < g_spks.size(); i++) {
    if (i) out += "，";
    out += g_spks[i].name;
  }
  return out.empty() ? "（空）" : out;
}
std::string speaker_list() {
  std::lock_guard<std::mutex> lk(g_mu);
  return speaker_list_locked();
}

namespace test {
bool enroll_pcm(const std::string &name, const int16_t *pcm, size_t n, std::string *msg) {
  if (!g_enabled.load()) return false;
  std::vector<float> F;
  const int T = extract_features(pcm, n, &F);
  if (T < 20) {
    if (msg) *msg = "too short";
    return false;
  }
  std::lock_guard<std::mutex> lk(g_mu);
  std::vector<Speaker> snap = g_spks;
  int found = -1;
  for (size_t i = 0; i < snap.size(); i++)
    if (snap[i].name == name) found = static_cast<int>(i);
  if (found < 0) {
    if (static_cast<int>(snap.size()) >= g_cfg.max_speakers) return false;
    snap.push_back({name, {}});
    found = static_cast<int>(snap.size()) - 1;
  }
  auto &fr = snap[found].frames;
  fr.insert(fr.end(), F.begin(), F.end());
  const size_t maxf = static_cast<size_t>(kMaxFramesPerSpk) * kDim;
  if (fr.size() > maxf) fr.erase(fr.begin(), fr.begin() + (fr.size() - maxf));
  std::vector<Gmm> models;
  Gmm ubm;
  const bool built = build_models(snap, &models, &ubm, g_bg_ok ? &g_bg_ubm : nullptr);
  if (!built || !db_save(snap)) {
    if (msg) *msg = !built ? "build failed; old db kept" : "save failed; old db kept";
    return false;
  }
  g_spks = std::move(snap);
  g_models = std::move(models);
  g_ubm = ubm;
  g_models_ok = true;
  refresh_recognizer_locked();
  if (msg) *msg = "ok";
  return true;
}
bool identify_pcm(const int16_t *pcm, size_t n, std::string *out, float *top1, float *margin) {
  if (!g_enabled.load()) return false;
  std::shared_ptr<const Recognizer> rec;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    rec = g_recognizer;
  }
  int nf = 0;
  std::string who = identify_pcm_impl(pcm, n, rec.get(), top1, margin, &nf, nullptr);
  if (out) *out = who;
  return !who.empty();
}
}  // namespace test

}  // namespace voiceprint
