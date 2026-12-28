// dlna_gena.cpp
#include "dlna_gena.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "dlna_desc.h"
#include "dlna_state.h"
#include "dlna_net.h"
#include "dlna_util.h"
#include "xz_log.h"

namespace dlna_gena {
namespace {

constexpr int kDefaultTimeoutS = 1800;
constexpr int kSendTimeoutMs = 3000;

struct Sub {
  std::string sid;
  Svc svc = Svc::kAvt;
  std::string host;
  int port = 80;
  std::string path = "/";
  unsigned seq = 1;              // 初始事件已用 0
  int64_t expires_ms = 0;
};

struct Job {
  std::string sid;
  Svc svc = Svc::kAvt;
  std::string body;
  bool initial = false;          // 初始事件用 SEQ=0
};

std::mutex g_mu;
std::vector<Sub> g_subs;
std::deque<Job> g_q;
std::condition_variable g_cv;
std::thread g_thr;
bool g_run = false;

int64_t now_ms() { return dlna_util::now_ms(); }

int parse_timeout(const std::string &h) {
  // "Second-1800" / "Second-infinite" / "1800" / 空
  const std::string s = dlna_util::to_lower(dlna_util::trim(h));
  if (s.empty()) return kDefaultTimeoutS;
  if (s.find("infinite") != std::string::npos) return 86400;   // 我们自己给上限
  size_t i = 0;
  while (i < s.size() && (s[i] < '0' || s[i] > '9')) ++i;
  if (i >= s.size()) return kDefaultTimeoutS;
  const int v = std::atoi(s.c_str() + i);
  if (v < 60) return 60;
  if (v > 86400) return 86400;
  return v;
}

std::string timeout_header(int sec) {
  std::string t = "Second-";
  t += std::to_string(sec);
  return t;
}

bool parse_http_url(const std::string &url, std::string *host, int *port,
                    std::string *path) {
  const size_t p = url.find("://");
  if (p == std::string::npos) return false;
  const std::string scheme = dlna_util::to_lower(url.substr(0, p));
  const int def_port = (scheme == "https") ? 443 : 80;
  size_t i = p + 3;
  const size_t slash = url.find('/', i);
  std::string authority = (slash == std::string::npos) ? url.substr(i)
                                                      : url.substr(i, slash - i);
  *path = (slash == std::string::npos) ? "/" : url.substr(slash);
  if (authority.empty()) return false;
  const size_t colon = authority.rfind(':');
  if (colon != std::string::npos) {
    *host = authority.substr(0, colon);
    *port = std::atoi(authority.c_str() + colon + 1);
    if (*port <= 0) *port = def_port;
  } else {
    *host = authority;
    *port = def_port;
  }
  return !host->empty();
}

int connect_tcp(const std::string &host, int port, int timeout_ms) {
  struct addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *res = nullptr;
  const std::string port_s = std::to_string(port);
  if (getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res) != 0 || !res) {
    return -1;
  }
  int fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (fd < 0) {
    freeaddrinfo(res);
    return -1;
  }
  // 非阻塞 connect + 超时，避免设备卡在一个不响应的手机上
  const int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
  if (rc != 0) {
    fd_set wf;
    FD_ZERO(&wf);
    FD_SET(fd, &wf);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    rc = select(fd + 1, nullptr, &wf, nullptr, &tv);
    if (rc <= 0) {
      ::close(fd);
      freeaddrinfo(res);
      return -1;
    }
    int err = 0;
    socklen_t el = sizeof(err);
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
    if (err != 0) {
      ::close(fd);
      freeaddrinfo(res);
      return -1;
    }
  }
  fcntl(fd, F_SETFL, flags);
  freeaddrinfo(res);
  struct timeval stv;
  stv.tv_sec = timeout_ms / 1000;
  stv.tv_usec = (timeout_ms % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &stv, sizeof(stv));
  return fd;
}

// 一次投递：发 NOTIFY，读状态行（读不到不算失败 —— 很多手机不读事件体但必须收）
void deliver(const Sub &sub, unsigned seq, const std::string &body) {
  const int fd = connect_tcp(sub.host, sub.port, kSendTimeoutMs);
  if (fd < 0) {
    xz_log::debug("dlna: NOTIFY 连不上 %s:%d（%s）", sub.host.c_str(), sub.port,
                  sub.sid.c_str());
    return;
  }
  std::string req = "NOTIFY " + sub.path + " HTTP/1.1\r\n";
  req += "HOST: " + sub.host + ":" + std::to_string(sub.port) + "\r\n";
  req += "CONTENT-TYPE: text/xml; charset=\"utf-8\"\r\n";
  req += "CONTENT-LENGTH: " + std::to_string(body.size()) + "\r\n";
  req += "NT: upnp:event\r\n";
  req += "NTS: upnp:propchange\r\n";
  req += "SID: " + sub.sid + "\r\n";
  req += "SEQ: " + std::to_string(seq) + "\r\n";
  req += "Connection: close\r\n\r\n";
  req += body;

  size_t sent = 0;
  while (sent < req.size()) {
    const ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) break;
    sent += static_cast<size_t>(n);
  }
  char rbuf[256];
  const ssize_t rn = ::recv(fd, rbuf, sizeof(rbuf) - 1, 0);
  if (rn > 0) {
    rbuf[rn] = '\0';
    // 只记异常码，200 是常态不打日志（每次事件都打会把日志刷爆）
    if (rbuf[0] != 'H' || std::strncmp(rbuf, "HTTP/1.1 200", 12) != 0) {
      std::string line(rbuf, static_cast<size_t>(rn));
      const size_t e = line.find("\r\n");
      if (e != std::string::npos) line = line.substr(0, e);
      xz_log::debug("dlna: NOTIFY %s 回 %s", sub.sid.c_str(), line.c_str());
    }
  }
  ::close(fd);
}

