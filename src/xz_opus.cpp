#include "xz_opus.h"

#include "xz_log.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#ifdef XZ_USE_SYSTEM_OPUS
#include <dlfcn.h>
struct OpusEncoder;
struct OpusDecoder;
#else
#include <opus.h>
#endif

namespace xz_opus {
namespace {

// opus_defines.h 的公开常量（不 include 头也能用）
constexpr int kAppVoip = 2048;
constexpr int kSetBitrate = 4002;
constexpr int kSetVbr = 4006;
constexpr int kSetComplexity = 4010;
constexpr int kSetInbandFec = 4012;
constexpr int kSetPacketLoss = 4014;
constexpr int kSetDtx = 4016;
constexpr int kSetSignal = 4024;
constexpr int kSignalVoice = 3001;

std::string g_err = "no error";

void set_err(const char *s) {
  g_err = (s != nullptr) ? s : "unknown";
}

#ifdef XZ_USE_SYSTEM_OPUS

struct Api {
  bool ok = false;
  void *lib = nullptr;
  OpusEncoder *(*encoder_create)(int, int, int, int *) = nullptr;
  int (*encoder_ctl)(OpusEncoder *, int, ...) = nullptr;
  int (*encode)(OpusEncoder *, const int16_t *, int, uint8_t *, int) = nullptr;
  void (*encoder_destroy)(OpusEncoder *) = nullptr;
  OpusDecoder *(*decoder_create)(int, int, int *) = nullptr;
  int (*decode)(OpusDecoder *, const uint8_t *, int, int16_t *, int, int) = nullptr;
  void (*decoder_destroy)(OpusDecoder *) = nullptr;
  const char *(*strerror)(int) = nullptr;
};

template <typename Fn>
bool sym(void *h, const char *name, Fn *out) {
  void *p = ::dlsym(h, name);
  if (p == nullptr) return false;
  *out = reinterpret_cast<Fn>(p);
  return true;
}

Api &api() {
  static Api a;
  static std::once_flag once;
  std::call_once(once, [] {
    const char *names[] = {"libopus.so.0", "libopus.so.1", "libopus.so"};
    for (const char *n : names) {
      a.lib = ::dlopen(n, RTLD_NOW | RTLD_GLOBAL);
      if (a.lib != nullptr) {
        xz_log::info("opus: loaded %s", n);
        break;
      }
    }
    if (a.lib == nullptr) {
      set_err("libopus 不可用");
      return;
    }
    bool ok = true;
    ok &= sym(a.lib, "opus_encoder_create", &a.encoder_create);
    ok &= sym(a.lib, "opus_encoder_ctl", &a.encoder_ctl);
    ok &= sym(a.lib, "opus_encode", &a.encode);
    ok &= sym(a.lib, "opus_encoder_destroy", &a.encoder_destroy);
    ok &= sym(a.lib, "opus_decoder_create", &a.decoder_create);
    ok &= sym(a.lib, "opus_decode", &a.decode);
    ok &= sym(a.lib, "opus_decoder_destroy", &a.decoder_destroy);
    ok &= sym(a.lib, "opus_strerror", &a.strerror);
    if (!ok) {
      set_err("libopus 缺少符号");
      xz_log::error("opus: required symbols missing");
      return;
    }
    a.ok = true;
  });
  return a;
}

#define OPUS_ENC_CREATE(...) api().encoder_create(__VA_ARGS__)
#define OPUS_ENC_CTL(...) api().encoder_ctl(__VA_ARGS__)
#define OPUS_ENCODE(...) api().encode(__VA_ARGS__)
#define OPUS_ENC_DESTROY(...) api().encoder_destroy(__VA_ARGS__)
#define OPUS_DEC_CREATE(...) api().decoder_create(__VA_ARGS__)
#define OPUS_DECODE(...) api().decode(__VA_ARGS__)
#define OPUS_DEC_DESTROY(...) api().decoder_destroy(__VA_ARGS__)
#define OPUS_STRERROR(...) api().strerror(__VA_ARGS__)

#else  // 静态链接

#define OPUS_ENC_CREATE(...) ::opus_encoder_create(__VA_ARGS__)
#define OPUS_ENC_CTL(...) ::opus_encoder_ctl(__VA_ARGS__)
#define OPUS_ENCODE(...) ::opus_encode(__VA_ARGS__)
#define OPUS_ENC_DESTROY(...) ::opus_encoder_destroy(__VA_ARGS__)
#define OPUS_DEC_CREATE(...) ::opus_decoder_create(__VA_ARGS__)
#define OPUS_DECODE(...) ::opus_decode(__VA_ARGS__)
#define OPUS_DEC_DESTROY(...) ::opus_decoder_destroy(__VA_ARGS__)
#define OPUS_STRERROR(...) ::opus_strerror(__VA_ARGS__)

#endif

}  // namespace

bool available() {
#ifdef XZ_USE_SYSTEM_OPUS
  return api().ok;
#else
  return true;
#endif
}

const char *last_error() { return g_err.c_str(); }

Encoder::~Encoder() { destroy(); }

bool Encoder::init(int sample_rate, int channels, int bitrate, int complexity) {
  destroy();
  if (sample_rate <= 0 || channels <= 0) {
    set_err("参数非法");
    return false;
  }

  int err = 0;
  OpusEncoder *e = OPUS_ENC_CREATE(sample_rate, channels, kAppVoip, &err);
  if (err != 0 || e == nullptr) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "opus_encoder_create: %s", OPUS_STRERROR(err));
    set_err(buf);
    return false;
  }
  enc_ = e;

  OPUS_ENC_CTL(e, kSetBitrate, bitrate);
  OPUS_ENC_CTL(e, kSetComplexity, complexity);
  OPUS_ENC_CTL(e, kSetVbr, 1);
  OPUS_ENC_CTL(e, kSetInbandFec, 1);
  OPUS_ENC_CTL(e, kSetPacketLoss, 5);
  OPUS_ENC_CTL(e, kSetDtx, 0);
  OPUS_ENC_CTL(e, kSetSignal, kSignalVoice);

  xz_log::info("opus: encoder %dHz %dch %dbps c%d", sample_rate, channels, bitrate,
               complexity);
  return true;
}

