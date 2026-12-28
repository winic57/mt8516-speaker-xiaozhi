#include "xz_ws.h"

#include <cctype>
#include <cstdio>
#include <cstring>

namespace xz_ws {
namespace {

const uint8_t kMask[4] = {0x12, 0x34, 0x56, 0x78};
const char *kWsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

uint32_t rol(uint32_t v, int b) { return (v << b) | (v >> (32 - b)); }

void sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  size_t total = ((len + 8) / 64 + 1) * 64;
  std::vector<uint8_t> msg(total, 0);
  std::memcpy(msg.data(), data, len);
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
  static const char *tb =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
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

std::string to_lower(std::string s) {
  for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool random_bytes(uint8_t *b, size_t n) {
  FILE *f = std::fopen("/dev/urandom", "rb");
  if (f == nullptr) return false;
  size_t r = std::fread(b, 1, n, f);
  std::fclose(f);
  return r == n;
}

std::string ws_key() {
  uint8_t rnd[16];
  if (!random_bytes(rnd, sizeof(rnd))) {
    // 退化：固定值只影响握手随机性，不影响功能
    for (size_t i = 0; i < sizeof(rnd); i++) rnd[i] = static_cast<uint8_t>(i * 17 + 3);
  }
  return base64_std(rnd, sizeof(rnd));
}

}  // namespace

Client::~Client() { close(); }

void Client::close() {
  conn_.close();
  pending_.clear();
  pending_opcode_ = -1;
  peer_closed_ = false;
}

bool Client::connect(const char *host, int port, const char *path,
                     const std::vector<std::pair<std::string, std::string>> &headers,
                     bool use_tls, int timeout_ms) {
  close();
  err_.clear();
  if (host == nullptr || path == nullptr || port <= 0) {
    err_ = "参数非法";
    return false;
  }
  if (path[0] != '/') {
    err_ = "path 必须以 / 开头";
    return false;
  }
  if (!conn_.connect(host, port, use_tls, timeout_ms)) {
    err_ = conn_.last_error();
    return false;
  }

  const std::string key = ws_key();
  std::string host_hdr = host;
  const int default_port = use_tls ? 443 : 80;
  if (port != default_port) host_hdr += ":" + std::to_string(port);

  std::string req;
  req.reserve(512);
  req += std::string("GET ") + path + " HTTP/1.1\r\n";
  req += "Host: " + host_hdr + "\r\n";
  req += "Upgrade: websocket\r\n";
  req += "Connection: Upgrade\r\n";
  req += "Sec-WebSocket-Key: " + key + "\r\n";
  req += "Sec-WebSocket-Version: 13\r\n";
  for (const auto &h : headers) {
    if (h.first.empty()) continue;
    req += h.first + ": " + h.second + "\r\n";
  }
  req += "\r\n";

  if (!write_all(req.data(), req.size())) {
    err_ = "发送 Upgrade 失败";
    conn_.close();
    return false;
  }

  std::string head;
  char ch = 0;
  while (head.find("\r\n\r\n") == std::string::npos) {
    if (!read_exact(&ch, 1, timeout_ms)) {
      err_ = "读 WebSocket 响应头失败";
      conn_.close();
      return false;
    }
    head.push_back(ch);
    if (head.size() > 8192) {
      err_ = "WebSocket 响应头过大";
      conn_.close();
      return false;
    }
  }

  if (head.find(" 101 ") == std::string::npos) {
    err_ = "WebSocket 握手被拒（非 101）";
    conn_.close();
    return false;
  }

  // 校验 Sec-WebSocket-Accept = base64(SHA1(key + GUID))
  uint8_t digest[20];
  std::string src = key + kWsGuid;
  sha1(reinterpret_cast<const uint8_t *>(src.data()), src.size(), digest);
  std::string expect = to_lower("sec-websocket-accept: " + base64_std(digest, 20));
  if (to_lower(head).find(expect) == std::string::npos) {
    err_ = "Sec-WebSocket-Accept 不匹配";
    conn_.close();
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
  if (!conn_.connected()) {
    err_ = "未连接";
    return false;
  }
  uint8_t hdr[14];
  size_t hn = 0;
  hdr[hn++] = static_cast<uint8_t>(0x80 | opcode);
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
  std::memcpy(hdr + hn, kMask, 4);
  hn += 4;

  if (!write_all(hdr, hn)) {
    err_ = "发送帧头失败";
    return false;
  }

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
  if (!conn_.connected()) {
    err_ = "未连接";
    return false;
  }
  payload->clear();
  timed_out_ = false;
  peer_closed_ = false;

  while (true) {
    uint8_t h[2];
    size_t got = 0;
    if (!read_exact(h, 2, timeout_ms, &got)) {
      if (got == 0) {
        if (peer_closed_) {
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

    int frame_to = timeout_ms < 1000 ? 1000 : timeout_ms;

    if (len == 126) {
      uint8_t e[2];
      if (!read_exact(e, 2, frame_to)) {
        err_ = "读长度失败";
        return false;
      }
      len = (static_cast<uint64_t>(e[0]) << 8) | e[1];
    } else if (len == 127) {
      uint8_t e[8];
      if (!read_exact(e, 8, frame_to)) {
        err_ = "读长度失败";
        return false;
      }
      len = 0;
      for (int i = 0; i < 8; i++) len = (len << 8) | e[i];
    }
    if (len > 8u * 1024 * 1024) {
      err_ = "帧过大";
      return false;
    }

    uint8_t mask[4] = {0, 0, 0, 0};
    if (masked && !read_exact(mask, 4, frame_to)) {
      err_ = "读掩码失败";
      return false;
    }

    std::vector<uint8_t> body(static_cast<size_t>(len));
    if (len && !read_exact(body.data(), static_cast<size_t>(len), frame_to)) {
      err_ = "读帧数据超时";
      return false;
    }
    if (masked) {
      for (size_t i = 0; i < body.size(); i++) body[i] ^= mask[i % 4];
    }

    if (op == kPing) {
      send_frame(kPong, body.data(), body.size());
      continue;
    }
    if (op == kClose) {
      *opcode = kClose;
      *payload = std::move(body);
      err_ = "对端关闭连接";
      return true;
    }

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
  if (got) *got = 0;
  if (!conn_.connected()) return false;

  uint8_t *p = static_cast<uint8_t *>(buf);
  const size_t want = n;
  while (n) {
    int r = conn_.read(p, n, timeout_ms);
    if (r == 0) {
      peer_closed_ = true;
      if (got) *got = want - n;
      return false;
    }
    if (r < 0) {
      if (got) *got = want - n;
      return false;
    }
    p += r;
    n -= static_cast<size_t>(r);
  }
  if (got) *got = want;
  return true;
}

bool Client::write_all(const void *buf, size_t n) {
  if (!conn_.connected()) return false;
  const uint8_t *p = static_cast<const uint8_t *>(buf);
  while (n) {
    int w = conn_.write(p, n, 10000);
    if (w <= 0) return false;
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

}  // namespace xz_ws