std::string prop(const char *name, const std::string &value) {
  std::string x = "<e:property><";
  x += name;
  x += ">";
  x += dlna_util::xml_escape(value);
  x += "</";
  x += name;
  x += "></e:property>";
  return x;
}

std::string prop_attr(const char *name, const char *attr, const std::string &value) {
  std::string x = "<e:property><";
  x += name;
  x += " ";
  x += attr;
  x += "=\"Master\">";
  x += dlna_util::xml_escape(value);
  x += "</";
  x += name;
  x += "></e:property>";
  return x;
}

std::string transport_actions() {
  switch (dlna_state::transport()) {
    case dlna_state::Transport::kPlaying: return "Stop,Pause,Seek";
    case dlna_state::Transport::kPaused: return "Play,Stop,Seek";
    case dlna_state::Transport::kStopped: return "Play,Seek";
    default: return "";
  }
}

// ---- LastChange 正文（AVTransport / RenderingControl 的事件体）----
// 为什么必须补：pupnp 系控制器（网易云就是）**只解析 LastChange 里嵌套的
// Event/InstanceID**，顶层扁平属性一律忽略。缺了它，曲终后 App 既不重播也不推进，
// 而是每秒 ~40 次 GetPositionInfo、每 15~30 秒重新 SUBSCRIBE（2026-12-14 实测）。
// LastChange 是**文本属性**：里面整段 XML 必须再转义一次（外层 prop() 负责）。
std::string last_change_avt() {
  const dlna_state::Snapshot s = dlna_state::snapshot();
  std::string e =
      "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\">"
      "<InstanceID val=\"0\">";
  // transport_name() 返回 const char*：必须显式包成 std::string，
  // 否则 `"字面量" + const char*` 是"两个指针相加"，编译直接报 invalid operands。
  e += std::string("<TransportState val=\"") +
       dlna_state::transport_name(s.transport) + "\"/>";
  e += "<TransportStatus val=\"";
  e += (s.last_error.empty() ? "OK" : "ERROR_OCCURRED");
  e += "\"/>";
  e += "<CurrentTransportActions val=\"" + transport_actions() + "\"/>";
  e += "<CurrentTrackDuration val=\"" + dlna_util::fmt_hms(s.duration_ms) + "\"/>";
  e += "<CurrentTrackURI val=\"" + dlna_util::xml_escape(s.uri) + "\"/>";
  e += "<AVTransportURI val=\"" + dlna_util::xml_escape(s.uri) + "\"/>";
  e += "<CurrentTrackMetaData val=\"" +
       dlna_util::xml_escape(dlna_state::metadata()) + "\"/>";
  e += "<CurrentPlayMode val=\"NORMAL\"/><NumberOfTracks val=\"1\"/>";
  e += "<CurrentTrack val=\"";
  e += (s.transport == dlna_state::Transport::kNoMedia ? "0" : "1");
  e += "\"/></InstanceID></Event>";
  return e;
}

