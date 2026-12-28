#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#define MINIMP4_IMPLEMENTATION
#include "minimp4.h"
static std::vector<uint8_t> g;
static int calls = 0;
static int rd(int64_t off, void *b, size_t n, void *) {
  size_t got = 0;
  if (off >= 0 && (size_t)off < g.size()) {
    got = g.size() - (size_t)off; if (got > n) got = n;
    std::memcpy(b, g.data() + off, got);
  }
  if (calls < 30) printf("read off=%lld want=%zu got=%zu\n", (long long)off, n, got);
  ++calls;
  return (int)got;
}
int main(int argc, char **argv) {
  FILE *f = fopen(argv[1], "rb"); fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
  g.resize(n); fread(g.data(),1,g.size(),f); fclose(f);
  MP4D_demux_t m{}; int rc = MP4D_open(&m, rd, nullptr, n);
  printf("rc=%d tracks=%u calls=%d\n", rc, m.track_count, calls);
}
