// PC 真码：用真的 dlna_stream + dlna_decode 打开 FLAC URL（复现 init 失败）
#include <cstdio>
#include <cstring>
#include <vector>
#include "dlna_decode.h"
#include "dlna_stream.h"
#include "xz_log.h"

int main(int argc, char **argv) {
  xz_log::init(nullptr, 0);
  xz_log::set_level(0);                 // 打开 debug，看清 IO 序列
  dlna_stream::Stream s;
  std::string ctype, err;
  if (!s.open(argv[1], &ctype, &err)) { printf("open fail: %s\n", err.c_str()); return 1; }
  printf("open ok type=%s size=%lld\n", ctype.c_str(), (long long)s.size());
  uint8_t head[4096];
  const int n = s.peek(head, sizeof(head));
  std::string why;
  const auto c = dlna_decode::sniff(ctype, head, n > 0 ? (size_t)n : 0, &why);
  printf("sniff=%s (%s) peek=%d\n", dlna_decode::codec_name(c), why.c_str(), n);
  auto *d = dlna_decode::create(c, &s, &err);
  if (!d) { printf("create fail: %s  pos=%lld\n", err.c_str(), (long long)s.pos()); return 1; }
  printf("rate=%d ch=%d total=%lld\n", d->rate(), d->channels(),
         (long long)d->total_frames());
  std::vector<int16_t> buf(1024 * 8);
  int got = d->read(buf.data(), 1024);
  printf("read=%d pos=%lld\n", got, (long long)s.pos());
  const int64_t fr = 300LL * 44100;   // 5 分钟
  printf("seek(5min)=%d ...\n", d->seek(fr) ? 1 : 0);
  printf("after seek pos=%lld read=%d\n", (long long)s.pos(), d->read(buf.data(), 1024));
  dlna_decode::destroy(d);
  return 0;
}
