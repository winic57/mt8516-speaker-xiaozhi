#include "util.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace xw {

std::string json_esc(const std::string &s) {
  std::string o;
  o.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) {
          char b[8];
          std::snprintf(b, sizeof(b), "\\u%04x", c);
          o += b;
        } else {
          o += static_cast<char>(c);
        }
    }
  }
  return o;
}

std::string url_decode(const std::string &s) {
  std::string o;
  o.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (c == '+') {
      o += ' ';
    } else if (c == '%' && i + 2 < s.size()) {
      const char h[3] = {s[i + 1], s[i + 2], 0};
      char *end = nullptr;
      const long v = std::strtol(h, &end, 16);
      if (end != nullptr && *end == 0 && v >= 0 && v <= 255) {
        o += static_cast<char>(v);
        i += 2;
      } else {
        o += c;
      }
    } else {
      o += c;
    }
  }
  return o;
}

std::string trim(const std::string &s) {
  const size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return std::string();
  const size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

bool read_file(const std::string &path, std::string *out, size_t max_bytes) {
  out->clear();
  FILE *f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return false;
  char buf[4096];
  while (true) {
    const size_t n = std::fread(buf, 1, sizeof(buf), f);
    if (n > 0) {
      out->append(buf, n);
      if (out->size() > max_bytes) {
        std::fclose(f);
        out->clear();
        return false;
      }
    }
    if (n < sizeof(buf)) break;
  }
  const bool ok = (std::ferror(f) == 0);
  std::fclose(f);
  if (!ok) out->clear();
  return ok;
}

bool write_file_atomic(const std::string &path, const std::string &data, int mode) {
  const std::string tmp = path + ".tmp";
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
  if (fd < 0) return false;
  size_t done = 0;
  while (done < data.size()) {
    const ssize_t n = ::write(fd, data.data() + done, data.size() - done);
    if (n <= 0) {
      ::close(fd);
      ::unlink(tmp.c_str());
      return false;
    }
    done += static_cast<size_t>(n);
  }
  if (::fsync(fd) != 0) {
    ::close(fd);
    ::unlink(tmp.c_str());
    return false;
  }
  ::close(fd);
  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    return false;
  }
  ::chmod(path.c_str(), static_cast<mode_t>(mode));
  return true;
}

std::string tail_lines(const std::string &path, int n, size_t max_bytes) {
  if (n <= 0) return std::string();
  std::string data;
  FILE *f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) return std::string();
  if (std::fseek(f, 0, SEEK_END) == 0) {
    const long sz = std::ftell(f);
    if (sz > 0) {
      long start = (static_cast<size_t>(sz) > max_bytes) ? (sz - static_cast<long>(max_bytes)) : 0;
      std::fseek(f, start, SEEK_SET);
    }
  }
  char buf[4096];
  size_t got;
  while ((got = std::fread(buf, 1, sizeof(buf), f)) > 0) data.append(buf, got);
  std::fclose(f);

  // 从后往前数 n 个换行，截出最后 n 行
  int cnt = 0;
  size_t i = data.size();
  while (i > 0) {
    --i;
    if (data[i] == '\n') {
      ++cnt;
      if (cnt > n) {
        data.erase(0, i + 1);
        break;
      }
    }
  }
  return data;
}

std::string mime_type(const std::string &path) {
  const size_t dot = path.find_last_of('.');
  std::string ext;
  if (dot != std::string::npos) ext = path.substr(dot + 1);
  for (char &c : ext) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  if (ext == "html" || ext == "htm") return "text/html; charset=utf-8";
  if (ext == "js") return "application/javascript; charset=utf-8";
  if (ext == "css") return "text/css; charset=utf-8";
  if (ext == "json") return "application/json; charset=utf-8";
  if (ext == "svg") return "image/svg+xml";
  if (ext == "png") return "image/png";
  if (ext == "ico") return "image/x-icon";
  if (ext == "txt") return "text/plain; charset=utf-8";
  return "application/octet-stream";
}

int64_t now_ms() {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

std::string now_str() {
  const time_t t = time(nullptr);
  struct tm tmv {};
  localtime_r(&t, &tmv);
  char b[32];
  std::strftime(b, sizeof(b), "%Y-%m-%d %H:%M:%S", &tmv);
  return std::string(b);
}

bool parse_long(const std::string &s, long *out) {
  const std::string t = trim(s);
  if (t.empty()) return false;
  errno = 0;
  char *end = nullptr;
  const long v = std::strtol(t.c_str(), &end, 10);
  if (errno != 0 || end == nullptr || *end != 0) return false;
  *out = v;
  return true;
}

bool parse_double(const std::string &s, double *out) {
  const std::string t = trim(s);
  if (t.empty()) return false;
  errno = 0;
  char *end = nullptr;
  const double v = std::strtod(t.c_str(), &end);
  if (errno != 0 || end == nullptr || *end != 0 || !std::isfinite(v)) return false;
  *out = v;
  return true;
}

}  // namespace xw
