#include "xz_activate_voice.h"

#include "audio_out.h"
#include "prompt.h"
#include "xz_log.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace xz_activate_voice {
namespace {

// 素材索引：0=激活码，1..10=零..九，11=绑定成功
constexpr int kActCode = 0;
constexpr int kDigit0 = 1;
constexpr int kActDone = 11;
constexpr int kClipCount = 12;
constexpr int kDigitGapMs = 300;

struct Clip {
  std::vector<int32_t> pcm;  // 44.1k / 2ch / S32 交织
  size_t frames = 0;         // 每声道帧数
  bool ok = false;
};

const char *const kNames[kClipCount] = {"act_code", "d0", "d1", "d2", "d3", "d4",
                                        "d5",       "d6", "d7", "d8", "d9", "act_done"};

Clip g_clip[kClipCount];
std::vector<int32_t> g_silence;  // kDigitGapMs 的静音（每声道帧）
std::vector<int32_t> g_round;    // 复用的拼装缓冲
bool g_ready = false;
int g_round_ms = 0;
std::mutex g_mu;

bool load_file(const std::string &path, Clip *out) {
  FILE *f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return false;
  if (std::fseek(f, 0, SEEK_END) != 0) {
    std::fclose(f);
    return false;
  }
  long sz = std::ftell(f);
  if (sz <= 44) {
    std::fclose(f);
    return false;
  }
  std::fseek(f, 0, SEEK_SET);
  std::vector<uint8_t> buf(static_cast<size_t>(sz));
  size_t got = std::fread(buf.data(), 1, buf.size(), f);
  std::fclose(f);
  if (got != buf.size()) return false;

  out->pcm.clear();
  if (prompt::decode_wav_to_pcm(buf.data(), got, &out->pcm) <= 0) return false;
  out->frames = out->pcm.size() / 2;  // 双声道交织 → 每声道帧数
  out->ok = out->frames > 0;
  return out->ok;
}

void append(std::vector<int32_t> *dst, const Clip &c) {
  if (!c.ok) return;
  dst->insert(dst->end(), c.pcm.begin(), c.pcm.end());
}

}  // namespace

bool init(const std::string &dir) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_ready) return true;  // 幂等：OTA 多次进入激活分支不重复解码

  int missing = 0;
  for (int i = 0; i < kClipCount; i++) {
    std::string p = dir + "/" + kNames[i] + ".wav";
    if (!load_file(p, &g_clip[i])) {
      xz_log::warn("activate_voice: 无法加载 %s", p.c_str());
      g_clip[i].ok = false;
      missing++;
    }
  }

  // 10 个数字缺一个，6 位码就会播残 —— 判为不可用。
  int miss_digit = 0;
  for (int d = 0; d <= 9; d++) {
    if (!g_clip[kDigit0 + d].ok) miss_digit++;
  }
  if (miss_digit > 0) {
    g_ready = false;
    xz_log::error("activate_voice: 缺 %d 个数字素材，语音播报不可用（仍可用页面/日志）",
                  miss_digit);
    return false;
  }
  if (!g_clip[kActCode].ok || !g_clip[kActDone].ok) {
    xz_log::warn("activate_voice: 引导语或成功音缺失，将只播数字");
  }

  const size_t gap_frames = static_cast<size_t>(44100) * kDigitGapMs / 1000;
  g_silence.assign(gap_frames * 2, 0);
  g_round.clear();
  g_ready = true;

  // 估个典型轮长（6 位）：引导语 + 6×(平均数字 + 间隔)。仅用于日志。
  size_t digit_sum = 0;
  for (int d = 0; d <= 9; d++) digit_sum += g_clip[kDigit0 + d].frames;
  const size_t avg_digit = digit_sum / 10;
  const size_t est_frames = g_clip[kActCode].frames + 6 * (avg_digit + gap_frames);
  xz_log::info("activate_voice: 就绪 %d/%d 个素材，一轮约 %d ms", kClipCount - missing,
               kClipCount, static_cast<int>(est_frames * 1000 / 44100));
  return true;
}

bool ready() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_ready;
}

bool play_round(const std::string &code) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_ready) return false;

  // 防御：官方码目前都是 6 位数字，但协议没有格式约束。
  // 出现非数字时不能逐位乱读 —— 交给页面/日志。
  if (code.size() != 6) {
    xz_log::warn("activate_voice: 码长 %zu（期望 6），不播报，请查看页面/日志",
                 code.size());
    return false;
  }
  for (char c : code) {
    if (c < '0' || c > '9') {
      xz_log::warn("activate_voice: 码含非数字字符，不播报，请查看页面/日志");
      return false;
    }
  }

  g_round.clear();
  append(&g_round, g_clip[kActCode]);
  for (char c : code) {
    append(&g_round, g_clip[kDigit0 + (c - '0')]);
    g_round.insert(g_round.end(), g_silence.begin(), g_silence.end());
  }

  const size_t frames = g_round.size() / 2;
  if (frames == 0) return false;
  g_round_ms = static_cast<int>(frames * 1000 / 44100);

  // 锁内 push：push 只是把 PCM 拷贝进 ring，很快；换来 g_round 不会被并发改写。
  return audio_out::push_s32(audio_out::Src::Voice, g_round.data(), frames);
}

bool play_done() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (!g_ready) return false;
  // 先打断可能还在播的最后一轮，避免"绑定成功"排在 5 秒之后。
  audio_out::clear(audio_out::Src::Voice);
  const Clip &c = g_clip[kActDone];
  if (!c.ok) return false;
  return audio_out::push_s32(audio_out::Src::Voice, c.pcm.data(), c.frames);
}

void stop() {
  std::lock_guard<std::mutex> lk(g_mu);
  audio_out::clear(audio_out::Src::Voice);
}

int round_ms() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_round_ms;
}

}  // namespace xz_activate_voice
