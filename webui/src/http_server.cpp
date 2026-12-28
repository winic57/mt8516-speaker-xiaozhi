#include "http_server.h"

#include "log.h"
#include "util.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

namespace xw {
namespace {

constexpr size_t kMaxHeader = 8192;
constexpr size_t kMaxBody = 16384;

const char *status_text(int code) {
  switch (code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Error";
  }
}

bool send_all(int fd, const char *data, size_t len) {
  size_t done = 0;
  while (done < len) {
    const ssize_t n = ::send(fd, data + done, len - done, MSG_NOSIGNAL);
    if (n <= 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

// 错误/简单响应统一出口，避免在多处重复拼 HTTP 头
void send_simple(int fd, int status, const char *ctype, const std::string &body) {
  char head[320];
  const int hl = std::snprintf(head, sizeof(head),
                               "HTTP/1.1 %d %s\r\n"
                               "Content-Type: %s\r\n"
                               "Content-Length: %zu\r\n"
                               "Cache-Control: no-store\r\n"
                               "Connection: close\r\n\r\n",
                               status, status_text(status), ctype, body.size());
  if (hl <= 0) return;
  if (!send_all(fd, head, static_cast<size_t>(hl))) return;
  send_all(fd, body.data(), body.size());
}

// 把 "a=1&b=2" 里的 a 取出来；不存在返回空串
std::string form_get(const std::string &s, const std::string &k) {
  size_t i = 0;
  while (i <= s.size()) {
    size_t amp = s.find('&', i);
    if (amp == std::string::npos) amp = s.size();
    const std::string pair = s.substr(i, amp - i);
    const size_t eq = pair.find('=');
    if (eq != std::string::npos) {
      if (url_decode(pair.substr(0, eq)) == k) return url_decode(pair.substr(eq + 1));
    }
    if (amp >= s.size()) break;
    i = amp + 1;
  }
  return std::string();
}

bool form_has(const std::string &s, const std::string &k) {
  size_t i = 0;
  while (i <= s.size()) {
    size_t amp = s.find('&', i);
    if (amp == std::string::npos) amp = s.size();
    const std::string pair = s.substr(i, amp - i);
    const size_t eq = pair.find('=');
    const std::string key = (eq == std::string::npos) ? pair : pair.substr(0, eq);
    if (url_decode(key) == k) return true;
    if (amp >= s.size()) break;
    i = amp + 1;
  }
  return false;
}

}  // namespace

std::string Request::param(const std::string &k) const {
  std::string v = form_get(query, k);
  if (!v.empty()) return v;
  if (!body.empty() &&
      header("content-type").find("application/x-www-form-urlencoded") != std::string::npos) {
    return form_get(body, k);
  }
  return std::string();
}

bool Request::has_param(const std::string &k) const {
  if (form_has(query, k)) return true;
  return !body.empty() &&
         header("content-type").find("application/x-www-form-urlencoded") != std::string::npos &&
         form_has(body, k);
}

std::string Request::header(const std::string &k) const {
  std::string key = k;
  for (char &c : key) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  const auto it = headers.find(key);
  return (it == headers.end()) ? std::string() : it->second;
}

void Response::json(const std::string &b, int st) {
  status = st;
  ctype = "application/json; charset=utf-8";
  body = b;
}

void Response::text(const std::string &b, int st) {
  status = st;
  ctype = "text/plain; charset=utf-8";
  body = b;
}

Server::~Server() { stop(); }

bool Server::start(const std::string &bind_addr, int port) {
  if (fd_ >= 0) return true;

  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    log_error("webui: socket 失败: %s", std::strerror(errno));
    return false;
  }
  int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  sockaddr_in addr {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (bind_addr.empty() || bind_addr == "0.0.0.0") {
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
  } else if (::inet_pton(AF_INET, bind_addr.c_str(), &addr.sin_addr) != 1) {
    log_error("webui: bind 地址非法: %s", bind_addr.c_str());
    ::close(fd);
    return false;
  }

  if (::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    log_error("webui: bind %s:%d 失败: %s", bind_addr.c_str(), port, std::strerror(errno));
    ::close(fd);
    return false;
  }
  if (::listen(fd, 8) != 0) {
    log_error("webui: listen 失败: %s", std::strerror(errno));
    ::close(fd);
    return false;
  }

  fd_ = fd;
  port_ = port;
  run_.store(true);
  log_info("webui: http://%s:%d/", bind_addr.empty() ? "0.0.0.0" : bind_addr.c_str(), port);
  return true;
}

void Server::route(const std::string &method, const std::string &path, Handler h) {
  routes_.push_back({method, path, std::move(h)});
}

void Server::fallback(Handler h) { fallback_ = std::move(h); }

void Server::loop() {
  while (run_.load()) {
    if (fd_ < 0) break;

    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd_, &rfds);
    timeval tv {};
    tv.tv_sec = 1;
    const int r = ::select(fd_ + 1, &rfds, nullptr, nullptr, &tv);
    if (r <= 0) continue;

    sockaddr_in peer {};
    socklen_t plen = sizeof(peer);
    const int c = ::accept(fd_, reinterpret_cast<sockaddr *>(&peer), &plen);
    if (c < 0) continue;

    timeval rtv {};
    rtv.tv_sec = 3;
    ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    timeval stv {};
    stv.tv_sec = 3;
    ::setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

    handle(c);
    ::close(c);
  }
}

void Server::handle(int fd) {
  char buf[kMaxHeader + kMaxBody + 1];
  size_t total = 0;
  size_t hdr_end = std::string::npos;

  // 1) 读请求头，最多 kMaxHeader 字节
  while (total < kMaxHeader) {
    const ssize_t n = ::recv(fd, buf + total, kMaxHeader - total, 0);
    if (n <= 0) return;
    total += static_cast<size_t>(n);
    hdr_end = std::string(buf, total).find("\r\n\r\n");
    if (hdr_end != std::string::npos) break;
  }
  if (hdr_end == std::string::npos) {
    send_simple(fd, 400, "text/plain; charset=utf-8", "bad request\n");
    return;
  }

  Request req;
  {
    const std::string head(buf, hdr_end);
    size_t pos = 0;
    bool first_line = true;
    while (pos <= head.size()) {
      size_t eol = head.find("\r\n", pos);
      if (eol == std::string::npos) eol = head.size();
      const std::string line = head.substr(pos, eol - pos);
      if (first_line) {
        first_line = false;
        const size_t sp1 = line.find(' ');
        const size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : line.find(' ', sp1 + 1);
        if (sp1 == std::string::npos || sp2 == std::string::npos) {
          send_simple(fd, 400, "text/plain; charset=utf-8", "bad request\n");
          return;
        }
        req.method = line.substr(0, sp1);
        const std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
        const size_t q = target.find('?');
        if (q == std::string::npos) {
          req.path = target;
        } else {
          req.path = target.substr(0, q);
          req.query = target.substr(q + 1);
        }
      } else if (!line.empty()) {
        const size_t colon = line.find(':');
        if (colon != std::string::npos) {
          std::string k = line.substr(0, colon);
          for (char &c : k) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
          }
          req.headers[k] = trim(line.substr(colon + 1));
        }
      }
      if (eol >= head.size()) break;
      pos = eol + 2;
    }
  }

  // 2) 读请求体
  size_t body_need = 0;
  {
    long v = 0;
    const std::string cl = req.header("content-length");
    if (!cl.empty() && parse_long(cl, &v) && v > 0) body_need = static_cast<size_t>(v);
  }
  if (body_need > kMaxBody) {
    send_simple(fd, 413, "text/plain; charset=utf-8", "payload too large\n");
    return;
  }

  size_t have = total - (hdr_end + 4);
  while (have < body_need && total < kMaxHeader + kMaxBody) {
    const size_t room = kMaxHeader + kMaxBody - total;
    const size_t want = (body_need - have < room) ? (body_need - have) : room;
    const ssize_t n = ::recv(fd, buf + total, want, 0);
    if (n <= 0) break;
    total += static_cast<size_t>(n);
    have += static_cast<size_t>(n);
  }
  if (have > 0) {
    const size_t n = (have < body_need) ? have : body_need;
    req.body.assign(buf + hdr_end + 4, n);
  }

  // 3) 路由 + 响应
  Response resp;
  dispatch(req, resp);
  send_simple(fd, resp.status, resp.ctype.c_str(), resp.body);
}

void Server::dispatch(const Request &req, Response &resp) {
  bool path_matched = false;
  for (const auto &r : routes_) {
    if (r.path != req.path) continue;
    path_matched = true;
    if (r.method == req.method) {
      r.h(req, resp);
      return;
    }
  }
  if (path_matched) {
    resp.text("method not allowed\n", 405);
    return;
  }
  if (fallback_) {
    fallback_(req, resp);
    return;
  }
  resp.text("not found\n", 404);
}

void Server::stop() {
  if (!run_.load() && fd_ < 0) return;
  run_.store(false);
  const int fd = fd_;
  fd_ = -1;
  if (fd >= 0) {
    ::shutdown(fd, SHUT_RDWR);
    ::close(fd);
  }
}

}  // namespace xw
