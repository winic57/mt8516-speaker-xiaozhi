// ss_ws.cpp —— WebSocket 客户端实现（阻塞、无第三方依赖）
#include "ss_ws.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <chrono>

namespace ss_ws {
namespace {

long long steady_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 客户端固定掩码：协议只要求"客户端发的帧带掩码"，掩码值本身不参与安全，
// 对端只是用它还原原始字节。固定值可以省掉每次的随机数调用。
const uint8_t kMask[4] = {0x12, 0x34, 0x56, 0x78};

// ---------------------------------------------------------------------------
// SHA1 + 标准 base64 —— 只为服务端握手的 Sec-WebSocket-Accept（RFC 6455 §4.2.2）。
// noise-c 没有 SHA1（只有 SHA256/SHA512），这里自带一个最小实现（~60 行）。
// ★ 注意这是 RFC 4648 标准 base64（带 '=' 填充），和 Sendspin 用的 base64url 不是一回事。
// ---------------------------------------------------------------------------

uint32_t rol(uint32_t v, int b) { return (v << b) | (v >> (32 - b)); }

void sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  // 消息 + 0x80 + 0 填充 + 8 字节大端比特长度，总长为 64 的倍数
  size_t total = ((len + 8) / 64 + 1) * 64;
  std::vector<uint8_t> msg(total, 0);
  memcpy(msg.data(), data, len);
  msg[len] = 0x80;
  uint64_t bits = static_cast<uint64_t>(len) * 8;
  for (int i = 0; i < 8; i++) {
    msg[total - 1 - i] = static_cast<uint8_t>((bits >> (i * 8)) & 0xFF);
  }

  for (size_t off = 0; off < total; off += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
      w[i] = (static_cast<uint32_t>(msg[off + i * 4]) << 24) |
             (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8) |
             static_cast<uint32_t>(msg[off + i * 4 + 3]);
    }
    for (int i = 16; i < 80; i++) {
      w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
      uint32_t f, k;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDC;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6;
      }
      uint32_t t = rol(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol(b, 30);
      b = a;
      a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  for (int i = 0; i < 5; i++) {
    out[i * 4] = static_cast<uint8_t>(h[i] >> 24);
    out[i * 4 + 1] = static_cast<uint8_t>(h[i] >> 16);
    out[i * 4 + 2] = static_cast<uint8_t>(h[i] >> 8);
    out[i * 4 + 3] = static_cast<uint8_t>(h[i]);
  }
}

std::string base64_std(const uint8_t *d, size_t n) {
  static const char *tb = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((n + 2) / 3 * 4);
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = static_cast<uint32_t>(d[i]) << 16;
    if (i + 1 < n) v |= static_cast<uint32_t>(d[i + 1]) << 8;
    if (i + 2 < n) v |= d[i + 2];
    out.push_back(tb[(v >> 18) & 0x3F]);
    out.push_back(tb[(v >> 12) & 0x3F]);
    out.push_back(i + 1 < n ? tb[(v >> 6) & 0x3F] : '=');
    out.push_back(i + 2 < n ? tb[v & 0x3F] : '=');
  }
  return out;
}

// RFC 6455 固定 GUID：accept = base64(SHA1(key || GUID))
const char *kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

}  // namespace

Client::~Client() { close(); }

void Client::close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  pending_.clear();
  pending_opcode_ = -1;
  peer_closed_ = false;  // 别让上一条连接的 FIN 影响下一次 adopt
}

