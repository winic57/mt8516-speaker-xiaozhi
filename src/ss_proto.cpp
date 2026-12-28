// ss_proto.cpp —— Sendspin 协议状态机实现
#include "ss_proto.h"
#include "xz_log.h"

#include <cstdio>
#include <cstring>

#include "ss_json.h"

namespace ss_proto {
namespace {

// base64url（无 padding）——Sendspin 全用它，协议里没有标准 base64
const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string b64u_enc(const uint8_t *d, size_t n) {
  std::string out;
  out.reserve((n + 2) / 3 * 4);
  for (size_t i = 0; i < n; i += 3) {
    uint32_t v = static_cast<uint32_t>(d[i]) << 16;
    if (i + 1 < n) v |= static_cast<uint32_t>(d[i + 1]) << 8;
    if (i + 2 < n) v |= d[i + 2];
    out.push_back(kB64[(v >> 18) & 0x3F]);
    out.push_back(kB64[(v >> 12) & 0x3F]);
    if (i + 1 < n) out.push_back(kB64[(v >> 6) & 0x3F]);
    if (i + 2 < n) out.push_back(kB64[v & 0x3F]);
  }
  return out;
}

std::vector<uint8_t> b64u_dec(const std::string &s) {
  std::vector<uint8_t> out;
  uint32_t v = 0;
  int bits = 0;
  for (char ch : s) {
    int idx;
    if (ch >= 'A' && ch <= 'Z') idx = ch - 'A';
    else if (ch >= 'a' && ch <= 'z') idx = ch - 'a' + 26;
    else if (ch >= '0' && ch <= '9') idx = ch - '0' + 52;
    else if (ch == '-') idx = 62;
    else if (ch == '_') idx = 63;
    else continue;  // 忽略 '=' 与空白
    v = (v << 6) | static_cast<uint32_t>(idx);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<uint8_t>((v >> bits) & 0xFF));
    }
  }
  return out;
}

}  // namespace

// psk_id = base64url( SHA256("sendspin-psk-id-v1" || psk) )
// 算法对齐 aiosendspin/noise/keys.py 的 psk_id_for()。listen 模式下用它把
// MA 在 msg1 里点的 psk_id 匹配回本地 PSK 候选。
static std::string psk_id_of(const uint8_t key[ss_noise::kKeyLen]) {
  static const char kLabel[] = "sendspin-psk-id-v1";
  std::vector<uint8_t> m(kLabel, kLabel + sizeof(kLabel) - 1);
  m.insert(m.end(), key, key + ss_noise::kKeyLen);
  uint8_t d[32];
  if (!ss_noise::sha256(m.data(), m.size(), d)) return "";
  return b64u_enc(d, 32);
}

Session::~Session() { close(); }

void Session::close() {
  tx_.reset();
  rx_.reset();
  ws_.close();
  ready_ = false;
  used_psk_label_.clear();
}

bool Session::connect(const Config &cfg) {
  close();
  err_ = "";

  // ---- 1) WebSocket ----
  ws_.close();  // close() 里重建 Cipher 后 ws_ 已关，这里保险
  if (!ws_.connect(cfg.host, cfg.port, cfg.path.c_str(), 5000)) {
    err_ = ws_.last_error();
    return false;
  }
  xz_log::info("[ss] 已连接 %s:%d%s", cfg.host, cfg.port, cfg.path.c_str());

  if (!handshake(cfg)) return false;
  ready_ = true;
  return true;
}

bool Session::connect_accepted(int fd, const Config &cfg) {
  close();
  err_ = "";
  ws_.close();
  if (!ws_.adopt(fd)) {
    err_ = ws_.last_error();
    return false;
  }
  if (!ws_.accept_handshake(cfg.path.c_str(), 5000)) {
    err_ = ws_.last_error();
    return false;
  }
  xz_log::info("[ss] WS 服务端握手完成（已接受 MA 反连）");
  if (!handshake(cfg)) return false;
  ready_ = true;
  return true;
}

