#include "log.h"

#include "util.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

namespace xw {
namespace {

std::mutex g_mu;
std::string g_path;

void emit(const char *level, const char *fmt, va_list ap) {
  char msg[1024];
  std::vsnprintf(msg, sizeof(msg), fmt, ap);

  char line[1200];
  const int n = std::snprintf(line, sizeof(line), "[%s] %s %s\n", now_str().c_str(), level, msg);
  if (n <= 0) return;

  std::lock_guard<std::mutex> lk(g_mu);
  std::fwrite(line, 1, static_cast<size_t>(n), stderr);
  std::fflush(stderr);
  if (!g_path.empty()) {
    FILE *f = std::fopen(g_path.c_str(), "a");
    if (f != nullptr) {
      std::fwrite(line, 1, static_cast<size_t>(n), f);
      std::fclose(f);
    }
  }
}

}  // namespace

void log_init(const std::string &file_path) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_path = file_path;
}

void log_info(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  emit("I", fmt, ap);
  va_end(ap);
}

void log_warn(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  emit("W", fmt, ap);
  va_end(ap);
}

void log_error(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  emit("E", fmt, ap);
  va_end(ap);
}

}  // namespace xw
