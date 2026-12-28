// pc_dlna_test.cpp —— PC 端真码验证：用 src/dlna_stream.cpp + src/dlna_decode.cpp
// 直接跑"打开 URL → peek → sniff → create → 读完"，不做任何替身。
//
// 编译（WSL）：
//   g++ -std=c++17 -O1 -pthread -Wall -Wextra -I src -I third_party/dlna
//   src/dlna_stream.cpp src/dlna_util.cpp src/xz_log.cpp src/dlna_decode.cpp
//   tools/pc_dlna_test.cpp -o /tmp/pc_dlna
// 用法：/tmp/pc_dlna http://127.0.0.1:8077/_test_16k_mono.wav
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "dlna_decode.h"
#include "dlna_stream.h"
#include "xz_log.h"

namespace {

// 512 帧窗口的 FNV 签名：位置错了签名就一定不同
uint64_t window_sum(const int16_t *p, size_t frames, int ch) {
  uint64_t h = 1469598103934665603ULL;
  for (size_t i = 0; i < frames * static_cast<size_t>(ch); ++i) {
    h ^= static_cast<uint64_t>(static_cast<uint16_t>(p[i]));
    h *= 1099511628211ULL;
  }
  return h;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "用法: %s <url> [--seek]\n", argv[0]);
    return 1;
  }
  xz_log::init(nullptr, 0);
  xz_log::set_level(1);

  dlna_stream::Stream s;
  std::string ctype, err;
  if (!s.open(argv[1], &ctype, &err)) {
    std::printf("RESULT open=FAIL err=%s\n", err.c_str());
    return 2;
  }
  std::printf("RESULT open=OK ctype=%s size=%lld ranges=%d\n",
              ctype.empty() ? "?" : ctype.c_str(),
              static_cast<long long>(s.size()), s.accept_ranges() ? 1 : 0);

  // 与 dlna_player.cpp 完全相同的嗅探序列
  uint8_t head[4096];
  const int hn = s.peek(head, sizeof(head));
  std::string why;
  const dlna_decode::Codec codec =
      dlna_decode::sniff(ctype, head, static_cast<size_t>(hn < 0 ? 0 : hn), &why);
  std::printf("RESULT sniff=%s why=%s peek=%d pos=%lld\n",
              dlna_decode::codec_name(codec), why.c_str(), hn,
              static_cast<long long>(s.pos()));

  std::string derr;
  dlna_decode::Decoder *d = dlna_decode::create(codec, &s, &derr);
  if (!d) {
    std::printf("RESULT init=FAIL err=%s\n", derr.c_str());
    return 3;
  }
  std::printf("RESULT init=OK codec=%s rate=%d ch=%d total=%lld\n", d->name(),
              d->rate(), d->channels(),
              static_cast<long long>(d->total_frames()));

  const int ch = d->channels();
  const int64_t far = static_cast<int64_t>(d->rate()) * 10;   // 10s 处
  std::vector<int16_t> buf(1024 * 8);
  std::vector<int16_t> head512, far512;   // 顺序解码时记下的两个窗口
  int64_t frames = 0;
  double peak = 0.0;
  int got = 0;
  while ((got = d->read(buf.data(), 1024)) > 0) {
    const int64_t chunk0 = frames;
    frames += got;
    for (int i = 0; i < got * ch; ++i) {
      const double v = buf[static_cast<size_t>(i)] < 0
                           ? -static_cast<double>(buf[static_cast<size_t>(i)])
                           : static_cast<double>(buf[static_cast<size_t>(i)]);
      if (v > peak) peak = v;
    }
    for (int64_t f = chunk0; f < frames; ++f) {
      const size_t o = static_cast<size_t>((f - chunk0) * ch);
      if (f < 512 && head512.size() < static_cast<size_t>(512 * ch)) {
        for (int c = 0; c < ch; ++c) head512.push_back(buf[o + c]);
      }
      if (f >= far && f < far + 512 &&
          far512.size() < static_cast<size_t>(512 * ch)) {
        for (int c = 0; c < ch; ++c) far512.push_back(buf[o + c]);
      }
    }
  }
  std::printf("RESULT decoded frames=%lld last_read=%d peak=%.0f\n",
              static_cast<long long>(frames), got, peak);

  if (argc > 2 && std::string(argv[2]) == "--seek") {
    // 内容级比对：只比"返回了 512 帧"是不够的，偏移整体平移照样返回 512 帧。
    struct Case {
      const char *name;
      int64_t frame;
      const std::vector<int16_t> *want;
    };
    const Case cases[] = {{"0s", 0, &head512}, {"10s", far, &far512}};
    for (const Case &c : cases) {
      const bool enough = c.want->size() >= static_cast<size_t>(512 * ch);
      const bool ok = d->seek(c.frame);
      const int n = ok ? d->read(buf.data(), 512) : -1;
      bool same = false;
      if (ok && n >= 512 && enough) {
        same = window_sum(buf.data(), 512, ch) ==
               window_sum(c.want->data(), 512, ch);
      }
      std::printf("RESULT seek(%s)=%d read=%d content=%s\n", c.name, ok ? 1 : 0, n,
                  same ? "MATCH" : (enough && ok ? "MISMATCH" : "SKIP"));
    }
  }

  dlna_decode::destroy(d);
  return 0;
}