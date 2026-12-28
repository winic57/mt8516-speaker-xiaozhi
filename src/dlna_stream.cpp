// dlna_stream.cpp —— 流式 HTTP（GET + chunked + 带回退缓冲的 seek）
//
// ★ 为什么必须有回退缓冲（2026-12-13 实测踩出来的）：
//   解码器在解析头部时会 seek 回前面几个字节（dr_wav 对齐 chunk、dr_mp3 找 Xing 头）。
//   一开始我只用 HTTP Range 实现 seek，结果 **Python http.server 不支持 Range**，
//   wav_on_seek 直接返回失败 → drwav_init 报"不是合法 WAV"。
//   真实世界里"能投但服务器不给 Range"很常见，所以流本身必须能回退：
//   读过的字节留在 hist_ 里（上限 256KB），seek 命中就直接改游标，不打网络。
#include "dlna_stream.h"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "dlna_util.h"
#include "xz_log.h"

namespace dlna_stream {
namespace {

constexpr int kConnectTimeoutMs = 8000;
constexpr int kReadTimeoutMs = 15000;
constexpr size_t kMaxHead = 8192;
// 回退缓冲上限：要能装下"解码器在头部附近的所有 seek"（实测 dr_wav/dr_mp3 都在 4KB 内），
// 又不能让内存无界增长（长音频是流式的，几十 MB）。
constexpr size_t kHistMax = 256 * 1024;

bool parse_url(const std::string &url, std::string *host, int *port,
               std::string *path, std::string *err) {
  const size_t p = url.find("://");
  if (p == std::string::npos) {
    if (err) *err = "URL 里没有 scheme";
    return false;
  }
  const std::string scheme = dlna_util::to_lower(url.substr(0, p));
  if (scheme != "http") {
    if (err) *err = "只支持 http://（实测两家 App 都给 http 直链）";
    return false;
  }
  size_t i = p + 3;
  const size_t slash = url.find('/', i);
  std::string authority =
      (slash == std::string::npos) ? url.substr(i) : url.substr(i, slash - i);
  *path = (slash == std::string::npos) ? "/" : url.substr(slash);
  if (authority.empty()) {
    if (err) *err = "URL 里没有 host";
    return false;
  }
  const size_t at = authority.rfind('@');
  if (at != std::string::npos) authority = authority.substr(at + 1);
  const size_t colon = authority.rfind(':');
  if (colon != std::string::npos) {
    *host = authority.substr(0, colon);
    *port = std::atoi(authority.c_str() + colon + 1);
    if (*port <= 0 || *port > 65535) *port = 80;
  } else {
    *host = authority;
    *port = 80;
  }
  return !host->empty();
}

int connect_tcp(const std::string &host, int port, std::string *err) {
  struct addrinfo hints;
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *res = nullptr;
  const std::string port_s = std::to_string(port);
  if (getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res) != 0 || !res) {
    if (err) *err = "DNS 解析失败";
    return -1;
  }
  int fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (fd < 0) {
    freeaddrinfo(res);
    if (err) *err = "socket 失败";
    return -1;
  }
  const int flags = fcntl(fd, F_GETFL, 0);
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  if (::connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
    fd_set wf;
    FD_ZERO(&wf);
    FD_SET(fd, &wf);
    struct timeval tv;
    tv.tv_sec = kConnectTimeoutMs / 1000;
    tv.tv_usec = (kConnectTimeoutMs % 1000) * 1000;
    const int rc = select(fd + 1, nullptr, &wf, nullptr, &tv);
    int soerr = 0;
    socklen_t el = sizeof(soerr);
    if (rc > 0) getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &el);
    if (rc <= 0 || soerr != 0) {
      ::close(fd);
      freeaddrinfo(res);
      if (err) *err = "连接超时或失败";
      return -1;
    }
  }
  fcntl(fd, F_SETFL, flags);
  freeaddrinfo(res);

