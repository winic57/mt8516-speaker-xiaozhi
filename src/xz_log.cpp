#include "xz_log.h"

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>

namespace xz_log {
namespace {

std::mutex g_mu;
FILE *g_fp = nullptr;
std::string g_path;
size_t g_max_bytes = 2u * 1024 * 1024;
size_t g_written = 0;
int g_level = 1;

const char *level_name(int lv) {
  switch (lv) {
    case 0: return "D";
    case 1: return "I";
    case 2: return "W";
    case 3: return "E";
    default: return "?";
  }
}

void rotate_locked() {
  if (g_fp == nullptr || g_path.empty()) return;
  std::fclose(g_fp);
  g_fp = nullptr;

  std::string old_path = g_path + ".1";
  std::remove(old_path.c_str());
  std::rename(g_path.c_str(), old_path.c_str());

  g_fp = std::fopen(g_path.c_str(), "a");
  g_written = 0;
  if (g_fp == nullptr) {
    std::fprintf(stderr, "[xz_log] reopen failed: %s\n", std::strerror(errno));
  }
}

void write_locked(int lv, const char *fmt, va_list ap) {
  if (lv < g_level) return;

  char body[1024];
  int n = std::vsnprintf(body, sizeof(body), fmt, ap);
  if (n < 0) return;
  if (static_cast<size_t>(n) >= sizeof(body)) n = sizeof(body) - 1;

  char ts[32] = "0000-00-00 00:00:00";
  std::time_t now = std::time(nullptr);
  std::tm tmv{};
  if (localtime_r(&now, &tmv) != nullptr) {
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);
  }

  char line[1200];
  int m = std::snprintf(line, sizeof(line), "%s [%s] %s\n", ts, level_name(lv), body);
  if (m <= 0) return;
  if (static_cast<size_t>(m) >= sizeof(line)) m = sizeof(line) - 1;

  if (g_fp != nullptr) {
    std::fwrite(line, 1, static_cast<size_t>(m), g_fp);
    std::fflush(g_fp);
    g_written += static_cast<size_t>(m);
    if (g_written > g_max_bytes) rotate_locked();
  } else {
    std::fwrite(line, 1, static_cast<size_t>(m), stderr);
    std::fflush(stderr);
  }
}

}  // namespace

void init(const char *path, size_t max_kb) {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_fp != nullptr) {
    std::fclose(g_fp);
    g_fp = nullptr;
  }
  g_path = (path != nullptr) ? path : "";
  g_max_bytes = (max_kb > 0 ? max_kb : 2048) * 1024;
  g_written = 0;
  if (!g_path.empty()) {
    g_fp = std::fopen(g_path.c_str(), "a");
    if (g_fp != nullptr) {
      std::fseek(g_fp, 0, SEEK_END);
      long pos = std::ftell(g_fp);
      g_written = (pos > 0) ? static_cast<size_t>(pos) : 0;
    } else {
      std::fprintf(stderr, "[xz_log] open %s failed: %s\n", g_path.c_str(),
                   std::strerror(errno));
    }
  }
}

void close() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_fp != nullptr) {
    std::fclose(g_fp);
    g_fp = nullptr;
  }
}

void set_level(int level) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_level = level;
}

int level() {
  std::lock_guard<std::mutex> lk(g_mu);
  return g_level;
}

#define XZ_LOG_IMPL(name, lv)                         \
  void name(const char *fmt, ...) {                   \
    va_list ap;                                       \
    va_start(ap, fmt);                                \
    std::lock_guard<std::mutex> lk(g_mu);             \
    write_locked(lv, fmt, ap);                        \
    va_end(ap);                                       \
  }

XZ_LOG_IMPL(debug, 0)
XZ_LOG_IMPL(info, 1)
XZ_LOG_IMPL(warn, 2)
XZ_LOG_IMPL(error, 3)

#undef XZ_LOG_IMPL

}  // namespace xz_log
