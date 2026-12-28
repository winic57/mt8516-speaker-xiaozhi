// PC 真码：真实 AAC/MP4 → minimp4 解封装 → faad2 解码 → 校验帧数与峰值
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#define MINIMP4_IMPLEMENTATION
#include "minimp4.h"
#include "neaacdec.h"

static std::vector<uint8_t> g;
static int rd(int64_t off, void *b, size_t n, void *) {   // 0=成功
  if (off < 0 || (size_t)off >= g.size()) return 1;
  size_t got = g.size() - (size_t)off; if (got > n) got = n;
  std::memcpy(b, g.data() + off, got);
  return (got == n) ? 0 : 1;
}

int main(int argc, char **argv) {
  FILE *f = fopen(argv[1], "rb");
  if (!f) { printf("open fail\n"); return 1; }
  fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
  g.resize((size_t)n); fread(g.data(), 1, g.size(), f); fclose(f);

  MP4D_demux_t mp4{};
  int rc = MP4D_open(&mp4, rd, nullptr, (int64_t)g.size());
  printf("MP4D_open rc=%d tracks=%u\n", rc, mp4.track_count);
  int t = -1;
  for (unsigned i = 0; i < mp4.track_count; ++i)
    if (mp4.track[i].handler_type == MP4D_HANDLER_TYPE_SOUN) { t = (int)i; break; }
  if (t < 0) { printf("no soun track\n"); return 1; }
  const MP4D_track_t &tr = mp4.track[t];
  printf("track #%d samples=%u dsi=%u ch=%u sr=%u\n", t, tr.sample_count,
         tr.dsi_bytes, tr.SampleDescription.audio.channelcount,
         tr.SampleDescription.audio.samplerate_hz);

  NeAACDecHandle h = NeAACDecOpen();
  NeAACDecConfigurationPtr c = NeAACDecGetCurrentConfiguration(h);
  c->outputFormat = FAAD_FMT_16BIT;
  if (tr.SampleDescription.audio.samplerate_hz)
    c->defSampleRate = tr.SampleDescription.audio.samplerate_hz;
  NeAACDecSetConfiguration(h, c);
  unsigned long sr = 0; unsigned char ch = 0;
  if (NeAACDecInit2(h, tr.dsi, tr.dsi_bytes, &sr, &ch) < 0) { printf("init2 fail\n"); return 1; }
  printf("faad init: %luHz %uch\n", sr, ch);

  int64_t frames = 0, bad = 0; int peak = 0;
  for (unsigned s = 0; s < tr.sample_count; ++s) {
    unsigned fb = 0, dts = 0, pts = 0, dur = 0; int sync = 0;
    MP4D_file_offset_t off = MP4D_frame_offset(&mp4, (unsigned)t, s, &fb, &dts, &pts, &dur, &sync);
    if (!fb) continue;
    if ((size_t)off + fb > g.size()) { bad++; continue; }
    NeAACDecFrameInfo fi; memset(&fi, 0, sizeof(fi));
    void *pcm = NeAACDecDecode(h, &fi, g.data() + off, fb);
    if (fi.error || !pcm) { bad++; continue; }
    frames += (int64_t)fi.samples / (fi.channels ? fi.channels : 1);
    const int16_t *p = (const int16_t *)pcm;
    for (unsigned i = 0; i < fi.samples; ++i) { int v = p[i] < 0 ? -p[i] : p[i]; if (v > peak) peak = v; }
  }
  printf("decoded frames=%lld (%.2fs @%luHz) bad=%lld peak=%d\n",
         (long long)frames, frames / (double)(sr ? sr : 44100), sr, (long long)bad, peak);
  NeAACDecClose(h);
  return 0;
}
