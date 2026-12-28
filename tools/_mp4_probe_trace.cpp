#include <cstdio>
#include <cstdint>
#include <vector>
#define MINIMP4_IMPLEMENTATION
#include "_minimp4_trace.h"

static std::vector<uint8_t> g_buf;
static int rd(int64_t off, void *buf, size_t size, void *) {
  if (off < 0 || (size_t)off >= g_buf.size()) return 0;
  size_t n = g_buf.size() - (size_t)off;
  if (n > size) n = size;
  __builtin_memcpy(buf, g_buf.data() + off, n);
  return (int)n;
}

int main(int argc, char **argv) {
  FILE *f = fopen(argv[1], "rb");
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  g_buf.resize((size_t)n);
  if (fread(g_buf.data(), 1, g_buf.size(), f) != g_buf.size()) { printf("read fail\n"); return 1; }
  fclose(f);
  MP4D_demux_t mp4{};
  int rc = MP4D_open(&mp4, rd, nullptr, (int64_t)g_buf.size());
  printf("MP4D_open rc=%d  tracks=%u\n", rc, mp4.track_count);
  for (unsigned i = 0; i < mp4.track_count; ++i) {
    const MP4D_track_t &t = mp4.track[i];
    printf("  #%u handler='%c%c%c%c'(0x%08x) oti=%u entry=0x%08x samples=%u dsi=%u ch=%u sr=%u ts=%u\n",
           i,
           (char)(t.handler_type >> 24), (char)(t.handler_type >> 16),
           (char)(t.handler_type >> 8), (char)t.handler_type, t.handler_type,
           t.object_type_indication, t.sample_entry, t.sample_count, t.dsi_bytes,
           t.SampleDescription.audio.channelcount, t.SampleDescription.audio.samplerate_hz,
           t.timescale);
  }
  return 0;
}