  struct timeval rtv;
  rtv.tv_sec = kReadTimeoutMs / 1000;
  rtv.tv_usec = (kReadTimeoutMs % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));
  return fd;
}

std::string hval(const std::string &head, const char *name) {
  const std::string want = dlna_util::to_lower(name ? name : "");
  size_t i = head.find("\r\n");
  if (i == std::string::npos) return std::string();
  i += 2;
  while (i < head.size()) {
    size_t e = head.find("\r\n", i);
    if (e == std::string::npos) e = head.size();
    const std::string line = head.substr(i, e - i);
    const size_t c = line.find(':');
    if (c != std::string::npos &&
        dlna_util::to_lower(dlna_util::trim(line.substr(0, c))) == want) {
      return dlna_util::trim(line.substr(c + 1));
    }
    i = e + 2;
  }
  return std::string();
}

}  // namespace

Stream::~Stream() { close(); }

void Stream::close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  eof_ = false;
  io_error_ = false;
  end_ = End::kNone;
  chunk_left_ = 0;
  chunk_done_ = false;
}

bool Stream::connect_and_send(int64_t range_from, std::string *err) {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  fd_ = connect_tcp(host_, port_, err);
  if (fd_ < 0) return false;

  std::string req = "GET " + path_ + " HTTP/1.1\r\n";
  req += "Host: " + host_ + "\r\n";
  req += "User-Agent: xiaozhi-dmr/0.1\r\n";
  req += "Accept: */*\r\n";
  req += "Connection: close\r\n";
  if (range_from > 0) {
    req += "Range: bytes=" + std::to_string(range_from) + "-\r\n";
  }
  req += "\r\n";

  size_t off = 0;
  while (off < req.size()) {
    const ssize_t n = ::send(fd_, req.data() + off, req.size() - off, MSG_NOSIGNAL);
    if (n <= 0) {
      if (err) *err = "发送请求失败";
      ::close(fd_);
      fd_ = -1;
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

bool Stream::open(const std::string &url, std::string *ctype, std::string *err) {
  url_ = url;
  if (!parse_url(url, &host_, &port_, &path_, err)) return false;
  hist_.clear();
  hist_base_ = 0;
  cursor_ = 0;
  io_error_ = false;
  if (!connect_and_send(0, err)) return false;
  if (!read_head(err, 0)) {
    close();
    return false;
  }
  if (ctype) *ctype = ctype_;
  return true;
}

bool Stream::read_head(std::string *err, int64_t range_from) {
  pre_.clear();
  pre_pos_ = 0;
  std::string head;
  std::string body_head;   // 响应头和 body 一起收到时，多出来的那段属于 body
  for (;;) {
    char tmp[1024];
    const ssize_t n = ::recv(fd_, tmp, sizeof(tmp), 0);
    if (n <= 0) {
      if (err) *err = "读响应头失败（连接被关或超时）";
      return false;
    }
    head.append(tmp, static_cast<size_t>(n));
    const size_t p = head.find("\r\n\r\n");
    if (p != std::string::npos) {
      body_head = head.substr(p + 4);
      head.resize(p);
      break;
    }
    if (head.size() > kMaxHead) {
      if (err) *err = "响应头过长";
      return false;
    }
  }

  if (head.compare(0, 5, "HTTP/") != 0) {
    if (err) *err = "不是 HTTP 响应";
    return false;
  }
  const size_t sp = head.find(' ');
  const int code = (sp == std::string::npos) ? 0 : std::atoi(head.c_str() + sp + 1);
  if (code == 206) {
    accept_ranges_ = true;
  } else if (code != 200) {
    if (err) *err = "HTTP " + std::to_string(code);
    xz_log::warn("dlna/stream: HTTP %d（%s）", code, url_.c_str());
    return false;
  }

  // ★ body 的**绝对起点**：206 取 Content-Range 里服务器给的实际起点；200 = 0
  //   （服务器忽略了 Range 时必须按 0 算，再由 seek() 丢弃到目标）。
  //   以前这里写死 0，Range 之后整个偏移基准就平移了 —— 表现是解码器把
  //   偏移 300044 处的数据当成 0 偏移解析，读到假的 chunk 长度 0x80000007，
  //   接着 seek 到 2GB 被拒，dr_wav 报"不是合法 WAV"。
  int64_t base = 0;
  const std::string cl = hval(head, "Content-Length");
  total_ = cl.empty() ? -1 : std::atoll(cl.c_str());
  if (code == 206) {
    // ★ 206 的 Content-Length 是"剩余部分"，绝不能当总长用：若把它当总长，
    //   起点 300044 + 剩余 28036 会让 cursor_ >= total_ 立刻成立 → 一字节不读。
    //   所以默认未知，只有从 Content-Range 的 /N 读到确定的数才填。
    total_ = -1;
    base = range_from;
    const std::string cr = hval(head, "Content-Range");   // bytes <start>-<end>/<total>
    const size_t b = cr.find("bytes");
    if (b != std::string::npos) {
      size_t q = b + 5;
      while (q < cr.size() && (cr[q] == ' ' || cr[q] == '\t')) ++q;
      const size_t d = q;
      while (q < cr.size() && cr[q] >= '0' && cr[q] <= '9') ++q;
      if (q > d) {
        const int64_t start = std::atoll(cr.substr(d, q - d).c_str());
        if (start != range_from) {
          xz_log::warn("dlna/stream: 服务器给的起点 %lld 与请求的 %lld 不同，以服务器为准",
                       static_cast<long long>(start),
                       static_cast<long long>(range_from));
        }
        base = start;
      }
      // 206 的 Content-Length 只是"剩余部分"，真正的总长在 /N 里。
      // 不取它的话，seek 一次之后 total_ 就变成"还能读多少"，长度与 eof 判定都会错。
      const size_t slash = cr.rfind('/');
      if (slash != std::string::npos) {
        const std::string tot = dlna_util::trim(cr.substr(slash + 1));
        // /N 是 "*" 表示服务器也不知道总长 → 清成未知，别拿 Content-Length 冒充
        if (!tot.empty() && tot != "*") {
          total_ = std::atoll(tot.c_str());
        } else if (tot == "*") {
          total_ = -1;
        }
      }
    }
  }
  hist_.assign(body_head.begin(), body_head.end());
  hist_base_ = base;
  cursor_ = base;

  const std::string te = dlna_util::to_lower(hval(head, "Transfer-Encoding"));
  chunked_ = (te.find("chunked") != std::string::npos);
  if (chunked_) {
    total_ = -1;
    // body_head是线上原始chunk字节（含size/CRLF），必须作为recv_raw的预读输入
    // 交给fetch统一解块。旧实现把它留在hist_，read()优先原样吐出导致播放间歇损坏。
    pre_.assign(body_head.begin(), body_head.end());
    pre_pos_ = 0;
    hist_.clear();
    chunk_left_ = 0;
    chunk_done_ = false;
  }
  ctype_ = hval(head, "Content-Type");
  const std::string ar = dlna_util::to_lower(hval(head, "Accept-Ranges"));
  if (ar.find("bytes") != std::string::npos) accept_ranges_ = true;

  xz_log::info("dlna/stream: 连接 %s:%d  HTTP %d  type=%s  len=%lld%s%s%s%s",
               host_.c_str(), port_, code,
               ctype_.empty() ? "?" : ctype_.c_str(),
               static_cast<long long>(total_),
               chunked_ ? "  [chunked]" : "",
               accept_ranges_ ? "  [Range]" : "  [无 Range，靠本地回退]",
               base > 0 ? ("  从 " + std::to_string(base) + " 起").c_str() : "",
               hist_.empty() ? "" : ("  预读 " + std::to_string(hist_.size()) + " 字节").c_str());
  return true;
}

// 直接从 socket 读（不碰历史缓冲）
int Stream::recv_raw(uint8_t *buf, size_t n) {
  if (pre_pos_ < pre_.size()) {
    const size_t take = std::min(n, pre_.size() - pre_pos_);
    std::memcpy(buf, pre_.data() + pre_pos_, take);
    pre_pos_ += take;
    return static_cast<int>(take);
  }
  const ssize_t r = ::recv(fd_, buf, n, 0);
  if (r > 0) return static_cast<int>(r);
  if (r == 0) return 0;
  if (errno == EINTR) return -2;             // 可重试
  return -1;
}

// 读一块"网络来的"字节，处理 chunked。返回 >0 / 0=EOF / -1=错误
int Stream::fetch(uint8_t *buf, size_t n) {
  if (chunked_) {
    if (chunk_left_ == 0) {
      if (chunk_done_) return 0;
      char line[64];
      size_t len = 0;
      for (;;) {
        if (len + 1 >= sizeof(line)) return -1;
        uint8_t c = 0;
        int r = recv_raw(&c, 1);
        if (r == -2) continue;
        if (r <= 0) return 0;
        if (c == '\n') break;
        if (c != '\r') line[len++] = static_cast<char>(c);
      }
      line[len] = '\0';
      const long v = std::strtol(line, nullptr, 16);
      if (v <= 0) {
        chunk_done_ = true;
        return 0;
      }
      chunk_left_ = v;
    }
    const size_t take = (static_cast<int64_t>(n) < chunk_left_)
                            ? n
                            : static_cast<size_t>(chunk_left_);
    int r = 0;
    for (;;) {
      r = recv_raw(buf, take);
      if (r != -2) break;
    }
    if (r <= 0) return 0;
    chunk_left_ -= r;
    if (chunk_left_ == 0) {
      uint8_t crlf[2];
      for (int i = 0; i < 2; ++i) {
        const int x = recv_raw(&crlf[i], 1);
        if (x <= 0) break;
      }
    }
    return r;
  }

  for (;;) {
    const int r = recv_raw(buf, n);
    if (r != -2) return r;
  }
}

int Stream::read(uint8_t *buf, size_t n) {
  if (!buf || n == 0) return 0;
  size_t got = 0;

  // ① 历史缓冲里还有"游标之后"的字节（seek 回退过 / 头部预读）
  const int64_t hist_end = hist_base_ + static_cast<int64_t>(hist_.size());
  if (cursor_ >= hist_base_ && cursor_ < hist_end) {
    const size_t off = static_cast<size_t>(cursor_ - hist_base_);
    const size_t avail = hist_.size() - off;
    const size_t take = avail < n ? avail : n;
    std::memcpy(buf, hist_.data() + off, take);
    cursor_ += static_cast<int64_t>(take);
    got = take;
  }
  if (got == n || eof_) return static_cast<int>(got);

  // ② 从网络补满这一次请求。
  //    ★ 必须补满：只吐缓冲那一截会短读，dr_wav 会把"字节数/帧宽"当成帧数
  //    （实测 seek 后 read(512) 只回来 201 帧），dr_mp3 对短读更敏感。
  //    返回"n 或 EOF"才与解码器的期望一致。
  while (got < n) {
    const int r = fetch(buf + got, n - got);
    if (r <= 0) {
      if (r == 0) {
        eof_ = true;
        // fetch 返回 0 = 对端关流或 chunked 结束。若是"读到了 Content-Length 末尾"，
        // 下面的 cursor 判定会把它标成 kTotal；这里先记 kFin。
        if (end_ == End::kNone) end_ = End::kFin;
      } else if (!io_error_) {
        // 超时 / 连接被断：只报一次，之后安静地按失败处理。
        // 不设这个标记的话，解码循环会每帧都打一条（一首歌几万条）。
        io_error_ = true;
        end_ = End::kError;
        xz_log::warn("dlna/stream: 读取失败（超时或连接断开），按流结束处理");
      }
      break;
    }
    // 追加进历史缓冲。游标必须紧贴末尾 —— 不紧贴说明上游逻辑错了（比如
    // peek 之后缓冲被裁到了游标之前）。此时**宁可报错也不要把 hist 清掉
    // 接着读**：socket 的位置在末尾，按清空后的基准继续读会静默错位几千字节，
    // 比直接失败难查得多。
    const int64_t he = hist_base_ + static_cast<int64_t>(hist_.size());
    if (cursor_ != he) {
      xz_log::error("dlna/stream: 读位置与缓冲末尾不一致（cur=%lld end=%lld），中止",
                    static_cast<long long>(cursor_), static_cast<long long>(he));
      return -1;
    }
    hist_.insert(hist_.end(), buf + got, buf + got + r);
    cursor_ += r;
    got += static_cast<size_t>(r);
    if (total_ >= 0 && cursor_ >= total_) {
      eof_ = true;
      end_ = End::kTotal;   // 读满 Content-Length：这才是真正的"到末尾"
      break;
    }
    if (hist_.size() > kHistMax) {
      const size_t drop = hist_.size() - kHistMax;
      hist_.erase(hist_.begin(), hist_.begin() + static_cast<long>(drop));
      hist_base_ += static_cast<int64_t>(drop);
    }
  }
  return static_cast<int>(got);
}

int Stream::peek(uint8_t *buf, size_t n) {
  if (!buf || n == 0) return 0;
  const int64_t save = cursor_;
  const int got = read(buf, n);
  cursor_ = save;                 // 回退：后续 read 会重新吐出这些字节
  return got;
}

// 从当前位置往后读掉 n 字节。不依赖 Range —— 无 Range 的服务器上，
// "跳读"唯一的手段就是把中间的字节收下来扔掉（下载量换功能，值得）。
bool Stream::discard(int64_t n) {
  uint8_t tmp[4096];
  while (n > 0) {
    const size_t want = n < static_cast<int64_t>(sizeof(tmp))
                            ? static_cast<size_t>(n)
                            : sizeof(tmp);
    const int r = read(tmp, want);
    if (r <= 0) return false;   // 流提前结束或出错
    n -= r;
  }
  return true;
}

void Stream::interrupt() {
  if (fd_ >= 0) {
    ::shutdown(fd_, SHUT_RDWR);   // 让阻塞的 recv 立刻返回，不用等 15 秒超时
  }
}

bool Stream::seek(int64_t pos) {
  if (pos < 0) pos = 0;
  if (total_ >= 0 && pos > total_) {
    xz_log::warn("dlna/stream: seek 到 %lld 超出总长 %lld，拒绝",
                 static_cast<long long>(pos), static_cast<long long>(total_));
    return false;
  }
  const int64_t hist_end = hist_base_ + static_cast<int64_t>(hist_.size());

  // ① 命中历史缓冲：直接改游标，不打网络。
  //    这条是实测出来的必需品：dr_wav/dr_mp3 解析头部都会 seek 回前几 KB，
  //    而很多服务器（含 Python http.server）根本不支持 Range。
  if (pos >= hist_base_ && pos <= hist_end) {
    cursor_ = pos;
    if (cursor_ < hist_end) eof_ = false;
    return true;
  }

  // ①.5 pos == 流末尾：**不需要读任何数据**，只挪游标。
  //   为什么必须有（2026-12-14 FLAC 真机踩到）：dr_flac 在 open 时会
  //   `onSeek(0, END)` 只为拿文件大小做 metadata 校验，然后 seek 回 byte 42。
  //   按"前向丢弃"实现的话，44MB FLAC 在 Wi-Fi 上要把整首重读一遍（≈20s），
  //   超过 recv 超时 → onSeek 返回 false → dr_flac 认为头非法 → 整首放不了。
  //   指定位置到 EOF 是确定的，直接置游标即可（后面 seek 回前面会重置 eof_）。
  if (total_ >= 0 && pos == total_) {
    cursor_ = total_;
    eof_ = true;
    return true;
  }

  // ② 服务器不支持 Range：只能靠"读掉"和"重连"两种笨办法，但必须做 ——
  //    否则手机一拖进度条就变成"位置在走、声音不动"。
  if (!accept_ranges_) {
    if (pos > hist_end) {
      // 前向：把中间那截收下来扔掉。★必要条件，不是优化：
      // ID3v2 带封面常有几百 KB、wav 的大 LIST/junk chunk 同理，
      // 跳不过去 dr_wav/dr_mp3 整个 init 就失败（PC 真码实测 300KB 用例）。
      cursor_ = hist_end;   // 缓冲里那截本来就要丢弃，直接跳过
      if (!discard(pos - hist_end)) {
        xz_log::warn("dlna/stream: 前向跳到 %lld 时流提前结束（已到 %lld）",
                     static_cast<long long>(pos), static_cast<long long>(cursor_));
        return false;
      }
      return true;
    }
    // 后向超出缓冲：Connection: close 已经断了，唯一办法是重连从头读再丢弃。
    // 代价是一次重下（无 Range 的服务器本来也给不出别的办法）。
    if (!connect_and_send(0, nullptr)) return false;
    hist_.clear();
    eof_ = false;
    io_error_ = false;
    end_ = End::kNone;
    chunk_left_ = 0;
    chunk_done_ = false;
    if (!read_head(nullptr, 0)) {
      close();
      return false;
    }
    if (!discard(pos)) {
      xz_log::warn("dlna/stream: 重连后丢弃到 %lld 失败（流太短？）",
                   static_cast<long long>(pos));
      return false;
    }
    xz_log::info("dlna/stream: 无 Range，重连并丢弃 %lld 字节后回到目标位置",
                 static_cast<long long>(pos));
    return true;
  }

  // ③ 有 Range：重新发请求（不浪费带宽）
  if (!connect_and_send(pos, nullptr)) return false;
  hist_.clear();
  eof_ = false;
  io_error_ = false;
  end_ = End::kNone;
  chunk_left_ = 0;
  chunk_done_ = false;
  if (!read_head(nullptr, pos)) {
    close();
    return false;
  }
  // 服务器收到 Range 却回 200（忽略 Range）：body 从 0 开始，只能自己丢弃到目标。
  // 这条实测过：不判它的话，偏移基准会整体平移 300044 字节。
  if (cursor_ < pos) {
    const int64_t need = pos - cursor_;
    if (!discard(need)) {
      xz_log::warn("dlna/stream: 服务器忽略 Range，丢弃 %lld 字节时流提前结束",
                   static_cast<long long>(need));
      return false;
    }
    xz_log::info("dlna/stream: 服务器忽略 Range，已丢弃 %lld 字节到目标位置",
                 static_cast<long long>(need));
  } else if (cursor_ > pos) {
    // 服务器给了比请求更靠后的起点：直接按它读会整段错位，宁可失败。
    xz_log::warn("dlna/stream: 服务器起点 %lld 比请求的 %lld 靠后，无法对齐",
                 static_cast<long long>(cursor_), static_cast<long long>(pos));
    return false;
  }
  // total_ 由 read_head 从 Content-Range 的 /N 取回（见 read_head 里的注释），
  // 这里不再用"Content-Length 是剩余部分"去猜。
  xz_log::info("dlna/stream: seek 到 %lld 字节（Range）",
               static_cast<long long>(pos));
  return true;
}

const char *Stream::end_name(End e) {
  switch (e) {
    case End::kTotal: return "读到末尾";
    case End::kFin: return "对端关流";
    case End::kError: return "读出错/超时";
    default: return "未结束";
  }
}

}  // namespace dlna_stream
