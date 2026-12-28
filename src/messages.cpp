// messages.cpp —— 消息编解码实现
#include "messages.h"

namespace api {

using wire::Reader;
using wire::Writer;

// 通用解码循环：遍历字段，不在意的直接 skip
namespace {

template <typename F>
bool each_field(const uint8_t *p, size_t n, F fn) {
  Reader r(p, n);
  uint32_t field, type;
  while (r.next(&field, &type)) {
    if (!fn(r, field, type)) return false;
  }
  return true;
}

}  // namespace

bool DecodeHelloRequest(const uint8_t *p, size_t n, HelloRequest *out) {
  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    if (f == 1 && t == 2) return r.as_string(&out->client_info);
    if (f == 2 && t == 0) return r.as_varint(&out->api_version_major);
    if (f == 3 && t == 0) return r.as_varint(&out->api_version_minor);
    return r.skip(t);
  });
}

bool DecodeAuthRequest(const uint8_t *p, size_t n, AuthRequest *out) {
  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    if (f == 1 && t == 2) return r.as_string(&out->password);
    return r.skip(t);
  });
}

bool DecodeSubscribeVa(const uint8_t *p, size_t n, SubscribeVaRequest *out) {
  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    if (f == 1 && t == 0) {
      uint32_t v = 0;
      if (!r.as_varint(&v)) return false;
      out->subscribe = (v != 0);
      return true;
    }
    if (f == 2 && t == 0) return r.as_varint(&out->flags);
    return r.skip(t);
  });
}

bool DecodeVaRequest(const uint8_t *p, size_t n, VaRequest *out) {
  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    switch (f) {
      case 1: {  // start
        uint32_t v = 0;
        if (!r.as_varint(&v)) return false;
        out->start = (v != 0);
        return true;
      }
      case 2:
        return t == 2 && r.as_string(&out->conversation_id);
      case 3:
        return t == 0 && r.as_varint(&out->flags);
      case 4: {  // audio_settings 子消息
        if (t != 2) return r.skip(t);
        const uint8_t *sub = nullptr;
        size_t slen = 0;
        if (!r.as_bytes(&sub, &slen)) return false;
        return each_field(sub, slen, [&](Reader &r2, uint32_t f2, uint32_t t2) {
          if (f2 == 1 && t2 == 0) return r2.as_varint(&out->noise_suppression_level);
          if (f2 == 2 && t2 == 0) return r2.as_varint(&out->auto_gain);
          if (f2 == 3 && t2 == 5) return r2.as_float(&out->volume_multiplier);
          return r2.skip(t2);
        });
      }
      case 5:
        return t == 2 && r.as_string(&out->wake_word_phrase);
      default:
        return r.skip(t);
    }
  });
}

bool DecodeVaAudio(const uint8_t *p, size_t n, VaAudioIn *out) {
  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    if (f == 1 && t == 2) return r.as_bytes(&out->data, &out->len);
    if (f == 2 && t == 0) {
      uint32_t v = 0;
      if (!r.as_varint(&v)) return false;
      out->end = (v != 0);
      return true;
    }
    return r.skip(t);
  });
}

bool DecodeVaEvent(const uint8_t *p, size_t n, VaEventIn *out) {
  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    if (f == 1 && t == 0) return r.as_varint(&out->event_type);
    if (f == 2 && t == 2) {
      const uint8_t *sub = nullptr;
      size_t slen = 0;
      if (!r.as_bytes(&sub, &slen)) return false;
      std::string k, v;
      each_field(sub, slen, [&](Reader &r2, uint32_t f2, uint32_t t2) {
        if (f2 == 1 && t2 == 2) return r2.as_string(&k);
        if (f2 == 2 && t2 == 2) return r2.as_string(&v);
        return r2.skip(t2);
      });
      out->data.emplace_back(std::move(k), std::move(v));
      return true;
    }
    return r.skip(t);
  });
}