std::string last_change_rc() {
  std::string e =
      "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\">"
      "<InstanceID val=\"0\">";
  e += "<Volume channel=\"Master\" val=\"" +
       std::to_string(dlna_state::volume()) + "\"/>";
  e += "<Mute channel=\"Master\" val=\"";
  e += (dlna_state::mute() ? "1" : "0");
  e += "\"/></InstanceID></Event>";
  return e;
}

std::string build_event(Svc svc) {
  std::string x =
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
      "<e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">";
  switch (svc) {
    case Svc::kAvt: {
      const dlna_state::Snapshot s = dlna_state::snapshot();
      // 标准形态（pupnp 认这个）；下面那组扁平属性保留给"只看顶层属性"的简单客户端
      x += prop("LastChange", last_change_avt());
      x += prop("TransportState", dlna_state::transport_name(s.transport));
      x += prop("TransportStatus", s.last_error.empty() ? "OK" : "ERROR_OCCURRED");
      x += prop("CurrentTransportActions", transport_actions());
      x += prop("CurrentTrackDuration", dlna_util::fmt_hms(s.duration_ms));
      x += prop("CurrentTrackURI", s.uri);
      x += prop("AVTransportURI", s.uri);
      x += prop("CurrentTrackMetaData", dlna_state::metadata());
      x += prop("CurrentPlayMode", "NORMAL");
      break;
    }
    case Svc::kRc: {
      x += prop("LastChange", last_change_rc());
      x += prop_attr("Volume", "channel", std::to_string(dlna_state::volume()));
      x += prop_attr("Mute", "channel", dlna_state::mute() ? "1" : "0");
      break;
    }
    case Svc::kCm: {
      x += prop("SourceProtocolInfo", "");
      x += prop("SinkProtocolInfo", dlna_desc::sink_protocol_info());
      x += prop("CurrentConnectionIDs", "0");
      break;
    }
  }
  x += "</e:propertyset>";
  return x;
}

void worker() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lk(g_mu);
      g_cv.wait(lk, [] { return !g_q.empty() || !g_run; });
      if (!g_run && g_q.empty()) return;
      job = g_q.front();
      g_q.pop_front();
    }
    // 出队时才查订阅者：排队期间退订的就不发了
    Sub sub;
    unsigned seq = 1;
    {
      std::lock_guard<std::mutex> lk(g_mu);
      bool found = false;
      for (Sub &s : g_subs) {
        if (s.sid == job.sid) {
          sub = s;
          found = true;
          if (job.initial) {
            seq = 0;
          } else {
            seq = s.seq;
            ++s.seq;
          }
          break;
        }
      }
      if (!found) continue;
    }
    deliver(sub, seq, job.body);
  }
}

void enqueue(Svc svc, const std::string &sid, const std::string &body, bool initial) {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_subs.empty()) return;
    Job j;
    j.sid = sid;
    j.svc = svc;
    j.body = body;
    j.initial = initial;
    g_q.push_back(std::move(j));
  }
  g_cv.notify_one();
}

void enqueue_all(Svc svc) {
  std::vector<std::string> sids;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    for (const Sub &s : g_subs) {
      if (s.svc == svc) sids.push_back(s.sid);
    }
    if (sids.empty()) return;
    const std::string body = build_event(svc);
    for (const std::string &sid : sids) {
      Job j;
      j.sid = sid;
      j.svc = svc;
      j.body = body;
      g_q.push_back(std::move(j));
    }
  }
  g_cv.notify_all();
}