bool Session::handshake(const Config &cfg) {
  // ---- 2) client/init（明文 text 帧）----
  uint8_t pub[ss_noise::kKeyLen];
  if (!ss_noise::public_from_private(cfg.client_priv, pub)) {
    err_ = "推导公钥失败";
    return false;
  }
  client_id_ = b64u_enc(pub, ss_noise::kKeyLen);

  std::string client_init =
      "{\"payload\":{\"client_id\":" + ss_json::quote(client_id_) +
      ",\"version\":1,\"suite\":\"25519_ChaChaPoly_SHA256\"},\"type\":\"client/init\"}";
  if (!ws_.send_text(client_init)) {
    err_ = "发 client/init 失败";
    return false;
  }

  // ---- 3) server/init（明文）----
  int op = 0;
  std::vector<uint8_t> pl;
  if (!ws_.recv(&op, &pl, 8000) || op != ss_ws::kText) {
    err_ = "收 server/init 失败";
    return false;
  }
  std::string server_init(reinterpret_cast<char *>(pl.data()), pl.size());
  ss_json::ValuePtr doc;
  if (!ss_json::parse(server_init, &doc)) {
    err_ = "server/init 不是合法 JSON";
    return false;
  }
  auto payload = doc->get("payload");
  auto sid = payload ? payload->get("server_id") : nullptr;
  if (!sid || !sid->is_string()) {
    err_ = "server/init 缺 server_id";
    return false;
  }
  server_.server_id = sid->str;
  auto server_pub = b64u_dec(server_.server_id);
  if (server_pub.size() != ss_noise::kKeyLen) {
    err_ = "server_id 长度非法";
    return false;
  }

  // ---- 4) noise msg1（明文）----
  if (!ws_.recv(&op, &pl, 8000) || op != ss_ws::kText) {
    err_ = "收 noise msg1 失败";
    return false;
  }
  std::string msg1_json(reinterpret_cast<char *>(pl.data()), pl.size());
  if (!ss_json::parse(msg1_json, &doc)) {
    err_ = "msg1 不是合法 JSON";
    return false;
  }
  payload = doc->get("payload");
  auto data = payload ? payload->get("data") : nullptr;
  if (!data || !data->is_string()) {
    err_ = "msg1 缺 data";
    return false;
  }
  auto msg1 = b64u_dec(data->str);

  // ---- 4b) PSK 选择策略（两路）----
  // connect 模式：PSK 是上层轮换试出来的（cfg.psk），init 直接带上，一步完成。
  // listen 模式（psk_entries 非空）：★ psk_id 在 **msg1 解密后的内层 payload** 里
  //   （KKpsk2 的 psk 只混入 msg2，msg1 解密不需要 PSK），所以顺序必须是：
  //   init(占位) → 解密 msg1 → 按内层 psk_id 匹配本地候选 → set_psk → write_msg2。
  //   （第一次实跑时误以为 psk_id 在 msg1 外层 JSON 里，设备报"msg1 缺 psk_id"——
  //    就是这里，2026-10-31 007 实测修正。）
  const bool match_by_id = !cfg.psk_entries.empty();
  uint8_t zero_psk[ss_noise::kKeyLen] = {0};
  const uint8_t *init_psk = match_by_id ? zero_psk : cfg.psk;

  // ---- 5) 握手：prologue = 我发的 client/init 原文 || 收到的 server/init 原文 ----
  std::string prologue = client_init + server_init;
  if (!hs_.init(cfg.client_priv, server_pub.data(), init_psk,
                reinterpret_cast<const uint8_t *>(prologue.data()), prologue.size())) {
    err_ = hs_.last_error();
    return false;
  }
  std::vector<uint8_t> msg2, msg1_plain;
  if (match_by_id) {
    if (!hs_.read_msg1(msg1.data(), msg1.size(), &msg1_plain)) {
      err_ = hs_.last_error();
      return false;
    }
    // 内层 payload：{"psk_id":"...","psk_category":...}（握手期直接是 JSON 文本）
    std::string inner(reinterpret_cast<char *>(msg1_plain.data()), msg1_plain.size());
    if (!inner.empty() && inner[0] == 0) inner.erase(0, 1);  // 兼容 transport 0 前缀
    ss_json::ValuePtr idoc;
    const uint8_t *use_psk = nullptr;
    const char *used_label = "";
    if (ss_json::parse(inner, &idoc)) {
      auto pid = idoc->get("psk_id");
      if (pid && pid->is_string()) {
        xz_log::info("[ss] msg1 内层 psk_id=%s", pid->str.c_str());
        for (const auto &e : cfg.psk_entries) {
          if (psk_id_of(e.key) == pid->str) {
            use_psk = e.key;
            used_label = e.label;
            break;
          }
        }
        if (!use_psk) {
          xz_log::info("[ss] psk_id 不匹配本地任何 PSK（MA 不认识我们？）");
          err_ = "msg1 的 psk_id 无法匹配";
          return false;
        }
      }
    }
    if (!use_psk) {
      err_ = "msg1 内层缺 psk_id";
      return false;
    }
    used_psk_label_ = used_label;
    if (!hs_.set_psk(use_psk) || !hs_.write_msg2(&msg2)) {
      err_ = hs_.last_error();
      return false;
    }
  } else {
    used_psk_label_.clear();
    if (!hs_.read_msg1_write_msg2(msg1.data(), msg1.size(), &msg2, &msg1_plain)) {
      err_ = hs_.last_error();
      return false;
    }
  }
  std::string msg2_json =
      "{\"payload\":{\"data\":" + ss_json::quote(b64u_enc(msg2.data(), msg2.size())) +
      "},\"type\":\"noise/handshake\"}";
  if (!ws_.send_text(msg2_json)) {
    err_ = "发 msg2 失败";
    return false;
  }

  ss_noise::Keys keys{};
  if (!hs_.split(&keys)) {
    err_ = "split 失败";
    return false;
  }
  if (!tx_.init(keys.send) || !rx_.init(keys.recv)) {
    err_ = "初始化 transport 失败";
    return false;
  }
  // msg1 的内层 payload 里带 psk_id / psk_category，调试时有用
  if (!msg1_plain.empty()) {
    xz_log::info("[ss] 握手完成（psk_category 见下）: %.*s",
           static_cast<int>(msg1_plain.size() > 160 ? 160 : msg1_plain.size()),
           reinterpret_cast<char *>(msg1_plain.data()));
  }

  // ---- 6) server/hello（加密）----
  std::string hello;
  if (!recv_encrypted(&hello, 8000)) {
    err_ = "收 server/hello 失败";
    return false;
  }
  if (!ss_json::parse(hello, &doc)) {
    err_ = "server/hello 不是合法 JSON";
    return false;
  }
  payload = doc->get("payload");
  if (payload) {
    if (auto n = payload->get("name"); n && n->is_string()) server_.name = n->str;
    if (auto langs = payload->get("languages"); langs && langs->is_array()) {
      for (size_t i = 0; i < langs->arr.size(); i++) {
        if (langs->arr[i] && langs->arr[i]->is_string()) {
          server_.languages.push_back(langs->arr[i]->str);
        }
      }
    }
    if (auto src = payload->get("source@v1_support"); src) {
      if (auto codecs = src->get("supported_codecs"); codecs && codecs->is_array()) {
        for (auto &c : codecs->arr) {
          if (!c || !c->is_string()) continue;
          if (c->str == "pcm") server_.pcm = true;
          else if (c->str == "flac") server_.flac = true;
          else if (c->str == "opus") server_.opus = true;
        }
      }
    }
  }
  xz_log::info("[ss] server: %s (%s) codecs=pcm:%d flac:%d opus:%d", server_.name.c_str(),
         server_.server_id.c_str(), server_.pcm, server_.flac, server_.opus);
  if (!server_.pcm) {
    err_ = "server 不支持 PCM（一期只实现了 PCM）";
    return false;
  }

  // ---- 7) client/hello（加密）----
  // ★ supported_pair_methods 必须声明：新版规范里 pairing_psk 是**每个符合规范的
  //   客户端都要提供**的配对方式（aiosendspin models/core.py: "offered by every
  //   conformant client"）。不声明的话 MA 认为这台设备不支持任何配对方式，
  //   播放器设置页里就不会出现"粘贴配对码"的入口 —— 2026-11-01 用户找不到入口
  //   就是这个原因（UI 只能给"未配对放行/信任"选项）。
  //   locations 取值来自 SECRET_LOCATIONS = {device, leaflet, operator}：
  //   我们的配对码由设备自己生成（HA 实体 sensor.*_sendspin_pairing_token）→ device。
  char buf[768];
  snprintf(buf, sizeof(buf),
           "{\"type\":\"client/hello\",\"payload\":{"
           "\"name\":%s,"
           "\"supported_roles\":[\"player@v1\"],"
           "\"device_info\":{\"product_name\":%s,\"manufacturer\":%s,\"software_version\":%s},"
           "\"player@v1_support\":{"
           "\"supported_formats\":[{\"codec\":\"pcm\",\"channels\":%d,\"sample_rate\":%d,"
           "\"bit_depth\":%d}],"
           "\"buffer_capacity\":%d},"
           "\"supported_pair_methods\":{\"pairing_psk\":{\"locations\":[\"device\"]}},"
           "\"unpaired_access\":{\"enabled\":true}}}",
           ss_json::quote(cfg.client_name).c_str(),
           ss_json::quote(cfg.product_name).c_str(),
           ss_json::quote(cfg.manufacturer).c_str(),
           ss_json::quote(cfg.software_version).c_str(),
           cfg.channels, cfg.sample_rate, cfg.bit_depth, cfg.buffer_capacity);
  if (!send_json(buf)) {
    err_ = "发 client/hello 失败";
    return false;
  }
  xz_log::info("[ss] 已发 client/hello（%d 声道 %d Hz %d bit）", cfg.channels, cfg.sample_rate,
         cfg.bit_depth);

  // ---- 8) server/activate（加密）----
  std::string act;
  if (!recv_encrypted(&act, 8000)) {
    err_ = "收 server/activate 失败";
    return false;
  }
  if (!ss_json::parse(act, &doc)) {
    err_ = "server/activate 不是合法 JSON";
    return false;
  }
  payload = doc->get("payload");
  if (payload) {
    if (auto roles = payload->get("active_roles"); roles && roles->is_array()) {
      active_roles_.clear();
      for (auto &r : roles->arr) {
        if (r && r->is_string()) active_roles_.push_back(r->str);
      }
    }
    if (auto acts = payload->get("activities"); acts && acts->is_array()) {
      activities_.clear();
      std::string actlog = "[ss] activities:";
      for (auto &a : acts->arr) {
        if (a && a->is_string()) {
          activities_.push_back(a->str);
          actlog += " ";
          actlog += a->str;
        }
      }
      xz_log::info("%s", actlog.c_str());
    }
  }
  {
    std::string alog = "[ss] activate: active_roles=" +
                       std::to_string(active_roles_.size()) + " 个";
    for (auto &r : active_roles_) alog += " " + r;
    xz_log::info("%s", alog.c_str());
  }
  return true;
}