bool DecodeVaResponse(const uint8_t *p, size_t n, VaResponse *out) {
  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    if (f == 1 && t == 0) return r.as_varint(&out->port);
    if (f == 2 && t == 0) {
      uint32_t v = 0;
      if (!r.as_varint(&v)) return false;
      out->error = (v != 0);
      return true;
    }
    return r.skip(t);
  });
}

// VoiceAssistantTimerEventResponse { event_type=1, timer_id=2, name=3,
//                                    total_seconds=4, seconds_left=5, is_active=6 }
bool DecodeVaTimerEvent(const uint8_t *p, size_t n, VaTimerEvent *out) {
  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    switch (f) {
      case 1: return r.as_varint(&out->event_type);
      case 2: return r.as_string(&out->timer_id);
      case 3: return r.as_string(&out->name);
      case 4: return r.as_varint(&out->total_seconds);
      case 5: return r.as_varint(&out->seconds_left);
      case 6: {
        uint64_t v = 0;
        if (!r.varint(&v)) return false;
        out->is_active = (v != 0);
        return true;
      }
      default: return r.skip(t);
    }
  });
}

bool DecodeVaAnnounce(const uint8_t *p, size_t n, VaAnnounceRequest *out) {
  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    if (f == 1 && t == 2) return r.as_string(&out->media_id);
    if (f == 2 && t == 2) return r.as_string(&out->text);
    if (f == 3 && t == 2) return r.as_string(&out->preannounce_media_id);
    if (f == 4 && t == 0) {
      uint32_t v = 0;
      if (!r.as_varint(&v)) return false;
      out->start_conversation = (v != 0);
      return true;
    }
    return r.skip(t);
  });
}

bool DecodeVaSetConfig(const uint8_t *p, size_t n, std::vector<std::string> *active_wake_words) {  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    if (f == 1 && t == 2) {
      std::string s;
      if (!r.as_string(&s)) return false;
      active_wake_words->push_back(std::move(s));
      return true;
    }
    return r.skip(t);
  });
}

// ---------------- 编码 ----------------

// announce 播完回执。HA 的 assist_satellite.announce 会等这一条；
// 不发会一直挂到 HA 自己的超时（15s），自动化里表现为"播报卡住"。
std::vector<uint8_t> EncodeVaAnnounceFinished(bool success) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.boolean(1, success);
  return b;
}

std::vector<uint8_t> EncodeHelloResponse(uint32_t major, uint32_t minor, const std::string &server_info,
                                         const std::string &name) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint32(1, major);
  w.uint32(2, minor);
  w.string(3, server_info);
  w.string(4, name);
  return b;
}

std::vector<uint8_t> EncodeAuthResponse(bool invalid_password) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.boolean(1, invalid_password);
  return b;
}

std::vector<uint8_t> EncodeDeviceInfo(const DeviceIdentity &id, uint32_t bt_proxy_flags,
                                     const std::string &bt_mac) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.string(2, id.name);
  w.string(3, id.mac);
  w.string(4, id.esphome_version);
  w.string(5, id.compilation_time);
  w.string(6, id.model);
  w.string(12, id.manufacturer);
  w.string(13, id.friendly_name);
  w.uint32(14, 2);  // legacy_voice_assistant_version=2（给 api<1.10 的老客户端兜底）
  w.uint32(17, id.va_feature_flags);
  // ★ 蓝牙代理能力位必须同时放进 DeviceInfo（字段 15）：我们对外宣告 api=1.13，
  //   而 DeviceCapabilitiesResponse(150) 只有 api>=1.15 的客户端才会来问。
  //   HA 2025.11 因此在只读 DeviceInfo 时拿不到能力位 → 不会把本机当蓝牙扫描器、
  //   不会发订阅(66)。2026-11-08 在 008 上实测踩过：HA 连上了但一帧 66 都没发。
  if (bt_proxy_flags != 0) {
    w.uint32(15, bt_proxy_flags);   // bluetooth_proxy_feature_flags（被 150 取代，仍须发）
    w.string(18, bt_mac);           // bluetooth_mac_address（同上）
  }
  return b;
}

