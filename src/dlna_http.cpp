// dlna_http.cpp
#include "dlna_http.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "dlna_desc.h"
#include "dlna_gena.h"
#include "dlna_soap.h"
#include "dlna_state.h"
#include "dlna_net.h"
#include "dlna_util.h"
#include "xz_log.h"

namespace dlna_http {
namespace {

constexpr size_t kMaxHeader = 16 * 1024;
constexpr size_t kMaxBody = 64 * 1024;
constexpr int kMaxConcurrent = 8;
constexpr int kIoTimeoutMs = 10000;

std::atomic<bool> g_run{false};
std::atomic<int> g_active{0};
int g_listen = -1;
std::thread g_thr;
Ctx g_ctx;

using Headers = std::vector<std::pair<std::string, std::string>>;

// ---------------------------------------------------------------- 读

// 带缓冲的读：一次 recv 可能同时拿到"头 + 部分 body"，必须留着给 body 用
struct Reader {
  int fd = -1;
  std::string buf;

  bool ensure(size_t n) {
    while (buf.size() < n) {
      char tmp[2048];
      const ssize_t r = ::recv(fd, tmp, sizeof(tmp), 0);
      if (r <= 0) return false;                 // 超时或对端关闭
      buf.append(tmp, static_cast<size_t>(r));
      if (buf.size() > kMaxHeader + kMaxBody) return false;
    }
    return true;
  }

  // 读到空行为止，返回不含结尾 "\r\n\r\n" 的头部
  bool read_head(std::string *out) {
    for (;;) {
      const size_t p = buf.find("\r\n\r\n");
      if (p != std::string::npos) {
        *out = buf.substr(0, p);
        buf.erase(0, p + 4);
        return true;
      }
      if (buf.size() > kMaxHeader) return false;
      if (!ensure(buf.size() + 1)) return false;
    }
  }

  bool read_n(size_t n, std::string *out) {
    if (!ensure(n)) return false;
    out->assign(buf, 0, n);
    buf.erase(0, n);
    return true;
  }