bool Client::connect(const char *host, int port, const char *path, int timeout_ms) {
  close();
  fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd_ < 0) {
    err_ = "创建 socket 失败";
    return false;
  }
  int one = 1;
  setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(static_cast<uint16_t>(port));
  if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
    err_ = "IP 地址非法";
    close();
    return false;
  }

  timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
  setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  if (::connect(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    err_ = "TCP 连接失败";
    close();
    return false;
  }

  // HTTP Upgrade
  char req[512];
  int n = snprintf(req, sizeof(req),
                   "GET %s HTTP/1.1\r\n"
                   "Host: %s:%d\r\n"
                   "Upgrade: websocket\r\n"
                   "Connection: Upgrade\r\n"
                   "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                   "Sec-WebSocket-Version: 13\r\n\r\n",
                   path, host, port);
  if (!write_all(req, static_cast<size_t>(n))) {
    err_ = "发送 Upgrade 失败";
    close();
    return false;
  }

  // 读响应头（逐字节，避免把后续帧数据吞掉）
  std::string head;
  char ch = 0;
  while (head.find("\r\n\r\n") == std::string::npos) {
    if (!read_exact(&ch, 1, timeout_ms)) {
      err_ = "读 WebSocket 响应头超时";
      close();
      return false;
    }
    head.push_back(ch);
    if (head.size() > 8192) {
      err_ = "WebSocket 响应头异常";
      close();
      return false;
    }
  }
  if (head.find(" 101 ") == std::string::npos) {
    err_ = "WebSocket 握手被拒（非 101）";
    close();
    return false;
  }
  return true;
}

bool Client::adopt(int fd) {
  close();
  if (fd < 0) {
    err_ = "fd 无效";
    return false;
  }
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  // 写超时：与 connect() 路径一致。对端长时间不读时不要让 write_all 永久阻塞
  // （accepted socket 不继承 send timeout，必须显式设）。
  timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  fd_ = fd;
  return true;
}

bool Client::accept_handshake(const char *expect_path, int timeout_ms) {
  if (fd_ < 0) {
    err_ = "未连接";
    return false;
  }
  // 逐字节读请求头，直到空行（避免把后续 WS 帧吞掉）
  std::string head;
  char ch = 0;
  while (head.find("\r\n\r\n") == std::string::npos) {
    if (!read_exact(&ch, 1, timeout_ms)) {
      err_ = "读升级请求超时";
      close();
      return false;
    }
    head.push_back(ch);
    if (head.size() > 8192) {
      err_ = "升级请求头异常";
      close();
      return false;
    }
  }

  // 第一行必须是 "GET <path> HTTP/1.1"。MA 反连时实测发的是 GET /sendspin。
  size_t eol = head.find("\r\n");
  std::string reqline = head.substr(0, eol == std::string::npos ? head.size() : eol);
  if (reqline.compare(0, 4, "GET ") != 0) {
    err_ = "升级请求不是 GET";
    close();
    return false;
  }
  std::string path = reqline.substr(4, reqline.find(' ', 4) - 4);
  if (path != expect_path) {
    err_ = "升级路径不匹配";
    close();
    return false;
  }

  // 提取 Sec-WebSocket-Key（RFC 6455 要求响应里回派生值，否则对端会断开）
  std::string key;
  size_t pos = 0;
  while ((pos = head.find("\r\n", pos)) != std::string::npos) {
    pos += 2;
    size_t colon = head.find(':', pos);
    if (colon == std::string::npos || colon > pos + 64) continue;
    std::string name = head.substr(pos, colon - pos);
    for (auto &c : name) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (name == "sec-websocket-key") {
      size_t vs = colon + 1;
      while (vs < head.size() && head[vs] == ' ') vs++;
      key = head.substr(vs, head.find("\r\n", vs) - vs);
      break;
    }
  }
  if (key.empty()) {
    err_ = "升级请求缺 Sec-WebSocket-Key";
    close();
    return false;
  }

  std::string accept_in = key + kWsGuid;
  uint8_t digest[20];
  sha1(reinterpret_cast<const uint8_t *>(accept_in.data()), accept_in.size(), digest);
  std::string resp =
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Accept: " + base64_std(digest, 20) + "\r\n\r\n";
  if (!write_all(resp.data(), resp.size())) {
    err_ = "回 101 失败";
    close();
    return false;
  }
  return true;
}

bool Client::send_text(const std::string &s) {
  return send_frame(kText, s.data(), s.size());
}

bool Client::send_binary(const uint8_t *data, size_t len) {
  return send_frame(kBinary, data, len);
}