std::vector<uint8_t> EncodeDeviceCapabilities(uint32_t va_feature_flags,
                                              uint32_t bt_proxy_flags,
                                              const std::string &bt_mac) {
  // DeviceCapabilitiesResponse {
  //   BluetoothProxyCapabilities bluetooth_proxy = 1;  { feature_flags=1, mac_address=2 }
  //   VoiceAssistantCapabilities   voice_assistant = 2; { feature_flags=1 }
  // }
  // 只有真开了蓝牙代理才报 bluetooth_proxy，否则 HA 会以为这台设备能扫蓝牙却拿不到数据。
  std::vector<uint8_t> b;
  Writer w(&b);
  if (bt_proxy_flags != 0) {
    std::vector<uint8_t> bt;
    Writer bw(&bt);
    bw.uint32(1, bt_proxy_flags);
    bw.string(2, bt_mac);
    w.message(1, bt);
  }
  std::vector<uint8_t> sub;
  Writer sw(&sub);
  sw.uint32(1, va_feature_flags);
  w.message(2, sub);
  return b;
}

// BluetoothLERawAdvertisementsResponse { repeated BluetoothLERawAdvertisement advertisements = 1; }
// BluetoothLERawAdvertisement (inline) {
//   uint64 address = 1;   // MAC，大端：AA:BB:CC:DD:EE:FF -> AA 在最高字节
//   sint32 rssi = 2;      // zigzag
//   uint32 address_type = 3;
//   bytes  data = 4;      // fixed_array_size = 62，必须写满 62 字节
// }
std::vector<uint8_t> EncodeBleRawAdvertisements(const std::vector<BleRawAdv> &advs) {
  std::vector<uint8_t> b;
  Writer w(&b);
  for (const auto &a : advs) {
    std::vector<uint8_t> sub;
    Writer sw(&sub);
    uint64_t addr = (static_cast<uint64_t>(a.mac[0]) << 40) |
                    (static_cast<uint64_t>(a.mac[1]) << 32) |
                    (static_cast<uint64_t>(a.mac[2]) << 24) |
                    (static_cast<uint64_t>(a.mac[3]) << 16) |
                    (static_cast<uint64_t>(a.mac[4]) << 8) |
                    static_cast<uint64_t>(a.mac[5]);
    sw.uint64(1, addr);
    sw.sint32(2, a.rssi);
    sw.uint32(3, a.addr_type);
    sw.bytes(4, a.data, sizeof(a.data));  // 恒定 62 字节，全 0 也要写
    w.message(1, sub);
  }
  return b;
}

// BluetoothScannerStateResponse { state=1, mode=2, configured_mode=3 }
std::vector<uint8_t> EncodeBleScannerState(uint32_t state, uint32_t mode,
                                           uint32_t configured_mode) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint32(1, state);
  w.uint32(2, mode);
  w.uint32(3, configured_mode);
  return b;
}

std::vector<uint8_t> EncodeListEntitiesSwitch(const SwitchEntity &e) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.string(1, e.object_id);
  w.fixed32(2, e.key);  // ★ key 是 fixed32（varint 会被 HA 当成非法字段）
  w.string(3, e.name);
  w.string(5, e.icon);
  w.boolean(6, e.assumed_state);
  return b;
}

// ListEntitiesSensorResponse { object_id=1, key=2(fixed32), name=3, icon=5,
//   unit_of_measurement=6, accuracy_decimals=7, device_class=9, state_class=10,
//   entity_category=13 }
std::vector<uint8_t> EncodeListEntitiesSensor(const SensorEntity &e) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.string(1, e.object_id);
  w.fixed32(2, e.key);
  w.string(3, e.name);
  if (!e.icon.empty()) w.string(5, e.icon);
  if (!e.unit.empty()) w.string(6, e.unit);
  if (e.accuracy) w.uint32(7, static_cast<uint32_t>(e.accuracy));
  if (!e.device_class.empty()) w.string(9, e.device_class);
  if (e.state_class) w.uint32(10, static_cast<uint32_t>(e.state_class));
  if (e.entity_category) w.uint32(13, static_cast<uint32_t>(e.entity_category));
  return b;
}