  bool read_line(std::string *out) {
    for (;;) {
      const size_t p = buf.find("\r\n");
      if (p != std::string::npos) {
        *out = buf.substr(0, p);
        buf.erase(0, p + 2);
        return true;
      }
      if (buf.size() > 1024) return false;      // chunk 头不可能这么长
      if (!ensure(buf.size() + 1)) return false;
    }
  }
};

Headers parse_headers(const std::string &head) {
  Headers v;
  size_t i = head.find("\r\n");
  if (i == std::string::npos) return v;
  i += 2;
  while (i < head.size()) {
    size_t e = head.find("\r\n", i);
    if (e == std::string::npos) e = head.size();
    const std::string line = head.substr(i, e - i);
    const size_t c = line.find(':');
    if (c != std::string::npos) {
      v.push_back({dlna_util::trim(line.substr(0, c)),
                   dlna_util::trim(line.substr(c + 1))});
    }
    i = e + 2;
  }
  return v;
}

std::string hdr(const Headers &h, const char *name) {
  const std::string want = dlna_util::to_lower(name ? name : "");
  for (const auto &kv : h) {
    if (dlna_util::to_lower(kv.first) == want) return kv.second;
  }
  return std::string();
}

// chunked 必须支持：实测有 App 只发 Transfer-Encoding: chunked 不给长度，
// 按 Content-Length 读会拿到空 body → SetAVTransportURI 恒 402。
bool read_body(Reader *r, const Headers &h, std::string *body) {
  const std::string te = dlna_util::to_lower(hdr(h, "Transfer-Encoding"));
  if (te.find("chunked") != std::string::npos) {
    for (;;) {
      std::string line;
      if (!r->read_line(&line)) return false;
      const size_t semi = line.find(';');       // "1a;ext=1"
      if (semi != std::string::npos) line = line.substr(0, semi);
      line = dlna_util::trim(line);
      if (line.empty()) continue;
      const long chunk = std::strtol(line.c_str(), nullptr, 16);
      if (chunk < 0) return false;
      if (chunk == 0) {
        r->read_line(&line);                    // 尾部空行
        return true;
      }
      if (body->size() + static_cast<size_t>(chunk) > kMaxBody) return false;
      std::string part;
      if (!r->read_n(static_cast<size_t>(chunk), &part)) return false;
      body->append(part);
      r->read_line(&line);                      // chunk 自己的 "\r\n"
    }
  }
  const std::string cl = hdr(h, "Content-Length");
  if (!cl.empty()) {
    const long n = std::strtol(cl.c_str(), nullptr, 10);
    if (n <= 0) return true;
    if (static_cast<size_t>(n) > kMaxBody) return false;
    return r->read_n(static_cast<size_t>(n), body);
  }
  return true;                                  // 没有 body 是合法的
}

// ---------------------------------------------------------------- 写

void send_all(int fd, const std::string &data) {
  size_t off = 0;
  while (off < data.size()) {
    const ssize_t n = ::send(fd, data.data() + off, data.size() - off,
                             MSG_NOSIGNAL);
    if (n <= 0) return;
    off += static_cast<size_t>(n);
  }
}

struct Resp {
  int code = 200;
  std::string ctype = "text/xml; charset=\"utf-8\"";
  std::string body;
  std::vector<std::pair<std::string, std::string>> extra;
};

const char *reason(int code) {
  switch (code) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 412: return "Precondition Failed";
    case 503: return "Service Unavailable";
    default: return "Internal Server Error";
  }
}

std::string render(const Resp &r, bool head_only) {
  std::string s = "HTTP/1.1 " + std::to_string(r.code) + " " + reason(r.code) +
                  "\r\n";
  s += "Content-Type: " + r.ctype + "\r\n";
  s += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
  s += "Server: ";
  s += dlna_desc::server_header();
  s += "\r\n";
  // UPnP 规范要求 HTTP 响应带 DATE（pupnp 之类的客户端不校验，但缺了就不合规）
  s += "Date: " + dlna_util::http_date() + "\r\n";
  s += "EXT:\r\n";
  for (const auto &kv : r.extra) s += kv.first + ": " + kv.second + "\r\n";
  s += "Connection: close\r\n\r\n";
  if (!head_only) s += r.body;
  return s;
}

void reply(int fd, const Resp &r, bool head_only) {
  send_all(fd, render(r, head_only));
}

// ---------------------------------------------------------------- /status

std::string json_escape(const std::string &s) {
  std::string o;
  for (char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char b[8];
          std::snprintf(b, sizeof(b), "\\u%04x", static_cast<unsigned>(c));
          o += b;
        } else {
          o += c;
        }
    }
  }
  return o;
}

std::string status_json() {
  const dlna_state::Snapshot s = dlna_state::snapshot();
  std::string j = "{";
  j += "\"running\":true";
  j += ",\"transport\":\"";
  j += dlna_state::transport_name(s.transport);
  j += "\"";
  j += ",\"title\":\"" + json_escape(s.title) + "\"";
  j += ",\"codec\":\"" + json_escape(s.codec) + "\"";
  j += ",\"uri\":\"" + json_escape(s.uri) + "\"";
  j += ",\"position_ms\":" + std::to_string(s.position_ms);
  j += ",\"duration_ms\":" + std::to_string(s.duration_ms);
  j += ",\"volume\":" + std::to_string(s.volume);
  j += ",\"mute\":";
  j += (s.mute ? "true" : "false");
  j += ",\"subscribers\":" + std::to_string(dlna_gena::subscriber_count());
  j += ",\"last_error\":\"" + json_escape(s.last_error) + "\"";
  j += "}";
  return j;
}

// ---------------------------------------------------------------- 路由

const std::string &scpd_page(const std::string &name) {
  static const std::string avt = dlna_desc::avt_scpd();
  static const std::string rc = dlna_desc::rc_scpd();
  static const std::string cm = dlna_desc::cm_scpd();
  if (name == "AVTransport") return avt;
  if (name == "RenderingControl") return rc;
  return cm;
}