bool Client::send_frame(int opcode, const void *data, size_t len) {
  if (fd_ < 0) {
    err_ = "未连接";
    return false;
  }
  uint8_t hdr[14];
  size_t hn = 0;
  hdr[hn++] = static_cast<uint8_t>(0x80 | opcode);  // FIN=1
  if (len < 126) {
    hdr[hn++] = static_cast<uint8_t>(0x80 | len);
  } else if (len < 65536) {
    hdr[hn++] = 0x80 | 126;
    hdr[hn++] = static_cast<uint8_t>((len >> 8) & 0xFF);
    hdr[hn++] = static_cast<uint8_t>(len & 0xFF);
  } else {
    hdr[hn++] = 0x80 | 127;
    for (int i = 7; i >= 0; i--) {
      hdr[hn++] = static_cast<uint8_t>((static_cast<uint64_t>(len) >> (i * 8)) & 0xFF);
    }
  }
  memcpy(hdr + hn, kMask, 4);
  hn += 4;

  if (!write_all(hdr, hn)) {
    err_ = "发送帧头失败";
    return false;
  }
  // 分块加掩码发送，避免为大数据再复制一份
  const uint8_t *p = static_cast<const uint8_t *>(data);
  uint8_t chunk[2048];
  size_t off = 0;
  while (off < len) {
    size_t n = len - off;
    if (n > sizeof(chunk)) n = sizeof(chunk);
    for (size_t i = 0; i < n; i++) chunk[i] = p[off + i] ^ kMask[(off + i) % 4];
    if (!write_all(chunk, n)) {
      err_ = "发送帧数据失败";
      return false;
    }
    off += n;
  }
  return true;
}

bool Client::recv(int *opcode, std::vector<uint8_t> *payload, int timeout_ms) {
  if (fd_ < 0) {
    err_ = "未连接";
    return false;
  }
  payload->clear();
  timed_out_ = false;
  peer_closed_ = false;
  // 空闲等待只给调用方timeout_ms；一旦开始收到一帧，该帧所有扩展长度/掩码/负载
  // 共用同一个frame_deadline，对端每来一个字节不能重新获得超时窗口。
  const long long header_deadline = steady_ms() + (timeout_ms < 0 ? 0 : timeout_ms);

  while (true) {
    uint8_t h[2];
    size_t got = 0;
    if (!read_exact_deadline(h, 2, header_deadline, &got)) {
      // 一个字节都没读到 = 干净的空闲（帧边界），连接还能用；
      // 读到半个帧头 = 流不同步，只能重连。
      if (got == 0) {
        if (peer_closed_) {
          // 对端关闭：报"断连"而不是"空闲"，上层据此关 socket 并回到 accept
          err_ = "对端关闭连接";
        } else {
          timed_out_ = true;
          err_ = "空闲（无数据）";
        }
      } else {
        err_ = "读帧头失败（流不同步）";
      }
      return false;
    }
    int op = h[0] & 0x0F;
    bool fin = (h[0] & 0x80) != 0;
    bool masked = (h[1] & 0x80) != 0;
    uint64_t len = h[1] & 0x7F;

    // ★ 帧头已读到 = 这帧已经在到达，后续部分必须给够时间。
    //   等时钟应答时用的是 5ms 短超时，若整帧用 5ms，会把一帧音频读到一半就超时，
    //   上层当成"读帧数据超时"→ 直接断开重连（002 实测：播放中反复掉线重连，
    //   开播/初始化刷屏，永远对不齐）。帧内一律用 >=1s。
    int frame_to = timeout_ms < 1000 ? 1000 : timeout_ms;
    const long long frame_deadline = steady_ms() + frame_to;

    if (len == 126) {
      uint8_t e[2];
      if (!read_exact_deadline(e, 2, frame_deadline, nullptr)) {
        err_ = "读长度失败";
        return false;
      }
      len = (static_cast<uint64_t>(e[0]) << 8) | e[1];
    } else if (len == 127) {
      uint8_t e[8];
      if (!read_exact_deadline(e, 8, frame_deadline, nullptr)) {
        err_ = "读长度失败";
        return false;
      }
      len = 0;
      for (int i = 0; i < 8; i++) len = (len << 8) | e[i];
    }
    if (len > 8u * 1024 * 1024) {  // 8MB 上限，防异常长度把内存吃光
      err_ = "帧过大";
      return false;
    }
    uint8_t mask[4] = {0, 0, 0, 0};
    if (masked && !read_exact_deadline(mask, 4, frame_deadline, nullptr)) {
      err_ = "读掩码失败";
      return false;
    }

    std::vector<uint8_t> body(static_cast<size_t>(len));
    if (len && !read_exact_deadline(body.data(), static_cast<size_t>(len), frame_deadline, nullptr)) {
      err_ = "读帧数据超时";
      return false;
    }
    if (masked) {
      for (size_t i = 0; i < body.size(); i++) body[i] ^= mask[i % 4];
    }

    if (op == kPing) {
      send_frame(kPong, body.data(), body.size());
      continue;  // 继续等下一条业务消息
    }
    if (op == kClose) {
      *opcode = kClose;
      *payload = std::move(body);
      err_ = "对端关闭连接";
      return true;  // 让调用方看到 CLOSE 并自己决定
    }

    // 分片重组：opcode 0 表示延续上一帧
    if (op == kContinuation) {
      if (pending_opcode_ < 0) {
        err_ = "收到孤立的分片";
        return false;
      }
      pending_.insert(pending_.end(), body.begin(), body.end());
      if (!fin) continue;
      *opcode = pending_opcode_;
      *payload = std::move(pending_);
      pending_.clear();
      pending_opcode_ = -1;
      return true;
    }

    if (!fin) {
      pending_opcode_ = op;
      pending_ = std::move(body);
      continue;
    }

    *opcode = op;
    *payload = std::move(body);
    return true;
  }
}