// SensorStateResponse { key=1(fixed32), state=2(float), missing_state=3 }
std::vector<uint8_t> EncodeSensorState(uint32_t key, float value) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.fixed32(1, key);
  w.float32(2, value);
  return b;
}

// ListEntitiesTextSensorResponse { object_id=1, key=2(fixed32), name=3, icon=5,
//   entity_category=7, device_class=8 }
std::vector<uint8_t> EncodeListEntitiesTextSensor(const TextSensorEntity &e) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.string(1, e.object_id);
  w.fixed32(2, e.key);
  w.string(3, e.name);
  if (!e.icon.empty()) w.string(5, e.icon);
  if (e.entity_category) w.uint32(7, static_cast<uint32_t>(e.entity_category));
  if (!e.device_class.empty()) w.string(8, e.device_class);
  return b;
}

// TextSensorStateResponse { key=1(fixed32), state=2(string), missing_state=3 }
std::vector<uint8_t> EncodeTextSensorState(uint32_t key, const std::string &state) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.fixed32(1, key);
  w.string(2, state);
  return b;
}

// SendspinPairingTokenResponse { status=1(enum), token=2(string) }
std::vector<uint8_t> EncodeSendspinPairingTokenResponse(uint32_t status,
                                                        const std::string &token) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint32(1, status);
  if (!token.empty()) w.string(2, token);
  return b;
}

// ListEntitiesButtonResponse { object_id=1, key=2(fixed32), name=3, icon=5,
//   device_class=8, entity_category=7 }
std::vector<uint8_t> EncodeListEntitiesButton(const ButtonEntity &e) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.string(1, e.object_id);
  w.fixed32(2, e.key);
  w.string(3, e.name);
  if (!e.icon.empty()) w.string(5, e.icon);
  if (e.entity_category) w.uint32(7, static_cast<uint32_t>(e.entity_category));
  if (!e.device_class.empty()) w.string(8, e.device_class);
  return b;
}

std::vector<uint8_t> EncodeSwitchState(uint32_t key, bool state) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.fixed32(1, key);   // ★ fixed32
  w.boolean(2, state);
  return b;
}

// SwitchCommandRequest 有两种线上格式，必须都认：
//   旧（api < 1.13）：{ fixed32 key = 1; bool state = 2; }
//   新（api >= 1.13）：{ fixed32 key = 1; uint32 device_id = 2; bool state = 3; }
// ★ key 是 fixed32（wire type 5），不是 varint！之前只按 varint 解，key 永远是 0，
//   单实体时靠"key==0 落到唯一开关"蒙对，加了第二个实体就路由错乱（2026-10-22 踩过）。
bool DecodeSwitchCommand(const uint8_t *p, size_t n, SwitchCommand *out) {
  uint32_t dev = 0;
  int state = -1;
  bool ok = each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    if (f == 1) {
      if (t == 5) return r.fixed32(&out->key);
      if (t == 0) {
        uint64_t v = 0;
        if (!r.varint(&v)) return false;
        out->key = static_cast<uint32_t>(v);
        return true;
      }
      return r.skip(t);
    }
    if (f == 2 && t == 0) {  // 新版=device_id；旧版=state
      uint64_t v = 0;
      if (!r.varint(&v)) return false;
      dev = static_cast<uint32_t>(v);
      return true;
    }
    if (f == 3 && t == 0) {  // 新版=state
      uint64_t v = 0;
      if (!r.varint(&v)) return false;
      state = (v != 0) ? 1 : 0;
      return true;
    }
    return r.skip(t);
  });
  if (state < 0) {  // 没有 field 3 → 旧格式，field2 就是 state
    state = (dev != 0) ? 1 : 0;
    out->device_id = 0;
  } else {
    out->device_id = dev;
  }
  out->state = (state == 1);
  return ok;
}