void Encoder::destroy() {
  if (enc_ != nullptr) {
    OPUS_ENC_DESTROY(static_cast<OpusEncoder *>(enc_));
    enc_ = nullptr;
  }
}

int Encoder::encode(const int16_t *pcm, int frame_samples, uint8_t *out, int out_cap) {
  if (enc_ == nullptr || pcm == nullptr || out == nullptr || out_cap <= 0) return -1;
  int n = OPUS_ENCODE(static_cast<OpusEncoder *>(enc_), pcm, frame_samples, out, out_cap);
  if (n < 0) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "opus_encode: %s", OPUS_STRERROR(n));
    set_err(buf);
    return -1;
  }
  return n;
}

Decoder::~Decoder() { destroy(); }

bool Decoder::init(int sample_rate, int channels) {
  destroy();
  if (sample_rate <= 0 || channels <= 0) {
    set_err("参数非法");
    return false;
  }
  int err = 0;
  OpusDecoder *d = OPUS_DEC_CREATE(sample_rate, channels, &err);
  if (err != 0 || d == nullptr) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "opus_decoder_create: %s", OPUS_STRERROR(err));
    set_err(buf);
    return false;
  }
  dec_ = d;
  xz_log::info("opus: decoder %dHz %dch", sample_rate, channels);
  return true;
}

void Decoder::destroy() {
  if (dec_ != nullptr) {
    OPUS_DEC_DESTROY(static_cast<OpusDecoder *>(dec_));
    dec_ = nullptr;
  }
}

int Decoder::decode(const uint8_t *data, int len, int16_t *pcm, int max_samples) {
  if (dec_ == nullptr || pcm == nullptr || max_samples <= 0) return -1;
  if (len < 0) return -1;
  int n = OPUS_DECODE(static_cast<OpusDecoder *>(dec_), data, len, pcm, max_samples, 0);
  if (n < 0) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "opus_decode: %s", OPUS_STRERROR(n));
    set_err(buf);
    return -1;
  }
  return n;
}

int Decoder::decode_plc(int16_t *pcm, int frame_samples) {
  if (dec_ == nullptr || pcm == nullptr || frame_samples <= 0) return -1;
  int n = OPUS_DECODE(static_cast<OpusDecoder *>(dec_), nullptr, 0, pcm, frame_samples, 0);
  if (n < 0) return -1;
  return n;
}

}  // namespace xz_opus