void drop_expired_locked() {
  const int64_t t = now_ms();
  for (size_t i = g_subs.size(); i > 0; --i) {
    if (g_subs[i - 1].expires_ms < t) g_subs.erase(g_subs.begin() + (i - 1));
  }
}

}  // namespace

const char *svc_name(Svc s) {
  switch (s) {
    case Svc::kAvt: return "AVTransport";
    case Svc::kRc: return "RenderingControl";
    case Svc::kCm: return "ConnectionManager";
  }
  return "AVTransport";
}

bool svc_from_name(const std::string &name, Svc *out) {
  if (name == "AVTransport") { if (out) *out = Svc::kAvt; return true; }
  if (name == "RenderingControl") { if (out) *out = Svc::kRc; return true; }
  if (name == "ConnectionManager") { if (out) *out = Svc::kCm; return true; }
  return false;
}

SubscribeResult subscribe(Svc svc, const std::string &callback,
                          const std::string &timeout_hdr) {
  SubscribeResult r;
  std::string host, path;
  int port = 80;
  if (!parse_http_url(callback, &host, &port, &path)) {
    xz_log::warn("dlna: SUBSCRIBE 的 CALLBACK 无法解析：%s", callback.c_str());
    r.code = 412;
    return r;
  }
  const int sec = parse_timeout(timeout_hdr);
  r.timeout = timeout_header(sec);
  r.sid = "uuid:";
  {
    // SID 只需在"本进程存活期间"唯一，且不同订阅者不能撞。
    // counter 用 atomic：SUBSCRIBE 可能并发（手机同时订阅两个 service）。
    static std::atomic<unsigned> counter{0};
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%08x-%04x-%04x",
                  static_cast<unsigned>(now_ms()),
                  counter.fetch_add(1), static_cast<unsigned>(sec));
    r.sid += buf;
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    drop_expired_locked();
    Sub s;
    s.sid = r.sid;
    s.svc = svc;
    s.host = host;
    s.port = port;
    s.path = path;
    s.seq = 1;
    s.expires_ms = now_ms() + static_cast<int64_t>(sec) * 1000;
    g_subs.push_back(s);
    if (!g_run) {
      g_run = true;
      g_thr = std::thread(worker);
    }
  }
  xz_log::info("dlna: SUBSCRIBE %s → %s:%d%s（SID=%s，%d 秒）", svc_name(svc),
               host.c_str(), port, path.c_str(), r.sid.c_str(), sec);
  enqueue(svc, r.sid, build_event(svc), true);
  return r;
}

SubscribeResult renew(const std::string &sid, const std::string &timeout_hdr) {
  SubscribeResult r;
  r.sid = sid;
  const int sec = parse_timeout(timeout_hdr);
  r.timeout = timeout_header(sec);
  std::lock_guard<std::mutex> lk(g_mu);
  for (Sub &s : g_subs) {
    if (s.sid == sid) {
      s.expires_ms = now_ms() + static_cast<int64_t>(sec) * 1000;
      return r;
    }
  }
  r.code = 412;
  return r;
}

int unsubscribe(const std::string &sid) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (size_t i = 0; i < g_subs.size(); ++i) {
    if (g_subs[i].sid == sid) {
      g_subs.erase(g_subs.begin() + static_cast<long>(i));
      xz_log::info("dlna: UNSUBSCRIBE %s", sid.c_str());
      return 200;
    }
  }
  // 未知 SID 也回 200：实测有 App 拿上一进程的 SID 来退订，
  // 回 412 会让它认为设备异常、进而整台设备从列表里消失
  xz_log::info("dlna: UNSUBSCRIBE 未知 SID %s（容忍，回 200）", sid.c_str());
  return 200;
}

void notify_transport() { enqueue_all(Svc::kAvt); }
void notify_volume() { enqueue_all(Svc::kRc); }

void start() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_run) return;
  g_run = true;
  g_thr = std::thread(worker);
}

void stop() {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_run) return;
    g_run = false;
    g_subs.clear();
    g_q.clear();
  }
  g_cv.notify_all();
  if (g_thr.joinable()) g_thr.join();
}

int subscriber_count() {
  std::lock_guard<std::mutex> lk(g_mu);
  return static_cast<int>(g_subs.size());
}

}  // namespace dlna_gena
