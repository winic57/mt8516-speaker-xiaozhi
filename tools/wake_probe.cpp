// wake_probe.cpp -- isolated bring-up probe for the vendor wake library.
// Usage: wake_probe <lib.so> <model.bin.x1> <wake_words.conf> [seconds]
#include "alsa_io.h"
#include "wake_vendor.h"
#include "wake_words.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

int main(int argc, char **argv) {
  if (argc < 4) {
    std::fprintf(stderr, "usage: %s <lib.so> <model> <wake_words.conf> [seconds]\n", argv[0]);
    return 2;
  }
  const int seconds = argc > 4 ? std::atoi(argv[4]) : 0;

  wake_words::LoadResult ww = wake_words::load(argv[3]);
  std::printf("[probe] words=%zu fallback=%d\n", ww.words.size(),
              ww.used_fallback ? 1 : 0);
  std::vector<std::string> words;
  std::vector<float> thresholds;
  for (const auto &e : ww.words) {
    std::printf("[probe] word %s -> %s (%.2f)\n", e.name.c_str(), e.pinyin.c_str(),
                static_cast<double>(e.thresh));
    words.push_back(e.pinyin);
    thresholds.push_back(e.thresh);
  }

  wake::VendorWake w;
  if (!w.init(argv[1], argv[2], words, thresholds)) {
    std::printf("[probe] init FAIL: %s\n", w.last_error());
    return 1;
  }
  std::printf("[probe] init OK version=%s\n", w.version().c_str());
  std::fflush(stdout);
  if (seconds <= 0) {
    w.shutdown();
    std::printf("[probe] shutdown OK\n");
    return 0;
  }

  audio::PcmIn in;
  if (!in.open("hw:0,1", 16000, 8, 320, 4)) {
    std::printf("[probe] capture open FAIL: %s\n", in.last_error());
    w.shutdown();
    return 1;
  }
  std::vector<int32_t> raw(320 * 8);
  std::vector<int16_t> s16(320 * 8);
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  unsigned long long frames = 0;
  unsigned long long callbacks = 0;
  unsigned long long peak = 0;
  while (std::chrono::steady_clock::now() < end) {
    const long n = in.read(raw.data(), 320);
    if (n <= 0) {
      std::printf("[probe] read rc=%ld err=%s\n", n, in.last_error());
      break;
    }
    const size_t samples = static_cast<size_t>(n) * 8;
    audio::s32_to_s16(raw.data(), s16.data(), samples);
    for (size_t i = 0; i < samples; ++i) {
      const unsigned long long a = static_cast<unsigned long long>(
          s16[i] < 0 ? -(int)s16[i] : (int)s16[i]);
      if (a > peak) peak = a;
    }
    if (!w.feed(s16.data(), static_cast<size_t>(n))) {
      std::printf("[probe] feed returned false\n");
    }
    frames += static_cast<unsigned long long>(n);
    const wake::WakeEvent ev = w.take_event();
    if (ev.valid) {
      ++callbacks;
      std::printf("[probe] WAKE #%llu word=%s score=%.3f doa=%.1f idx=%d recheck=%d\n",
                  callbacks, ev.words.c_str(), static_cast<double>(ev.score),
                  static_cast<double>(ev.doa), ev.wku_index, ev.is_wakeup);
      std::fflush(stdout);
    }
  }
  in.close();
  std::printf("[probe] done frames=%llu callback_count=%llu total_wake_count=%u peak_s16=%llu\n",
              frames, callbacks, w.wake_count(), peak);
  w.shutdown();
  return callbacks > 0 ? 0 : 3;
}