std::vector<uint8_t> EncodeListEntitiesMediaPlayer(const MediaPlayerEntity &e) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.string(1, e.object_id);
  w.fixed32(2, e.key);  // ★ key 是 fixed32（varint 会被 HA 当成非法字段）
  w.string(3, e.name);
  w.string(5, e.icon);
  // 9 = repeated MediaPlayerSupportedFormat（嵌套消息，不是字符串！）
  //   {format=1, sample_rate=2, num_channels=3, purpose=4, sample_bytes=5}
  for (const auto &f : e.formats) {
    std::vector<uint8_t> sub;
    Writer sw(&sub);
    sw.string(1, f);
    sw.uint32(2, 44100);
    sw.uint32(3, 2);
    sw.uint32(5, 2);
    w.message(9, sub);
  }
  w.uint32(11, e.feature_flags);
  return b;
}

std::vector<uint8_t> EncodeMediaPlayerState(uint32_t key, uint32_t state, float volume, bool muted) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.fixed32(1, key);   // ★ fixed32
  w.uint32(2, state);
  w.float32(3, volume);
  w.boolean(4, muted);
  return b;
}

bool DecodeMediaCommand(const uint8_t *p, size_t n, MediaCommand *out) {
  return each_field(p, n, [&](Reader &r, uint32_t f, uint32_t t) {
    if (f == 1) {  // key 是 fixed32（wire type 5），不是 varint
      if (t == 5) return r.fixed32(&out->key);
      if (t == 0) {
        uint64_t v = 0;
        if (!r.varint(&v)) return false;
        out->key = static_cast<uint32_t>(v);
        return true;
      }
      return r.skip(t);
    }
    if (t == 0) {
      uint64_t v = 0;
      if (!r.varint(&v)) return false;
      switch (f) {
        case 2: out->has_command = v != 0; return true;
        case 3: out->command = static_cast<uint32_t>(v); return true;
        case 4: out->has_volume = v != 0; return true;
        case 6: out->has_media_url = v != 0; return true;
        case 10: out->device_id = static_cast<uint32_t>(v); return true;
        default: return true;
      }
    }
    if (t == 5 && f == 5) {  // float volume (fixed32)
      uint32_t bits = 0;
      if (!r.fixed32(&bits)) return false;
      std::memcpy(&out->volume, &bits, 4);
      return true;
    }
    if (t == 2) {
      if (f == 7) return r.as_string(&out->media_url);
      if (f == 9) {
        std::string tmp;
        return r.as_string(&tmp);  // announcement 暂不支持，消费掉
      }
    }
    return r.skip(t);
  });
}

std::vector<uint8_t> EncodeListEntitiesDone() { return {}; }

std::vector<uint8_t> EncodeVaResponse(uint32_t port, bool error) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint32(1, port);
  w.boolean(2, error);
  return b;
}

std::vector<uint8_t> EncodeVaEvent(uint32_t event_type,
                                   const std::vector<std::pair<std::string, std::string>> &data) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint32(1, event_type);
  for (const auto &kv : data) {
    std::vector<uint8_t> sub;
    Writer sw(&sub);
    sw.string(1, kv.first);
    sw.string(2, kv.second);
    w.message(2, sub);
  }
  return b;
}

std::vector<uint8_t> EncodeVaAudio(const uint8_t *data, size_t len, bool end) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.bytes(1, data, len);
  w.boolean(2, end);
  return b;
}

