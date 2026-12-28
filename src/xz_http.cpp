#include "xz_http.h"

#include "xz_log.h"
#include "xz_tls.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

namespace xz_http {
namespace {

struct Url {
  bool tls = false;
  std::string host;
  int port = 0;
  std::string path = "/";
};

std::string to_lower(std::string s) {
  for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string trim(const std::string &s) {
  size_t a = 0;
  while (a < s.size() && (s[a] == ' ' || s[a] == '\t')) a++;
  size_t b = s.size();
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
  return s.substr(a, b - a);
}

bool parse_url_impl(const std::string &url, Url *out, std::string *err) {
  size_t scheme = url.find("://");
  if (scheme == std::string::npos) {
    if (err) *err = "URL 缺少 scheme";
    return false;
  }
  std::string proto = to_lower(url.substr(0, scheme));
  // ws/wss 与 http/https 的 host/port/path 语义一致，默认端口也相同（80/443）。
  // 统一在这里接受，调用方不必自己换 scheme。
  if (proto != "http" && proto != "https" && proto != "ws" && proto != "wss") {
    if (err) *err = "只支持 http/https/ws/wss";
    return false;
  }
  out->tls = (proto == "https" || proto == "wss");
  out->port = out->tls ? 443 : 80;

  size_t host_start = scheme + 3;
  size_t path_start = url.find('/', host_start);
  std::string authority = (path_start == std::string::npos)
                              ? url.substr(host_start)
                              : url.substr(host_start, path_start - host_start);
  out->path = (path_start == std::string::npos) ? "/" : url.substr(path_start);

  size_t frag = out->path.find('#');
  if (frag != std::string::npos) out->path.resize(frag);
  if (out->path.empty()) out->path = "/";

  if (authority.empty()) {
    if (err) *err = "URL 缺少 host";
    return false;
  }
  if (authority[0] == '[') {
    if (err) *err = "暂不支持 IPv6";
    return false;
  }

  size_t colon = authority.rfind(':');
  if (colon != std::string::npos && authority.find(':') == colon) {
    out->host = authority.substr(0, colon);
    int p = std::atoi(authority.c_str() + colon + 1);
    if (p <= 0 || p > 65535) {
      if (err) *err = "端口非法";
      return false;
    }
    out->port = p;
  } else {
    out->host = authority;
  }

  if (out->host.empty()) {
    if (err) *err = "URL host 为空";
    return false;
  }
  return true;
}

std::string resolve_location(const std::string &base, const std::string &loc) {
  if (loc.rfind("http://", 0) == 0 || loc.rfind("https://", 0) == 0) return loc;

  Url b;
  std::string e;
  if (!parse_url_impl(base, &b, &e)) return loc;

  if (loc.rfind("//", 0) == 0) {
    return std::string(b.tls ? "https:" : "http:") + loc;
  }
  if (!loc.empty() && loc[0] == '/') {
    return std::string(b.tls ? "https://" : "http://") + b.host +
           ((b.port == (b.tls ? 443 : 80)) ? "" : (":" + std::to_string(b.port))) + loc;
  }

  std::string dir = b.path;
  size_t slash = dir.rfind('/');
  if (slash == std::string::npos) {
    dir = "/";
  } else {
    dir = dir.substr(0, slash + 1);
  }
  return std::string(b.tls ? "https://" : "http://") + b.host +
         ((b.port == (b.tls ? 443 : 80)) ? "" : (":" + std::to_string(b.port))) + dir + loc;
}

// 带缓冲的读取器：解决"响应头读取时把 body 一起读进来"的问题。
struct Reader {
  xz_tls::Conn *conn = nullptr;
  int timeout_ms = 10000;
  std::string buf;

  bool fill() {
    char tmp[2048];
    int n = conn->read(tmp, sizeof(tmp), timeout_ms);
    if (n <= 0) return false;
    buf.append(tmp, static_cast<size_t>(n));
    return true;
  }

  bool read_line(std::string *out) {
    while (true) {
      size_t p = buf.find('\n');
      if (p != std::string::npos) {
        *out = buf.substr(0, p);
        buf.erase(0, p + 1);
        if (!out->empty() && out->back() == '\r') out->pop_back();
        return true;
      }
      if (buf.size() > 8192) return false;
      if (!fill()) return false;
    }
  }

  bool read_n(size_t n, std::string *out) {
    while (buf.size() < n) {
      if (!fill()) return false;
    }
    *out = buf.substr(0, n);
    buf.erase(0, n);
    return true;
  }

  // 读到连接关闭；超时视为结束（宽松，兼容无 Content-Length 的响应）
  bool read_to_close(std::string *out, size_t max_body) {
    out->clear();
    out->swap(buf);
    while (out->size() < max_body) {
      char tmp[2048];
      int n = conn->read(tmp, sizeof(tmp), timeout_ms);
      if (n == 0 || n == -2) return true;
      if (n < 0) return false;
      out->append(tmp, static_cast<size_t>(n));
    }
    return true;
  }
};

bool read_chunked(Reader *r, std::string *body, size_t max_body) {
  body->clear();
  while (true) {
    std::string line;
    if (!r->read_line(&line)) return false;
    char *end = nullptr;
    long size = std::strtol(line.c_str(), &end, 16);
    if (end == line.c_str() || size < 0) return false;
    if (size == 0) {
      // trailer：读空行为止
      std::string t;
      while (r->read_line(&t) && !t.empty()) {
      }
      return true;
    }
    if (body->size() + static_cast<size_t>(size) > max_body) return false;
    std::string chunk;
    if (!r->read_n(static_cast<size_t>(size), &chunk)) return false;
    body->append(chunk);
    std::string crlf;
    if (!r->read_line(&crlf)) return false;  // chunk 后的 CRLF
  }
}

std::string header_value(const std::string &raw_headers, const char *name) {
  std::string want = to_lower(name);
  size_t pos = 0;
  while (pos < raw_headers.size()) {
    size_t e = raw_headers.find("\r\n", pos);
    if (e == std::string::npos) e = raw_headers.size();
    std::string line = raw_headers.substr(pos, e - pos);
    size_t colon = line.find(':');
    if (colon != std::string::npos && to_lower(trim(line.substr(0, colon))) == want) {
      return trim(line.substr(colon + 1));
    }
    pos = e + 2;
  }
  return "";
}

bool send_all(xz_tls::Conn *c, const std::string &data, int timeout_ms) {
  size_t done = 0;
  while (done < data.size()) {
    int n = c->write(data.data() + done, data.size() - done, timeout_ms);
    if (n <= 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

bool do_once(const Request &req, const Url &url, Response *resp, std::string *err) {
  xz_tls::Conn conn;
  if (!conn.connect(url.host.c_str(), url.port, url.tls, req.timeout_ms)) {
    if (err) *err = conn.last_error();
    return false;
  }

  std::string host_header = url.host;
  if ((url.tls && url.port != 443) || (!url.tls && url.port != 80)) {
    host_header += ":" + std::to_string(url.port);
  }

  bool has_ua = false;
  bool has_ctype = false;
  bool has_accept = false;
  for (const auto &h : req.headers) {
    std::string k = to_lower(h.first);
    if (k == "user-agent") has_ua = true;
    if (k == "content-type") has_ctype = true;
    if (k == "accept") has_accept = true;
  }

  std::string raw;
  raw.reserve(512 + req.body.size());
  raw += req.method + " " + url.path + " HTTP/1.1\r\n";
  raw += "Host: " + host_header + "\r\n";
    if (!has_ua) raw += "User-Agent: dingdong-mini2/0.1.0\r\n";
  if (!has_accept) raw += "Accept: */*\r\n";
  if (!has_ctype && !req.body.empty()) raw += "Content-Type: application/json\r\n";
  raw += "Connection: close\r\n";
  for (const auto &h : req.headers) {
    if (h.first.empty()) continue;
    raw += h.first + ": " + h.second + "\r\n";
  }
  raw += "Content-Length: " + std::to_string(req.body.size()) + "\r\n\r\n";
  raw += req.body;

  if (!send_all(&conn, raw, req.timeout_ms)) {
    if (err) *err = conn.last_error();
    return false;
  }

  Reader reader;
  reader.conn = &conn;
  reader.timeout_ms = req.timeout_ms;

  std::string head_line;
  if (!reader.read_line(&head_line)) {
    if (err) *err = "读响应状态行失败";
    return false;
  }
  int status = 0;
  if (std::sscanf(head_line.c_str(), "HTTP/%*d.%*d %d", &status) != 1 || status <= 0) {
    if (err) *err = "响应状态行非法: " + head_line;
    return false;
  }

  std::string headers;
  while (true) {
    std::string line;
    if (!reader.read_line(&line)) {
      if (err) *err = "读响应头失败";
      return false;
    }
    if (line.empty()) break;
    headers += line + "\r\n";
    if (headers.size() > 8192) {
      if (err) *err = "响应头过大";
      return false;
    }
  }

  resp->status = status;
  resp->raw_headers = headers;
  resp->body.clear();

  // 3xx 交给上层处理；这里不读 body
  if (status >= 300 && status < 400) return true;

  std::string te = to_lower(header_value(headers, "transfer-encoding"));
  if (te.find("chunked") != std::string::npos) {
    if (!read_chunked(&reader, &resp->body, req.max_body)) {
      if (err) *err = "chunked 解析失败";
      return false;
    }
    return true;
  }

  std::string cl = header_value(headers, "content-length");
  if (!cl.empty()) {
    long n = std::atol(cl.c_str());
    if (n < 0 || static_cast<size_t>(n) > req.max_body) {
      if (err) *err = "Content-Length 非法或过大";
      return false;
    }
    if (!reader.read_n(static_cast<size_t>(n), &resp->body)) {
      if (err) *err = "读 body 失败";
      return false;
    }
    return true;
  }

  if (!reader.read_to_close(&resp->body, req.max_body)) {
    if (err) *err = "读 body（到关闭）失败";
    return false;
  }
  return true;
}

}  // namespace

bool parse_url(const std::string &url, bool *tls, std::string *host, int *port,
               std::string *path, std::string *err) {
  Url u;
  if (!parse_url_impl(url, &u, err)) return false;
  if (tls) *tls = u.tls;
  if (host) *host = u.host;
  if (port) *port = u.port;
  if (path) *path = u.path;
  return true;
}

bool perform(const Request &req, Response *resp, std::string *err) {
  if (resp == nullptr) return false;
  resp->status = 0;
  resp->body.clear();
  resp->raw_headers.clear();
  resp->final_url = req.url;

  std::string cur = req.url;
  for (int redirect = 0; redirect <= 2; redirect++) {
    Url url;
    std::string e;
    if (!parse_url_impl(cur, &url, &e)) {
      if (err) *err = e;
      return false;
    }

    Request one = req;
    one.url = cur;
    Response r;
    if (!do_once(one, url, &r, &e)) {
      if (err) *err = e;
      return false;
    }

    if (r.status >= 300 && r.status < 400) {
      std::string loc = header_value(r.raw_headers, "location");
      if (loc.empty() || redirect == 2) {
        if (err) *err = "重定向缺少 Location 或次数过多";
        return false;
      }
      cur = resolve_location(cur, loc);
      xz_log::info("http: redirect %d -> %s", r.status, cur.c_str());
      continue;
    }

    r.final_url = cur;
    *resp = r;
    return true;
  }
  if (err) *err = "重定向次数过多";
  return false;
}

}  // namespace xz_http
