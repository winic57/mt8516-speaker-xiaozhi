#include <cstdio>
#include <cstdint>
#include <vector>
#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"
int main(int argc, char **argv) {
  FILE *f = fopen(argv[1], "rb");
  if (!f) { printf("open fail\n"); return 1; }
  size_t rd(void *, void *, size_t);
  static FILE *g;
  g = f;
  drflac *d = drflac_open(
      [](void *, void *out, size_t n) -> size_t { return fread(out, 1, n, g); },
      [](void *, int off, drflac_seek_origin o) -> drflac_bool32 {
        return fseek(g, off, o == DRFLAC_SEEK_SET ? SEEK_SET
                           : o == DRFLAC_SEEK_CUR ? SEEK_CUR : SEEK_END) == 0
                   ? DRFLAC_TRUE : DRFLAC_FALSE;
      },
      [](void *, drflac_int64 *cur) -> drflac_bool32 {
        long p = ftell(g); if (p < 0) return DRFLAC_FALSE; *cur = p; return DRFLAC_TRUE;
      },
      nullptr, nullptr);
  if (!d) { printf("drflac_open fail\n"); return 1; }
  printf("flac %uHz %uch total=%llu frames (%.2fs)\n", d->sampleRate, d->channels,
         (unsigned long long)d->totalPCMFrameCount,
         d->totalPCMFrameCount / (double)d->sampleRate);
  std::vector<int16_t> buf(4096 * d->channels);
  drflac_uint64 got = drflac_read_pcm_frames_s16(d, 4096, buf.data());
  int peak = 0;
  for (drflac_uint64 i = 0; i < got * d->channels; ++i) {
    int v = buf[i] < 0 ? -buf[i] : buf[i];
    if (v > peak) peak = v;
  }
  printf("read %llu frames, peak=%d\n", (unsigned long long)got, peak);
  bool ok = drflac_seek_to_pcm_frame(d, d->totalPCMFrameCount / 2);
  printf("seek mid -> %s\n", ok ? "OK" : "FAIL");
  drflac_uint64 g2 = drflac_read_pcm_frames_s16(d, 4096, buf.data());
  int pk2 = 0;
  for (drflac_uint64 i = 0; i < g2 * d->channels; ++i) {
    int v = buf[i] < 0 ? -buf[i] : buf[i];
    if (v > pk2) pk2 = v;
  }
  printf("mid read %llu frames, peak=%d\n", (unsigned long long)g2, pk2);
  drflac_close(d);
  return 0;
}