void handle_conn(int fd) {
  struct timeval tv;
  tv.tv_sec = kIoTimeoutMs / 1000;
  tv.tv_usec = (kIoTimeoutMs % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  Reader r;
  r.fd = fd;
  std::string head;
  if (!r.read_head(&head)) {
    ::close(fd);
    return;
  }
  const Headers h = parse_headers(head);

  // 请求行：METHOD SP PATH SP VERSION
  const size_t e0 = head.find("\r\n");
  const std::string line = head.substr(0, e0 == std::string::npos ? head.size() : e0);
  const size_t s1 = line.find(' ');
  if (s1 == std::string::npos) {
    Resp bad;
    bad.code = 400;
    bad.ctype = "text/plain";
    bad.body = "bad request";
    reply(fd, bad, false);
    ::close(fd);
    return;
  }
  const std::string method = line.substr(0, s1);
  size_t s2 = line.find(' ', s1 + 1);
  std::string path = (s2 == std::string::npos) ? line.substr(s1 + 1)
                                              : line.substr(s1 + 1, s2 - s1 - 1);
  const size_t q = path.find('?');
  if (q != std::string::npos) path = path.substr(0, q);

  struct sockaddr_in peer;
  socklen_t plen = sizeof(peer);
  std::string ip = "?";
  if (getpeername(fd, reinterpret_cast<struct sockaddr *>(&peer), &plen) == 0) {
    char b[INET_ADDRSTRLEN] = {0};
    if (inet_ntop(AF_INET, &peer.sin_addr, b, sizeof(b))) ip = b;
  }
  const std::string ua = hdr(h, "User-Agent");

  if (g_ctx.verbose) {
    xz_log::debug("dlna: %s %s 来自 %s UA=%s", method.c_str(), path.c_str(),
                  ip.c_str(), ua.c_str());
  }

  const bool head_only = (method == "HEAD");
  const bool is_get = (method == "GET" || method == "HEAD");

  if (is_get) {
    Resp ok;
    if (path == "/rootDesc.xml") {
      ok.body = dlna_desc::root(g_ctx.friendly_name, g_ctx.uuid, g_ctx.host,
                                g_ctx.port);
      reply(fd, ok, head_only);
    } else if (path == "/AVTransport.xml") {
      ok.body = scpd_page("AVTransport");
      reply(fd, ok, head_only);
    } else if (path == "/RenderingControl.xml") {
      ok.body = scpd_page("RenderingControl");
      reply(fd, ok, head_only);
    } else if (path == "/ConnectionManager.xml") {
      ok.body = scpd_page("ConnectionManager");
      reply(fd, ok, head_only);
    } else if (path == "/status") {
      ok.ctype = "application/json; charset=utf-8";
      ok.body = status_json();
      reply(fd, ok, head_only);
    } else if (path == "/" ) {
      // presentationURL：没有屏幕，给一个纯文本说明（部分控制点会来取）
      ok.ctype = "text/plain; charset=utf-8";
      ok.body = "xiaozhi DLNA renderer\nstatus: /status\n";
      reply(fd, ok, head_only);
    } else {
      Resp nf;
      nf.code = 404;
      nf.ctype = "text/plain; charset=utf-8";
      nf.body = "not found";
      reply(fd, nf, head_only);
    }
    ::close(fd);
    return;
  }

  if (method == "POST" && path.compare(0, 9, "/control/") == 0) {
    const std::string svc = path.substr(9);
    std::string body;
    if (!read_body(&r, h, &body)) {
      Resp bad;
      bad.code = 400;
      bad.ctype = "text/plain";
      bad.body = "bad body";
      reply(fd, bad, false);
      ::close(fd);
      return;
    }
    const dlna_soap::Result res =
        dlna_soap::invoke(svc, hdr(h, "SOAPACTION"), body, ip);
    Resp resp;
    resp.code = res.code;
    resp.body = res.body;
    reply(fd, resp, false);
    ::close(fd);
    return;
  }

  if ((method == "SUBSCRIBE" || method == "UNSUBSCRIBE") &&
      path.compare(0, 7, "/event/") == 0) {
    const std::string svc_name = path.substr(7);
    dlna_gena::Svc svc;
    Resp resp;
    if (!dlna_gena::svc_from_name(svc_name, &svc)) {
      resp.code = 404;
      resp.ctype = "text/plain";
      resp.body = "unknown service";
      reply(fd, resp, false);
      ::close(fd);
      return;
    }
    if (method == "UNSUBSCRIBE") {
      const int code = dlna_gena::unsubscribe(hdr(h, "SID"));
      resp.code = code;
      resp.body.clear();
      reply(fd, resp, false);
      ::close(fd);
      return;
    }
    const std::string sid = hdr(h, "SID");
    if (!sid.empty()) {
      const dlna_gena::SubscribeResult rr =
          dlna_gena::renew(sid, hdr(h, "TIMEOUT"));
      resp.code = rr.code;
      if (rr.code == 200) {
        resp.extra.push_back({"SID", rr.sid});
        resp.extra.push_back({"TIMEOUT", rr.timeout});
      } else {
        resp.ctype = "text/plain";
        resp.body = "unknown SID";
      }
      reply(fd, resp, false);
      ::close(fd);
      return;
    }
    // CALLBACK: <http://ip:port/path>（可能有多条，取第一条）
    const std::string cb_raw = hdr(h, "CALLBACK");
    const size_t lt = cb_raw.find('<');
    const size_t gt = (lt == std::string::npos) ? std::string::npos
                                                : cb_raw.find('>', lt);
    if (lt == std::string::npos || gt == std::string::npos) {
      resp.code = 412;
      resp.ctype = "text/plain";
      resp.body = "bad CALLBACK";
      reply(fd, resp, false);
      ::close(fd);
      return;
    }
    const std::string callback = cb_raw.substr(lt + 1, gt - lt - 1);
    const dlna_gena::SubscribeResult rr =
        dlna_gena::subscribe(svc, callback, hdr(h, "TIMEOUT"));
    resp.code = rr.code;
    if (rr.code == 200) {
      resp.extra.push_back({"SID", rr.sid});
      resp.extra.push_back({"TIMEOUT", rr.timeout});
    } else {
      resp.ctype = "text/plain";
      resp.body = "bad CALLBACK";
    }
    reply(fd, resp, false);
    ::close(fd);
    return;
  }

  Resp nf;
  nf.code = 404;
  nf.ctype = "text/plain; charset=utf-8";
  nf.body = "not found";
  reply(fd, nf, head_only);
  ::close(fd);
}

void accept_loop() {
  while (g_run.load()) {
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    const int fd = ::accept(g_listen, reinterpret_cast<struct sockaddr *>(&from), &fl);
    if (fd < 0) {
      if (!g_run.load()) break;
      continue;                      // EINTR / ECONNABORTED：继续
    }
    if (g_active.load() >= kMaxConcurrent) {
      // 超并发：直接关掉。设备只有 4 核，宁可让控制点重试，也不能把线程打爆。
      xz_log::warn("dlna: HTTP 并发到上限 %d，拒绝新连接", kMaxConcurrent);
      ::close(fd);
      continue;
    }
    g_active.fetch_add(1);
    std::thread([fd]() {
      handle_conn(fd);
      g_active.fetch_sub(1);
    }).detach();
  }
}

}  // namespace