std::vector<uint8_t> EncodeVaConfigurationResponse(const std::vector<WakeWordInfo> &available,
                                                   const std::vector<std::string> &active,
                                                   uint32_t max_active) {
  std::vector<uint8_t> b;
  Writer w(&b);
  for (const auto &ww : available) {
    std::vector<uint8_t> sub;
    Writer sw(&sub);
    sw.string(1, ww.id);
    sw.string(2, ww.wake_word);
    for (const auto &lang : ww.trained_languages) sw.string(3, lang);
    w.message(1, sub);
  }
  for (const auto &id : active) w.string(2, id);
  w.uint32(3, max_active);
  return b;
}

// ---------------- B 期：GATT 客户端编码 ----------------
namespace {
// 128 位 UUID 拆成两个 uint64：half=0 取前 8 字节（high），half=1 取后 8 字节（low）。
// 官方 aioesphomeapi/model.py 的 _join_split_uuid_high_low 就是 (high << 64) | low，
// 再按 8-4-4-4-12 分段输出，所以这里必须严格大端。
uint64_t uuid_half(const uint8_t u[16], int half) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) v = (v << 8) | u[half * 8 + i];
  return v;
}
}  // namespace

std::vector<uint8_t> EncodeBleDeviceConnection(uint64_t addr, bool connected, uint32_t mtu,
                                               int32_t error) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint64(1, addr);
  w.boolean(2, connected);
  w.uint32(3, mtu);
  w.int32(4, error);
  return b;
}

std::vector<uint8_t> EncodeBleGattServices(uint64_t addr,
                                           const std::vector<BleGattService> &svcs) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint64(1, addr);
  for (const auto &s : svcs) {
    std::vector<uint8_t> sb;
    Writer sw(&sb);
    const uint64_t hi = uuid_half(s.uuid, 0), lo = uuid_half(s.uuid, 1);
    if (hi != 0 || lo != 0) {
      sw.uint64_force(1, hi);
      sw.uint64_force(1, lo);
    }
    sw.uint32(2, s.handle);
    for (const auto &c : s.chars) {
      std::vector<uint8_t> cb;
      Writer cw(&cb);
      const uint64_t chi = uuid_half(c.uuid, 0), clo = uuid_half(c.uuid, 1);
      if (chi != 0 || clo != 0) {
        cw.uint64_force(1, chi);
        cw.uint64_force(1, clo);
      }
      cw.uint32(2, c.handle);
      cw.uint32(3, c.properties);
      for (const auto &d : c.descs) {
        std::vector<uint8_t> db;
        Writer dw(&db);
        const uint64_t dhi = uuid_half(d.uuid, 0), dlo = uuid_half(d.uuid, 1);
        if (dhi != 0 || dlo != 0) {
          dw.uint64_force(1, dhi);
          dw.uint64_force(1, dlo);
        }
        dw.uint32(2, d.handle);
        cw.message(4, db);   // BluetoothGATTCharacteristic.descriptors
      }
      sw.message(3, cb);
    }
    w.message(2, sb);
  }
  return b;
}

std::vector<uint8_t> EncodeBleGattServicesDone(uint64_t addr) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint64(1, addr);
  return b;
}

std::vector<uint8_t> EncodeBleGattRead(uint64_t addr, uint16_t handle, const uint8_t *data,
                                       size_t len) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint64(1, addr);
  w.uint32(2, handle);
  w.bytes(3, data, len);
  return b;
}

std::vector<uint8_t> EncodeBleGattNotifyData(uint64_t addr, uint16_t handle, const uint8_t *data,
                                             size_t len) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint64(1, addr);
  w.uint32(2, handle);
  w.bytes(3, data, len);
  return b;
}

std::vector<uint8_t> EncodeBleGattError(uint64_t addr, uint16_t handle, int32_t error) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint64(1, addr);
  w.uint32(2, handle);
  w.int32(3, error);
  return b;
}

std::vector<uint8_t> EncodeBleGattNotifyResponse(uint64_t addr, uint16_t handle) {
  std::vector<uint8_t> b;
  Writer w(&b);
  w.uint64(1, addr);
  w.uint32(2, handle);
  return b;
}

}  // namespace api