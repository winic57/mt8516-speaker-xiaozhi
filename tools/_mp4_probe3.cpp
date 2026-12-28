#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#define MINIMP4_IMPLEMENTATION
#include "minimp4.h"
static std::vector<uint8_t> g;
// minimp4 的回调语义：**0=成功，非 0=EOF/失败**（见 minimp4_fgets）
static int rd(int64_t off, void *b, size_t n, void *) {
  if (off < 0 || (size_t)off >= g.size()) return 1;
  size_t got = g.size() - (size_t)off; if (got > n) got = n;
  std::memcpy(b, g.data() + off, got);
  return (got == n) ? 0 : 1;
}
int main(int argc, char **argv) {
  FILE *f = fopen(argv[1], "rb"); fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
  g.resize(n); fread(g.data(),1,g.size(),f); fclose(f);
  MP4D_demux_t m{}; int rc = MP4D_open(&m, rd, nullptr, n);
  printf("rc=%d tracks=%u\n", rc, m.track_count);
  for (unsigned i = 0; i < m.track_count; ++i) {
    const MP4D_track_t &t = m.track[i];
    printf(" #%u handler='%c%c%c%c' oti=%u samples=%u dsi=%u ch=%u sr=%u\n", i,
      (char)(t.handler_type>>24),(char)(t.handler_type>>16),(char)(t.handler_type>>8),(char)t.handler_type,
      t.object_type_indication, t.sample_count, t.dsi_bytes,
      t.SampleDescription.audio.channelcount, t.SampleDescription.audio.samplerate_hz);
  }
}