bool start(const Ctx &ctx) {
  if (g_run.load()) return true;
  g_ctx = ctx;
  if (g_ctx.port <= 0 || g_ctx.port > 65535) {
    xz_log::error("dlna: HTTP 端口非法 %d", g_ctx.port);
    return false;
  }

  g_listen = ::socket(AF_INET, SOCK_STREAM, 0);
  if (g_listen < 0) {
    xz_log::error("dlna: HTTP socket 失败 errno=%d", errno);
    return false;
  }
  int one = 1;
  setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  struct sockaddr_in addr;
  std::memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(g_ctx.port));
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (::bind(g_listen, reinterpret_cast<struct sockaddr *>(&addr),
             sizeof(addr)) != 0) {
    xz_log::error("dlna: 端口 %d 绑定失败 errno=%d（被占用？）", g_ctx.port, errno);
    ::close(g_listen);
    g_listen = -1;
    return false;
  }
  if (::listen(g_listen, 8) != 0) {
    xz_log::error("dlna: listen 失败 errno=%d", errno);
    ::close(g_listen);
    g_listen = -1;
    return false;
  }

  g_run.store(true);
  g_thr = std::thread(accept_loop);
  xz_log::info("dlna: HTTP 就绪（%d/tcp，%s）", g_ctx.port,
               g_ctx.friendly_name.c_str());
  return true;
}

void stop() {
  if (!g_run.exchange(false)) return;
  if (g_listen >= 0) {
    ::shutdown(g_listen, SHUT_RDWR);
    ::close(g_listen);
    g_listen = -1;
  }
  if (g_thr.joinable()) g_thr.join();
}

}  // namespace dlna_http
