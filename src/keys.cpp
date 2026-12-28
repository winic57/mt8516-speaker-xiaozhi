// keys.cpp —— 叮咚 mini2 event0(mtk-kpd) + event1(gpio-keys) 按键线程
#include "keys.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <thread>
#include <unistd.h>
#include <fcntl.h>

namespace keys {
namespace {

// aarch64 Linux input_event：16 字节 timeval + u16 type + u16 code + s32 value。
struct RawEvent {
  int64_t tv_sec;
  int64_t tv_usec;
  uint16_t type;
  uint16_t code;
  int32_t value;
} __attribute__((packed));

constexpr uint16_t kEvKey = 0x01;
const char *const kDevs[2] = {"/dev/input/event0", "/dev/input/event1"};

std::atomic<bool> g_stop{false};
std::thread g_thr;

void loop(Callback cb) {
  int fds[2] = {-1, -1};
  for (int i = 0; i < 2; i++) {
    fds[i] = ::open(kDevs[i], O_RDONLY | O_NONBLOCK);
    if (fds[i] < 0) {
      std::printf("[keys] open %s failed: %s\n", kDevs[i], std::strerror(errno));
    } else {
      std::printf("[keys] listening on %s\n", kDevs[i]);
    }
  }
  if (fds[0] < 0 && fds[1] < 0) return;

  RawEvent ev{};
  while (!g_stop.load()) {
    struct pollfd pfd[2];
    int nf = 0;
    int map[2] = {-1, -1};
    for (int i = 0; i < 2; i++) {
      if (fds[i] >= 0) {
        pfd[nf].fd = fds[i];
        pfd[nf].events = POLLIN;
        pfd[nf].revents = 0;
        map[nf] = i;
        nf++;
      }
    }
    const int pr = ::poll(pfd, static_cast<nfds_t>(nf), 200);
    if (pr <= 0) continue;
    for (int k = 0; k < nf; k++) {
      if (!(pfd[k].revents & POLLIN)) continue;
      ssize_t n;
      // 非阻塞 fd：每次 poll 后把就绪的事件全部读尽。
      while ((n = ::read(pfd[k].fd, &ev, sizeof(ev))) == static_cast<ssize_t>(sizeof(ev))) {
        if (ev.type != kEvKey || ev.value != 1) continue;
        if (cb) cb(ev.code, true);
      }
      (void)map[k];
      if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        std::printf("[keys] read event%d failed: %s\n", map[k], std::strerror(errno));
      }
    }
  }
  for (int i = 0; i < 2; i++) {
    if (fds[i] >= 0) ::close(fds[i]);
  }
}

}  // namespace

bool start(Callback cb) {
  if (g_thr.joinable()) return true;
  g_stop = false;
  g_thr = std::thread(loop, std::move(cb));
  return true;
}

void stop() {
  g_stop = true;
  if (g_thr.joinable()) g_thr.join();
}

}  // namespace keys
