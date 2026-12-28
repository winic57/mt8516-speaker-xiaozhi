// api_server.cpp —— ESPHome API 服务端实现（P1）
#include "api_server.h"

#include "ble_gatt.h"
#include "ble_proxy.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cerrno>
#include <cstring>

namespace api {

namespace {

// 与官方一致的版本号。
// ★ 必须是 1.10+：HA 的 voice_assistant_feature_flags_compat() 在 api<1.10 时会读
//   legacy_voice_assistant_version 这个废弃字段；我们只填了新字段(17)，
//   结果 HA 认为"这不是语音助手设备"，连 assist_satellite 实体都不建（实测踩过）。
//   1.10~1.14 之间：HA 读 DeviceInfoResponse.voice_assistant_feature_flags（正是我们填的）。
// ★ 必须 >= 1.13：1.13 起 HA 才在 SwitchCommandRequest 里带 key（多实体路由）。
//   报 1.10 时 HA 走兼容分支，命令里的 key 一律是 0 —— 只有一个 switch 时靠
//   "key==0 落到唯一实体"能蒙对，一加第二个实体就全乱（2026-10-22 实测踩到）。
constexpr uint32_t kApiMajor = 1;
constexpr uint32_t kApiMinor = 13;

constexpr size_t kMaxPayload = 8192;  // 官方 MAX_MESSAGE_SIZE 量级，足够装 1KB 音频块

int set_nonblock(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  return fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

long long steady_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace

bool ApiServer::start(uint16_t port, const DeviceIdentity &id) {
  id_ = id;
  port_ = port;
  last_rx_ms_.store(0);

  listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) {
    perror("socket");
    return false;
  }
  int one = 1;
  setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);
  if (bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    perror("bind");
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }
  if (listen(listen_fd_, 4) < 0) {
    perror("listen");
    close(listen_fd_);
    listen_fd_ = -1;
    return false;
  }
  set_nonblock(listen_fd_);
  printf("[api] listening on 0.0.0.0:%u (name=%s)\n", port, id_.name.c_str());
  return true;
}

void ApiServer::stop() {
  for (size_t i = conns_.size(); i-- > 0;) {
    if (conns_[i].fd >= 0) close(conns_[i].fd);
  }
  conns_.clear();
  va_active_ = false;
  conversation_id_.clear();
  // 服务器停止会关闭所有连接：订阅归属必须一并撤销，不能留下指向已关闭fd的集合。
  ble_sub_fds_.clear();
  if (ble_proxy::subscribed()) ble_proxy::set_subscribed(false);
  if (listen_fd_ >= 0) close(listen_fd_);
  listen_fd_ = -1;
}

long long ApiServer::last_rx_age_ms() const {
  const long long t = last_rx_ms_.load();
  if (t <= 0) return -1;
  return std::max(0ll, steady_ms() - t);
}

void ApiServer::close_client(size_t idx, const char *why) {
  if (idx >= conns_.size()) return;
  printf("[api] close client #%zu: %s\n", idx, why);
  int fd = conns_[idx].fd;
  if (conns_[idx].va_sub) {
    // 语音所有者断开即释放租约；旧回执/迟到音频不得再进入新连接。
    va_active_ = false;
    conversation_id_.clear();
    printf("[api] VA owner disconnected; voice lease released\n");
  }
  if (fd >= 0) close(fd);
  // 订阅蓝牙广播的连接断了：只从集合里删掉它；全空才停扫描
  // （多个订阅者时，一个走掉不能影响另一个 —— 2026-11-08 改成集合）
  if (fd >= 0) {
    auto it = std::find(ble_sub_fds_.begin(), ble_sub_fds_.end(), fd);
    if (it != ble_sub_fds_.end()) {
      ble_sub_fds_.erase(it);
      printf("[ble] 订阅连接断开，剩余 %zu 个\n", ble_sub_fds_.size());
      if (ble_sub_fds_.empty()) ble_proxy::set_subscribed(false);
    }
  }
  conns_.erase(conns_.begin() + static_cast<long>(idx));
}

bool ApiServer::handshaken() const {
  for (const auto &c : conns_) {
    if (c.handshake) return true;
  }
  return false;
}

bool ApiServer::va_subscribed() const {
  for (const auto &c : conns_) {
    if (c.va_sub) return true;
  }
  return false;
}

uint32_t ApiServer::va_subscribe_flags() const {
  for (const auto &c : conns_) {
    if (c.va_sub) return c.va_flags;
  }
  return 0;
}

// 允许多条连接：HA 重连/重载时会短暂开两条，只允许一条会让实体变 unavailable
void ApiServer::accept_new() {
  sockaddr_in peer{};
  socklen_t plen = sizeof(peer);
  int fd = accept(listen_fd_, reinterpret_cast<sockaddr *>(&peer), &plen);
  if (fd < 0) return;
  if (conns_.size() >= 4) close_client(0, "too many clients");
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  set_nonblock(fd);
  Conn c;
  c.fd = fd;
  c.rx.reserve(16384);
  conns_.push_back(std::move(c));
  printf("[api] client connected: %s (total=%zu)\n", inet_ntoa(peer.sin_addr), conns_.size());
}

void ApiServer::loop_once(int timeout_ms) {
  if (listen_fd_ < 0) return;

  std::vector<pollfd> fds;
  fds.reserve(conns_.size() + 1);
  pollfd p0{listen_fd_, POLLIN, 0};
  fds.push_back(p0);
  for (const auto &c : conns_) {
    pollfd p{c.fd, POLLIN, 0};
    fds.push_back(p);
  }

  int rc = poll(fds.data(), static_cast<nfds_t>(fds.size()), timeout_ms);
  if (rc <= 0) return;

  if (fds[0].revents & POLLIN) accept_new();

  for (size_t i = 0; i < conns_.size();) {
    int fd = conns_[i].fd;
    short rev = 0;
    for (size_t k = 1; k < fds.size(); k++) {
      if (fds[k].fd == fd) {
        rev = fds[k].revents;
        break;
      }
    }
    if (!(rev & (POLLIN | POLLHUP | POLLERR))) {
      i++;
      continue;
    }
    uint8_t buf[4096];
    ssize_t got = recv(fd, buf, sizeof(buf), 0);
    if (got > 0) {
      last_rx_ms_.store(steady_ms());
      conns_[i].rx.insert(conns_[i].rx.end(), buf, buf + got);
      bool keep = try_parse_frames(conns_[i]);
      if (!keep || conns_[i].dead) {
        close_client(i, "client requested disconnect");
        continue;
      }
      i++;
    } else if (got == 0) {
      close_client(i, "peer closed");
    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
      i++;
    } else {
      close_client(i, "recv error");
    }
  }
}

bool ApiServer::try_parse_frames(Conn &c) {
  auto &rx_ = c.rx;
  for (;;) {
    if (rx_.size() < 3) return true;  // 至少 0x00 + 2 个 varint 字节
    if (rx_[0] != 0x00) {
      printf("[api] bad indicator 0x%02x, drop conn\n", rx_[0]);
      return false;
    }
    // 解析 payload_size
    size_t pos = 1;
    uint64_t payload_size = 0;
    int shift = 0;
    bool ok = false;
    while (pos < rx_.size() && shift <= 63) {
      uint8_t b = rx_[pos++];
      payload_size |= static_cast<uint64_t>(b & 0x7F) << shift;
      if ((b & 0x80) == 0) {
        ok = true;
        break;
      }
      shift += 7;
    }
    if (!ok) return true;  // 等更多字节

    // 解析 msg_type
    uint64_t msg_type = 0;
    shift = 0;
    ok = false;
    while (pos < rx_.size() && shift <= 63) {
      uint8_t b = rx_[pos++];
      msg_type |= static_cast<uint64_t>(b & 0x7F) << shift;
      if ((b & 0x80) == 0) {
        ok = true;
        break;
      }
      shift += 7;
    }
    if (!ok) return true;

    if (payload_size > kMaxPayload) {
      printf("[api] payload too large (%llu), drop conn\n",
             static_cast<unsigned long long>(payload_size));
      return false;
    }
    if (rx_.size() < pos + payload_size) return true;  // 未收完

    handle_frame(c, static_cast<uint16_t>(msg_type), rx_.data() + pos,
                 static_cast<size_t>(payload_size));
    rx_.erase(rx_.begin(), rx_.begin() + static_cast<long>(pos + payload_size));
  }
}

bool ApiServer::send_frame(uint16_t type, const std::vector<uint8_t> &payload) {
  bool any = false;
  for (size_t i = conns_.size(); i-- > 0;) {
    if (!conns_[i].handshake) continue;
    if (send_frame_to(conns_[i].fd, type, payload)) any = true;
  }
  return any;
}

bool ApiServer::send_frame_to(int fd, uint16_t type, const std::vector<uint8_t> &payload) {
  if (fd < 0) return false;

  std::vector<uint8_t> frame;
  frame.reserve(payload.size() + 8);
  frame.push_back(0x00);
  // varint(size)
  size_t n = payload.size();
  while (n >= 0x80) {
    frame.push_back(static_cast<uint8_t>(n | 0x80));
    n >>= 7;
  }
  frame.push_back(static_cast<uint8_t>(n));
  // varint(type)
  n = type;
  while (n >= 0x80) {
    frame.push_back(static_cast<uint8_t>(n | 0x80));
    n >>= 7;
  }
  frame.push_back(static_cast<uint8_t>(n));

  frame.insert(frame.end(), payload.begin(), payload.end());

  size_t off = 0;
  while (off < frame.size()) {
    ssize_t w = send(fd, frame.data() + off, frame.size() - off, MSG_NOSIGNAL);
    if (w > 0) {
      off += static_cast<size_t>(w);
    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      // 单核设备上发送缓冲偶尔满，短暂自旋等待
      usleep(1000);
    } else {
      printf("[api] send failed on fd=%d: %s\n", fd, strerror(errno));
      return false;
    }
  }
  return true;
}

bool ApiServer::send_to_va(uint16_t type, const std::vector<uint8_t> &payload) {
  for (const auto &c : conns_) {
    if (c.va_sub) return send_frame_to(c.fd, type, payload);
  }
  return false;
}

void ApiServer::handle_frame(Conn &c, uint16_t type, const uint8_t *payload, size_t len) {
  switch (type) {
    case MSG_HELLO_REQUEST: {
      HelloRequest req;
      DecodeHelloRequest(payload, len, &req);
      printf("[api] hello: client=%s api=%u.%u\n", req.client_info.c_str(), req.api_version_major,
             req.api_version_minor);
      // 叮咚融合宿主：协议实现沿用 X1 真机验证版，服务标识不再冒用 x1va。
      send_frame_to(c.fd, MSG_HELLO_RESPONSE,
                 EncodeHelloResponse(kApiMajor, kApiMinor, "dingdong-fusion/0.10", id_.name));
      break;
    }
    case MSG_AUTH_REQUEST: {
      // 旧版客户端（≤2025.x）会走这里；2026.1 起不再发送
      AuthRequest req;
      DecodeAuthRequest(payload, len, &req);
      printf("[api] auth request (legacy), password_len=%zu\n", req.password.size());
      send_frame_to(c.fd, MSG_AUTH_RESPONSE, EncodeAuthResponse(false));
      c.handshake = true;
      break;
    }
    case MSG_DEVICE_INFO_REQUEST:
      printf("[api] device_info request\n");
      send_frame_to(c.fd, MSG_DEVICE_INFO_RESPONSE,
                    EncodeDeviceInfo(id_, ble_proxy::feature_flags(),
                                     ble_proxy::mac_string().empty() ? id_.mac
                                                                     : ble_proxy::mac_string()));
      c.handshake = true;
      break;

    case MSG_SENDSPIN_PAIRING_TOKEN_REQUEST:
      // HA 主动索取 Sendspin 配对码（官方新消息）。用户点一下就复制。
      printf("[api] sendspin pairing token request -> status=%s\n",
             sendspin_token_.empty() ? "not_ready" : "ok");
      send_frame_to(c.fd, MSG_SENDSPIN_PAIRING_TOKEN_RESPONSE,
                    EncodeSendspinPairingTokenResponse(
                        sendspin_token_.empty() ? SENDSPIN_PAIRING_NOT_READY : SENDSPIN_PAIRING_OK,
                        sendspin_token_));
      break;

    case MSG_DEVICE_CAPABILITIES_REQUEST:
      printf("[api] device_capabilities request (API>=1.15) bt_proxy_flags=0x%x\n",
             ble_proxy::feature_flags());
      send_frame_to(c.fd, MSG_DEVICE_CAPABILITIES_RESPONSE,
                    EncodeDeviceCapabilities(id_.va_feature_flags, ble_proxy::feature_flags(),
                                             ble_proxy::mac_string().empty()
                                                 ? id_.mac
                                                 : ble_proxy::mac_string()));
      break;

    case MSG_LIST_ENTITIES_REQUEST:
      printf("[api] list_entities request -> %zu switch, %d media_player\n", switches_.size(),
             has_media_ ? 1 : 0);
      // ★ 实体列表只回给"问的那条连接"。之前用 send_frame 广播，HA 重连瞬间
      //   会有两条连接同时收到同一批实体，可能造成重复实体/_2 后缀（实测踩过）。
      for (const auto &sw : switches_) {
        send_frame_to(c.fd, MSG_LIST_ENTITIES_SWITCH_RESPONSE, EncodeListEntitiesSwitch(sw));
        printf("[api]   switch key=%u object_id=%s name=%s state=%d\n", sw.key,
               sw.object_id.c_str(), sw.name.c_str(), sw.state ? 1 : 0);
      }
      if (has_media_) {
        send_frame_to(c.fd, MSG_LIST_ENTITIES_MEDIA_PLAYER_RESPONSE,
                      EncodeListEntitiesMediaPlayer(media_));
        printf("[api]   media_player key=%u object_id=%s name=%s flags=0x%x\n", media_.key,
               media_.object_id.c_str(), media_.name.c_str(), media_.feature_flags);
      }
      for (const auto &se : sensors_) {
        send_frame_to(c.fd, MSG_LIST_ENTITIES_SENSOR_RESPONSE, EncodeListEntitiesSensor(se));
        printf("[api]   sensor key=%u object_id=%s name=%s unit=%s\n", se.key,
               se.object_id.c_str(), se.name.c_str(), se.unit.c_str());
      }
      for (const auto &be : buttons_) {
        send_frame_to(c.fd, MSG_LIST_ENTITIES_BUTTON_RESPONSE, EncodeListEntitiesButton(be));
        printf("[api]   button key=%u object_id=%s name=%s\n", be.key, be.object_id.c_str(),
               be.name.c_str());
      }
      for (const auto &ts : text_sensors_) {
        send_frame_to(c.fd, MSG_LIST_ENTITIES_TEXT_SENSOR_RESPONSE,
                      EncodeListEntitiesTextSensor(ts.e));
        printf("[api]   text_sensor key=%u object_id=%s name=%s\n", ts.e.key,
               ts.e.object_id.c_str(), ts.e.name.c_str());
      }
      send_frame_to(c.fd, MSG_LIST_ENTITIES_DONE_RESPONSE, EncodeListEntitiesDone());
      break;

    case MSG_SUBSCRIBE_STATES_REQUEST:
      printf("[api] subscribe_states -> push %zu switch state\n", switches_.size());
      states_subscribed_ = true;
      // 订阅响应同样只回请求方
      for (const auto &sw : switches_) {
        send_frame_to(c.fd, MSG_SWITCH_STATE_RESPONSE, EncodeSwitchState(sw.key, sw.state));
      }
      if (has_media_) {
        send_frame_to(c.fd, MSG_MEDIA_PLAYER_STATE_RESPONSE,
                      EncodeMediaPlayerState(media_report_key_, media_state_, media_volume_,
                                             media_muted_));
      }
      // 诊断 sensor 的当前值（订阅瞬间补一次，否则要等下一次采样）
      for (const auto &se : sensors_) {
        if (!se.has_value) continue;
        send_frame_to(c.fd, MSG_SENSOR_STATE_RESPONSE, EncodeSensorState(se.key, se.value));
      }
      for (const auto &ts : text_sensors_) {
        if (!ts.has_value) continue;
        send_frame_to(c.fd, MSG_TEXT_SENSOR_STATE_RESPONSE,
                      EncodeTextSensorState(ts.e.key, ts.value));
      }
      break;

    // ---- 蓝牙代理（bluetooth_proxy）----
    case MSG_SUBSCRIBE_BLE_ADVERTISEMENTS_REQUEST: {
      // SubscribeBluetoothLEAdvertisementsRequest { uint32 flags = 1; }
      uint32_t flags = 0, f = 0, t = 0;
      wire::Reader r(payload, len);
      while (r.next(&f, &t)) {
        if (f == 1 && t == 0) {
          uint64_t v = 0;
          if (r.varint(&v)) flags = static_cast<uint32_t>(v);
        } else {
          r.skip(t);
        }
      }
      printf("[api] subscribe ble advertisements flags=0x%x\n", flags);
      {
        bool first = ble_sub_fds_.empty();
        if (std::find(ble_sub_fds_.begin(), ble_sub_fds_.end(), c.fd) == ble_sub_fds_.end()) {
          ble_sub_fds_.push_back(c.fd);
        }
        printf("[ble] 订阅者 %zu 个\n", ble_sub_fds_.size());
        // 只有 0→1 才真正开扫描；第二个订阅者加入不重复 start_agent
        if (first) ble_proxy::set_subscribed(true);
      }
      send_ble_scanner_state();
      break;
    }

    case MSG_UNSUBSCRIBE_BLE_ADVERTISEMENTS_REQUEST:
      printf("[api] unsubscribe ble advertisements\n");
      {
        auto it = std::find(ble_sub_fds_.begin(), ble_sub_fds_.end(), c.fd);
        if (it != ble_sub_fds_.end()) ble_sub_fds_.erase(it);
        printf("[ble] 订阅者 %zu 个\n", ble_sub_fds_.size());
        // 只有最后一个订阅者离开才停扫描
        if (ble_sub_fds_.empty()) ble_proxy::set_subscribed(false);
      }
      send_ble_scanner_state();
      break;

    case MSG_BLE_SCANNER_SET_MODE_REQUEST: {
      // BluetoothScannerSetModeRequest { BluetoothScannerMode mode = 1; }
      uint32_t mode = 0, f = 0, t = 0;
      wire::Reader r(payload, len);
      while (r.next(&f, &t)) {
        if (f == 1 && t == 0) {
          uint64_t v = 0;
          if (r.varint(&v)) mode = static_cast<uint32_t>(v);
        } else {
          r.skip(t);
        }
      }
      printf("[api] ble scanner set_mode=%u（本期只支持 passive，忽略请求）\n", mode);
      send_ble_scanner_state();
      break;
    }

    // ---- B 期：GATT 客户端 ----
    case MSG_BLE_DEVICE_REQUEST: {
      // BluetoothDeviceRequest { address=1 / request_type=2 / has_address_type=3 / address_type=4 }
      uint64_t addr = 0;
      uint32_t rtype = 0, atype = 0, f = 0, t = 0;
      wire::Reader r(payload, len);
      while (r.next(&f, &t)) {
        if (t == 0 && (f == 1 || f == 2 || f == 3 || f == 4)) {
          uint64_t v = 0;
          if (!r.varint(&v)) break;
          if (f == 1) addr = v;
          else if (f == 2) rtype = static_cast<uint32_t>(v);
          else if (f == 4) atype = static_cast<uint32_t>(v);
        } else {
          r.skip(t);
        }
      }
      // 请求类型（官方 BluetoothDeviceRequestType）：
      //   0 = CONNECT（V1，官方已标 removed）/ 1 = DISCONNECT
      //   4 = CONNECT_V3_WITH_CACHE / 5 = CONNECT_V3_WITHOUT_CACHE
      // 发哪种由 HA 的 aioesphomeapi 版本决定，设备端只能都接受。
      printf("[api] ble device addr=%012llx type=%u addr_type=%u\n",
             static_cast<unsigned long long>(addr), rtype, atype);
      // 代理开关关着时拒绝新的连接请求（断开请求 rtype==1 放行，避免留一条僵死连接）。
      if (!ble_proxy::enabled() && rtype != 1) {
        printf("[api] 蓝牙代理已关闭 → 拒绝连接 addr=%012llx\n",
               static_cast<unsigned long long>(addr));
        send_frame(MSG_BLE_DEVICE_CONNECTION_RESPONSE,
                   EncodeBleDeviceConnection(addr, false, 0, -1));
        break;
      }
      if (rtype == 0 || rtype == 4 || rtype == 5) {
        uint8_t mac[6];
        for (int i = 0; i < 6; i++) mac[i] = static_cast<uint8_t>(addr >> (40 - 8 * i));
        if (!ble_gatt::request_connect(mac, static_cast<int>(atype), rtype != 5)) {
          send_frame(MSG_BLE_GATT_ERROR_RESPONSE, EncodeBleGattError(addr, 0, -1));
        }
      } else if (rtype == 1) {
        if (!ble_gatt::request_disconnect()) {
          send_frame(MSG_BLE_GATT_ERROR_RESPONSE, EncodeBleGattError(addr, 0, -1));
        }
      } else {
        printf("[api] 不支持的 request_type=%u（只接 0/1/4/5）\n", rtype);
        send_frame(MSG_BLE_GATT_ERROR_RESPONSE, EncodeBleGattError(addr, 0, -2));
      }
      break;
    }

    case MSG_BLE_GATT_GET_SERVICES_REQUEST: {
      // BluetoothGATTGetServicesRequest { address=1 }
      uint64_t addr = 0;
      uint32_t f = 0, t = 0;
      wire::Reader r(payload, len);
      while (r.next(&f, &t)) {
        if (f == 1 && t == 0) {
          uint64_t v = 0;
          if (!r.varint(&v)) break;
          addr = v;
        } else {
          r.skip(t);
        }
      }
      printf("[api] ble get_services addr=%012llx\n", static_cast<unsigned long long>(addr));
      if (!ble_proxy::enabled()) {
        printf("[api] 蓝牙代理已关闭 → 拒绝 get_services\n");
        send_frame(MSG_BLE_GATT_ERROR_RESPONSE, EncodeBleGattError(addr, 0, -1));
        break;
      }
      if (!ble_gatt::request_services()) {
        send_frame(MSG_BLE_GATT_ERROR_RESPONSE, EncodeBleGattError(addr, 0, -1));
      }
      break;
    }

    case MSG_BLE_GATT_READ_REQUEST: {
      // BluetoothGATTReadRequest { address=1 / handle=2 }
      uint64_t addr = 0;
      uint32_t handle = 0, f = 0, t = 0;
      wire::Reader r(payload, len);
      while (r.next(&f, &t)) {
        if (t == 0 && (f == 1 || f == 2)) {
          uint64_t v = 0;
          if (!r.varint(&v)) break;
          if (f == 1) addr = v;
          else handle = static_cast<uint32_t>(v);
        } else {
          r.skip(t);
        }
      }
      printf("[api] ble read addr=%012llx handle=%u\n", static_cast<unsigned long long>(addr),
             handle);
      if (!ble_proxy::enabled()) {
        printf("[api] 蓝牙代理已关闭 → 拒绝 read\n");
        send_frame(MSG_BLE_GATT_ERROR_RESPONSE,
                   EncodeBleGattError(addr, static_cast<uint16_t>(handle), -1));
        break;
      }
      if (!ble_gatt::request_read(static_cast<uint16_t>(handle))) {
        send_frame(MSG_BLE_GATT_ERROR_RESPONSE,
                   EncodeBleGattError(addr, static_cast<uint16_t>(handle), -1));
      }
      break;
    }

    case MSG_BLE_GATT_NOTIFY_REQUEST: {
      // BluetoothGATTNotifyRequest { address=1 / handle=2 / enable=3 }
      uint64_t addr = 0;
      uint32_t handle = 0, f = 0, t = 0;
      bool enable = false;
      wire::Reader r(payload, len);
      while (r.next(&f, &t)) {
        if (t == 0 && (f == 1 || f == 2 || f == 3)) {
          uint64_t v = 0;
          if (!r.varint(&v)) break;
          if (f == 1) addr = v;
          else if (f == 2) handle = static_cast<uint32_t>(v);
          else enable = (v != 0);
        } else {
          r.skip(t);
        }
      }
      printf("[api] ble notify addr=%012llx handle=%u enable=%d\n",
             static_cast<unsigned long long>(addr), handle, enable ? 1 : 0);
      if (!ble_proxy::enabled()) {
        printf("[api] 蓝牙代理已关闭 → 拒绝 notify\n");
        send_frame(MSG_BLE_GATT_ERROR_RESPONSE,
                   EncodeBleGattError(addr, static_cast<uint16_t>(handle), -1));
        break;
      }
      if (!ble_gatt::request_subscribe(static_cast<uint16_t>(handle), enable)) {
        send_frame(MSG_BLE_GATT_ERROR_RESPONSE,
                   EncodeBleGattError(addr, static_cast<uint16_t>(handle), -1));
      }
      break;
    }

    case MSG_SWITCH_COMMAND_REQUEST: {
      SwitchCommand cmd;
      if (DecodeSwitchCommand(payload, len, &cmd)) {
        printf("[api] switch command key=%u device_id=%u state=%d\n", cmd.key, cmd.device_id,
               cmd.state ? 1 : 0);
        // 现在对外报 api 1.13，HA 会带真实 key（实测 key=2→连续对话、key=3→播放禁用）。
        // 下面这个 key==0 的兜底只为"只有一个实体时的老客户端"留着：
        // 多实体场景下 key=0 无法判断目标，所以不做任何映射（宁可丢弃也不误操作）。
        uint32_t key = cmd.key;
        if (key == 0 && switches_.size() == 1) key = switches_[0].key;
        bool matched = false;
        for (auto &sw : switches_) {
          if (sw.key == key) {
            sw.state = cmd.state;
            matched = true;
          }
        }
        if (!matched) {
          printf("[api] switch command key=%u not matched, ignored\n", key);
          break;
        }
        if (cb_.on_switch_command) cb_.on_switch_command(key, cmd.state);
        send_frame(MSG_SWITCH_STATE_RESPONSE, EncodeSwitchState(key, cmd.state));
      }
      break;
    }

    case MSG_PING_REQUEST:
      send_frame(MSG_PING_RESPONSE, {});
      break;

    case MSG_DISCONNECT_REQUEST:
      send_frame_to(c.fd, MSG_DISCONNECT_RESPONSE, {});
      c.dead = true;  // 交给 loop_once 统一关闭（此处 erase 会让 c 失效）
      break;

    case MSG_SUBSCRIBE_VA_REQUEST: {
      SubscribeVaRequest req;
      DecodeSubscribeVa(payload, len, &req);
      if (!c.handshake) {
        printf("[api] reject VA subscribe before handshake fd=%d\n", c.fd);
        break;
      }
      if (req.subscribe) {
        // 唯一语音所有者：新订阅原子接管，旧连接立即降级为只读；不向多个客户端广播 PCM。
        bool switched = false;
        for (auto &other : conns_) {
          if (other.fd != c.fd && other.va_sub) {
            other.va_sub = false;
            switched = true;
          }
        }
        if (switched) {
          va_active_ = false;
          conversation_id_.clear();
          printf("[api] VA owner switched to fd=%d; previous lease invalidated\n", c.fd);
        }
      }
      c.va_sub = req.subscribe;
      c.va_flags = req.flags;
      if (!req.subscribe && !va_subscribed()) {
        va_active_ = false;
        conversation_id_.clear();
      }
      if (req.subscribe) printf("[api] conn fd=%d subscribed VA flags=0x%x\n", c.fd, req.flags);
      printf("[api] VA subscribe=%d flags=0x%x (API_AUDIO=%d)\n", req.subscribe ? 1 : 0, req.flags,
             (req.flags & 4) ? 1 : 0);  // VoiceAssistantSubscriptionFlag.API_AUDIO = 1<<2
      break;
    }

    case MSG_VA_REQUEST: {
      VaRequest req;
      DecodeVaRequest(payload, len, &req);
      printf("[api] VA request: start=%d cid=%s flags=0x%x wake=%s\n", req.start ? 1 : 0,
             req.conversation_id.c_str(), req.flags, req.wake_word_phrase.c_str());
      if (cb_.on_va_request) cb_.on_va_request(req);
      break;
    }

    case MSG_VA_AUDIO: {
      if (!c.va_sub) {
        printf("[api] ignore TTS audio from non-owner fd=%d\n", c.fd);
        break;
      }
      VaAudioIn audio;
      DecodeVaAudio(payload, len, &audio);
      if (cb_.on_tts_audio) cb_.on_tts_audio(audio.data, audio.len, audio.end);
      break;
    }

    case MSG_VA_EVENT_RESPONSE: {
      if (!c.va_sub) {
        printf("[api] ignore VA event from non-owner fd=%d\n", c.fd);
        break;
      }
      // HA 发来的管线事件（识别文本、TTS 开始/失败等），解出来便于诊断
      VaEventIn ev;
      DecodeVaEvent(payload, len, &ev);
      printf("[api] VA event type=%u", ev.event_type);
      for (const auto &kv : ev.data) printf(" %s=%s", kv.first.c_str(), kv.second.c_str());
      printf("\n");
      if (cb_.on_va_event) cb_.on_va_event(ev.event_type, ev.data);
      break;
    }

    case MSG_VA_RESPONSE: {
      if (!c.va_sub) {
        printf("[api] ignore VA response from non-owner fd=%d\n", c.fd);
        break;
      }
      // HA 对 VoiceAssistantRequest 的应答：port==0 → API 音频，非 0 → UDP
      VaResponse resp;
      DecodeVaResponse(payload, len, &resp);
      printf("[api] VA response: port=%u error=%d -> %s audio\n", resp.port, resp.error ? 1 : 0,
             resp.port == 0 ? "API" : "UDP");
      if (resp.error) va_active_ = false;
      if (cb_.on_va_response) cb_.on_va_response(resp);
      break;
    }

    case MSG_VA_CONFIG_REQUEST: {
      // HA 添加设备/打开配置流时会问唤醒词清单，必须应答，否则 HA 侧超时
      printf("[api] VA config request -> reply %zu available, %zu active, max=%u\n",
             wake_words_.size(), active_wake_words_.size(), max_active_wake_words_);
      send_frame(MSG_VA_CONFIG_RESPONSE,
                 EncodeVaConfigurationResponse(wake_words_, active_wake_words_,
                                               max_active_wake_words_));
      break;
    }

    case MSG_VA_SET_CONFIG: {
      std::vector<std::string> next;
      DecodeVaSetConfig(payload, len, &next);
      printf("[api] VA set config: %zu active wake words\n", next.size());
      active_wake_words_ = next;
      if (cb_.on_wake_words_changed) cb_.on_wake_words_changed(next);
      // 官方行为：设置后立即回一次当前配置，便于 HA 确认
      send_frame(MSG_VA_CONFIG_RESPONSE,
                 EncodeVaConfigurationResponse(wake_words_, active_wake_words_,
                                               max_active_wake_words_));
      break;
    }

    case MSG_VA_ANNOUNCE_REQUEST: {
      VaAnnounceRequest ann;
      DecodeVaAnnounce(payload, len, &ann);
      printf("[api] VA announce: media_id=%s text_len=%zu start_conv=%d\n", ann.media_id.c_str(),
             ann.text.size(), ann.start_conversation ? 1 : 0);
      if (cb_.on_announce) cb_.on_announce(ann.media_id, ann.text, ann.start_conversation);
      break;
    }

    case MSG_VA_TIMER_EVENT: {
      // 方向：HA → 设备。HA 侧计时，到点发 FINISHED，我们负责响铃/亮灯。
      VaTimerEvent te;
      if (DecodeVaTimerEvent(payload, len, &te)) {
        printf("[api] VA timer: type=%u id=%s name=%s total=%us left=%us active=%d\n",
               te.event_type, te.timer_id.c_str(), te.name.c_str(), te.total_seconds,
               te.seconds_left, te.is_active ? 1 : 0);
        if (cb_.on_timer_event) cb_.on_timer_event(te);
      }
      break;
    }

    case MSG_BUTTON_COMMAND_REQUEST: {
      // { key=1(fixed32) }：按下按钮
      wire::Reader r(payload, len);
      uint32_t bkey = 0;
      bool got = false;
      uint32_t f = 0, t = 0;
      while (r.next(&f, &t)) {
        if (f == 1 && t == 5) {  // key，fixed32
          if (!r.fixed32(&bkey)) break;
          got = true;
        } else if (!r.skip(t)) {
          break;
        }
      }
      if (got) {
        printf("[api] button pressed key=%u\n", bkey);
        if (cb_.on_button) cb_.on_button(bkey);
      }
      break;
    }

    case MSG_MEDIA_PLAYER_COMMAND_REQUEST: {
      MediaCommand cmd;
      if (DecodeMediaCommand(payload, len, &cmd)) {
        printf("[api] media command key=%u cmd=%u has_vol=%d vol=%.2f url=%s\n", cmd.key,
               cmd.command, cmd.has_volume ? 1 : 0, cmd.volume,
               cmd.media_url.empty() ? "-" : cmd.media_url.c_str());
        if (cmd.key != 0) media_report_key_ = cmd.key;
        if (cb_.on_media_command) cb_.on_media_command(cmd);
      }
      break;
    }

    case 34:  // SubscribeHomeassistantServicesRequest：本设备没有自定义服务
    case 38:  // SubscribeHomeAssistantStatesRequest：本设备不依赖 HA 实体状态
      break;

    default:
      printf("[api] unhandled msg type=%u len=%zu\n", type, len);
      break;
  }
}

bool ApiServer::send_va_request(const std::string &conversation_id, const std::string &wake_word,
                                bool use_vad) {
  if (!va_subscribed()) {
    printf("[api] cannot start session: connected=%d subscribed=%d\n", connected() ? 1 : 0,
           va_subscribed() ? 1 : 0);
    return false;
  }
  conversation_id_ = conversation_id;

  // VoiceAssistantRequest { start=1, conversation_id=2, flags=3, audio_settings=4, wake_word_phrase=5 }
  std::vector<uint8_t> audio_settings;
  {
    wire::Writer sw(&audio_settings);
    sw.uint32(1, 0);  // noise_suppression_level（由 HA 侧 pipeline 决定，设备只回填）
    sw.uint32(2, 0);  // auto_gain
    sw.float32(3, 1.0f);
  }

  std::vector<uint8_t> b;
  wire::Writer w(&b);
  w.boolean(1, true);
  w.string(2, conversation_id);
  // flags: USE_VAD=1 / USE_WAKE_WORD=2
  // ★ 绝不能设 USE_WAKE_WORD：那是给"HA 侧做唤醒词识别"的设备用的，
  //   HA 会从 PipelineStage.WAKE_WORD 开始，并等设备上报 wake_word_output；
  //   我们本地已唤醒、不上报，就会被判 "no_wake_word" 直接结束（实测踩过）。
  w.uint32(3, use_vad ? 1 : 0);
  w.message(4, audio_settings);
  w.string(5, wake_word);

  va_active_ = true;
  return send_to_va(MSG_VA_REQUEST, b);
}

bool ApiServer::send_va_stop(const std::string &conversation_id) {
  if (!va_subscribed()) return false;
  // VoiceAssistantRequest { start=false, conversation_id }
  // HA 侧对应 handle_pipeline_stop(false) → 结束音频流，pipeline 正常收尾为 idle。
  std::vector<uint8_t> b;
  wire::Writer w(&b);
  w.boolean(1, false);
  if (!conversation_id.empty()) w.string(2, conversation_id);
  va_active_ = false;
  conversation_id_.clear();
  return send_to_va(MSG_VA_REQUEST, b);
}

bool ApiServer::send_va_event(uint32_t event_type,
                              const std::vector<std::pair<std::string, std::string>> &data) {
  return send_to_va(MSG_VA_EVENT_RESPONSE, EncodeVaEvent(event_type, data));
}

bool ApiServer::send_va_audio(const uint8_t *pcm, size_t len) { return send_to_va(MSG_VA_AUDIO, EncodeVaAudio(pcm, len, false)); }

bool ApiServer::send_va_audio_end() { return send_to_va(MSG_VA_AUDIO, EncodeVaAudio(nullptr, 0, true)); }

// announce 播完回执（HA 的 assist_satellite.announce 靠它判断"已播完"）
bool ApiServer::send_va_announce_finished(bool success) {
  return send_to_va(MSG_VA_ANNOUNCE_FINISHED, EncodeVaAnnounceFinished(success));
}

void ApiServer::add_switch(uint32_t key, const std::string &object_id, const std::string &name,
                           const std::string &icon, bool state) {
  SwitchEntity e;
  e.key = key;
  e.object_id = object_id;
  e.name = name;
  e.icon = icon;
  e.state = state;
  switches_.push_back(e);
}

void ApiServer::add_sensor(uint32_t key, const std::string &object_id, const std::string &name,
                           const std::string &icon, const std::string &unit,
                           const std::string &device_class, int accuracy, int state_class,
                           float change_threshold) {
  SensorEntity e;
  e.key = key;
  e.object_id = object_id;
  e.name = name;
  e.icon = icon;
  e.unit = unit;
  e.device_class = device_class;
  e.accuracy = accuracy;
  e.state_class = state_class;
  e.change_threshold = change_threshold;
  sensors_.push_back(e);
}

void ApiServer::add_button(uint32_t key, const std::string &object_id, const std::string &name,
                           const std::string &icon, const std::string &device_class) {
  ButtonEntity e;
  e.key = key;
  e.object_id = object_id;
  e.name = name;
  e.icon = icon;
  e.device_class = device_class;
  buttons_.push_back(e);
}

void ApiServer::set_sensor_value(uint32_t key, float value) {
  for (auto &se : sensors_) {
    if (se.key != key) continue;
    // 变化小于该传感器的去重阈值就不发（阈值按量纲在 add_sensor 里单独给）
    if (se.has_value) {
      float diff = se.value - value;
      if (diff < 0) diff = -diff;
      if (diff < se.change_threshold) return;
    }
    se.value = value;
    se.has_value = true;
    if (states_subscribed_) {
      send_frame(MSG_SENSOR_STATE_RESPONSE, EncodeSensorState(key, value));
      printf("[api] sensor key=%u -> %.1f\n", key, value);
    }
    return;
  }
}

void ApiServer::add_text_sensor(uint32_t key, const std::string &object_id,
                                const std::string &name, const std::string &icon) {
  TextSensorSlot ts;
  ts.e.key = key;
  ts.e.object_id = object_id;
  ts.e.name = name;
  ts.e.icon = icon;
  text_sensors_.push_back(ts);
}

void ApiServer::set_text_sensor_value(uint32_t key, const std::string &value) {
  for (auto &ts : text_sensors_) {
    if (ts.e.key != key) continue;
    if (ts.has_value && ts.value == value) return;  // 没变不推
    ts.value = value;
    ts.has_value = !value.empty();
    if (states_subscribed_ && ts.has_value) {
      send_frame(MSG_TEXT_SENSOR_STATE_RESPONSE, EncodeTextSensorState(key, value));
    }
    return;
  }
}

void ApiServer::send_all_sensor_states() {
  if (!states_subscribed_) return;
  for (auto &se : sensors_) {
    if (!se.has_value) continue;
    send_frame(MSG_SENSOR_STATE_RESPONSE, EncodeSensorState(se.key, se.value));
  }
}

void ApiServer::set_switch_state(uint32_t key, bool state) {
  for (auto &sw : switches_) {
    if (sw.key != key) continue;
    if (sw.state == state) return;
    sw.state = state;
    if (states_subscribed_) send_frame(MSG_SWITCH_STATE_RESPONSE, EncodeSwitchState(key, state));
    return;
  }
}

void ApiServer::set_media_volume_hint(float v) {
  media_volume_ = v;
  media_muted_ = (v <= 0.001f);
}

void ApiServer::add_media_player(uint32_t key, const std::string &object_id,
                                 const std::string &name, uint32_t feature_flags,
                                 const std::vector<std::string> &formats) {
  media_.key = key;
  media_.object_id = object_id;
  media_.name = name;
  media_.icon = "mdi:speaker";
  media_.feature_flags = feature_flags;
  media_.formats = formats;
  has_media_ = true;
}

void ApiServer::set_media_player_state(uint32_t state, float volume, bool muted) {
  media_state_ = state;
  media_volume_ = volume;
  media_muted_ = muted;
  if (states_subscribed_ && has_media_) {
    send_frame(MSG_MEDIA_PLAYER_STATE_RESPONSE,
               EncodeMediaPlayerState(media_report_key_, state, volume, muted));
  }
}

void ApiServer::set_wake_words(std::vector<WakeWordInfo> list, uint32_t max_active) {  wake_words_ = std::move(list);
  max_active_wake_words_ = max_active ? max_active : 1;
  // 默认把前 max_active 个设为启用（HA 后续可用 123 改）
  active_wake_words_.clear();
  for (size_t i = 0; i < wake_words_.size() && i < max_active_wake_words_; i++)
    active_wake_words_.push_back(wake_words_[i].id);
}

void ApiServer::set_active_wake_words(std::vector<std::string> ids) {
  active_wake_words_ = std::move(ids);
}

// ---- 蓝牙代理 ----

void ApiServer::flush_ble_advertisements() {
  std::vector<BleRawAdv> advs;
  if (!ble_proxy::poll(&advs)) return;
  auto buf = EncodeBleRawAdvertisements(advs);
  // 每个订阅者各发一份；没人订阅时退回广播（正常不会走到，扫描只在有订阅时开）
  if (ble_sub_fds_.empty()) {
    send_frame(MSG_BLE_RAW_ADVERTISEMENTS_RESPONSE, buf);
    return;
  }
  for (int fd : ble_sub_fds_) {
    send_frame_to(fd, MSG_BLE_RAW_ADVERTISEMENTS_RESPONSE, buf);
  }
}

void ApiServer::send_ble_scanner_state() {
  uint32_t mode = static_cast<uint32_t>(ble_proxy::config().scan_mode);
  auto buf = EncodeBleScannerState(ble_proxy::scanner_state(), mode, mode);
  // 取消订阅后集合为空 → 广播，保证退订的那条连接也能收到 STOPPED
  if (ble_sub_fds_.empty()) {
    send_frame(MSG_BLE_SCANNER_STATE_RESPONSE, buf);
    return;
  }
  for (int fd : ble_sub_fds_) {
    send_frame_to(fd, MSG_BLE_SCANNER_STATE_RESPONSE, buf);
  }
}

// B 期：把 ble_gatt 攒下的事件上报给 HA。
// 每次最多处理 16 条——通知可能 500ms 一条地涌进来，主循环不能被它拖住。
void ApiServer::flush_ble_gatt_events() {
  for (int n = 0; n < 16; n++) {
    ble_gatt::Event ev;
    if (!ble_gatt::poll(&ev)) return;
    // 地址必须用「本次连接的对端」：断开事件到达时 ble_gatt 已清 conn_id 但保留 peer
    const uint64_t addr = ble_gatt::peer_addr_u64();
    switch (ev.kind) {
      case ble_gatt::kEvConnected:
        send_frame(MSG_BLE_DEVICE_CONNECTION_RESPONSE,
                   EncodeBleDeviceConnection(addr, true, ev.mtu, 0));
        break;
      case ble_gatt::kEvDisconnected:
        send_frame(MSG_BLE_DEVICE_CONNECTION_RESPONSE,
                   EncodeBleDeviceConnection(addr, false, 0, 0));
        break;
      case ble_gatt::kEvServices: {
        std::vector<BleGattService> out;
        out.reserve(ev.services.size());
        for (const auto &s : ev.services) {
          BleGattService o;
          memcpy(o.uuid, s.uuid, 16);
          o.handle = s.handle;
          o.chars.reserve(s.chars.size());
          for (const auto &c : s.chars) {
            BleGattChar x;
            memcpy(x.uuid, c.uuid, 16);
            x.handle = c.handle;
            x.properties = c.properties;
            x.descs.reserve(c.descs.size());
            for (const auto &d : c.descs) {
              BleGattDesc bd;
              memcpy(bd.uuid, d.uuid, 16);
              bd.handle = d.handle;
              x.descs.push_back(bd);
            }
            o.chars.push_back(x);
          }
          out.push_back(std::move(o));
        }
        // 71 带全部服务，72 收尾。HA 侧靠 72 判定"发现结束"，缺了它会一直等。
        send_frame(MSG_BLE_GATT_GET_SERVICES_RESPONSE, EncodeBleGattServices(addr, out));
        send_frame(MSG_BLE_GATT_GET_SERVICES_DONE, EncodeBleGattServicesDone(addr));
        break;
      }
      case ble_gatt::kEvRead:
        send_frame(MSG_BLE_GATT_READ_RESPONSE,
                   EncodeBleGattRead(addr, ev.handle, ev.data.data(), ev.data.size()));
        break;
      case ble_gatt::kEvNotify:
        send_frame(MSG_BLE_GATT_NOTIFY_DATA_RESPONSE,
                   EncodeBleGattNotifyData(addr, ev.handle, ev.data.data(), ev.data.size()));
        break;
      case ble_gatt::kEvSubscribed:
        send_frame(MSG_BLE_GATT_NOTIFY_RESPONSE, EncodeBleGattNotifyResponse(addr, ev.handle));
        break;
      case ble_gatt::kEvError:
        send_frame(MSG_BLE_GATT_ERROR_RESPONSE, EncodeBleGattError(addr, ev.handle, ev.error));
        break;
    }
  }
}

}  // namespace api