bool Client::read_exact(void *buf, size_t n, int timeout_ms, size_t *got) {
  return read_exact_deadline(buf, n, steady_ms() + (timeout_ms < 0 ? 0 : timeout_ms), got);
}

bool Client::read_exact_deadline(void *buf, size_t n, long long deadline_ms, size_t *got) {
  if (got) *got = 0;
  if (fd_ < 0) return false;

  uint8_t *p = static_cast<uint8_t *>(buf);
  size_t want = n;
  while (n) {
    const long long remain = deadline_ms - steady_ms();
    if (remain <= 0) {
      errno = EAGAIN;
      if (got) *got = want - n;
      return false;
    }
    const long long use_ms = remain > 60000 ? 60000 : remain;
    timeval tv{static_cast<time_t>(use_ms / 1000), static_cast<suseconds_t>((use_ms % 1000) * 1000)};
    (void)setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ssize_t r = ::recv(fd_, p, n, 0);
    if (r == 0) {
      // ★ 对端正常关闭（FIN）。只有这种情况 recv 才返回 0；超时是 -1/EAGAIN。
      //   两者必须分清，否则上层会把"连接已死"当成"暂时没数据"一直等下去。
      peer_closed_ = true;
      if (got) *got = want - n;
      return false;
    }
    if (r < 0) {
      if (errno == EINTR) continue;
      if (got) *got = want - n;   // 已读到多少，供上层判断"是否在帧边界超时"
      if (errno != EAGAIN && errno != EWOULDBLOCK) {
        // RST/ETIMEDOUT/EIO等硬错误必须与暂时无数据区分；否则上层会永久当空闲。
        peer_closed_ = true;
        err_ = "recv硬错误（连接失效）";
      }
      return false;
    }
    p += r;
    n -= static_cast<size_t>(r);
  }
  if (got) *got = want;
  return true;
}

bool Client::write_all(const void *buf, size_t n) {
  if (fd_ < 0) return false;
  const uint8_t *p = static_cast<const uint8_t *>(buf);
  while (n) {
    ssize_t w = ::send(fd_, p, n, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) {
      peer_closed_ = true;
      err_ = w < 0 ? "send硬错误（连接失效）" : "send返回0";
      return false;
    }
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

}  // namespace ss_ws