bool Session::send_json(const std::string &json) {
  // 加密帧：明文 = [type=0][JSON]，加密后整体作为 binary 帧
  std::vector<uint8_t> buf(1 + json.size() + ss_noise::kTagLen);
  buf[0] = 0;
  memcpy(buf.data() + 1, json.data(), json.size());
  size_t n = 1 + json.size();
  if (!tx_.encrypt(buf.data(), &n, buf.size())) {
    err_ = tx_.last_error();
    return false;
  }
  if (!ws_.send_binary(buf.data(), n)) {
    err_ = ws_.last_error();
    return false;
  }
  return true;
}

bool Session::recv_raw(std::vector<uint8_t> *plain, int timeout_ms) {
  int op = 0;
  std::vector<uint8_t> pl;
  if (!ws_.recv(&op, &pl, timeout_ms)) {
    err_ = ws_.last_error();
    return false;
  }
  if (op == ss_ws::kClose) {
    err_ = "server 关闭连接";
    return false;
  }
  if (op != ss_ws::kBinary) {
    err_ = "期望 binary 帧";
    return false;
  }
  size_t n = pl.size();
  if (!rx_.decrypt(pl.data(), &n)) {
    err_ = rx_.last_error();
    return false;
  }
  if (n < 1) {
    err_ = "解密后为空";
    return false;
  }
  plain->assign(pl.begin(), pl.begin() + static_cast<long>(n));
  return true;
}

bool Session::recv_encrypted(std::string *json, int timeout_ms) {
  std::vector<uint8_t> pl;
  if (!recv_raw(&pl, timeout_ms)) return false;
  size_t n = pl.size();
  if (pl[0] != 0) {
    // 非 JSON 的消息（player 通道等），3c 再处理
    err_ = "非 JSON 类型帧";
    return false;
  }
  json->assign(reinterpret_cast<char *>(pl.data() + 1), n - 1);
  return true;
}

bool Session::poll_json(std::string *json_out, int timeout_ms) {
  return recv_encrypted(json_out, timeout_ms);
}

}  // namespace ss_proto
