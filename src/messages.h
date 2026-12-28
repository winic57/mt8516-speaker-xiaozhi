// messages.h —— ESPHome API 消息编号与最小编解码
//
// 消息编号与字段号全部来自官方 esphome/components/api/api.proto（见 docs/00 §3.1）。
// 只实现 P1 需要的消息；新增消息时在此追加，不要散落到业务代码里。
#ifndef X1VA_MESSAGES_H
#define X1VA_MESSAGES_H

#include <cstdint>
#include <string>
#include <vector>

#include "wire.h"

namespace api {

// ---------------- 消息编号 ----------------
enum MsgType : uint16_t {
  MSG_HELLO_REQUEST = 1,
  MSG_HELLO_RESPONSE = 2,
  MSG_AUTH_REQUEST = 3,
  MSG_AUTH_RESPONSE = 4,
  MSG_DISCONNECT_REQUEST = 5,
  MSG_DISCONNECT_RESPONSE = 6,
  MSG_PING_REQUEST = 7,
  MSG_PING_RESPONSE = 8,
  MSG_DEVICE_INFO_REQUEST = 9,
  MSG_DEVICE_INFO_RESPONSE = 10,
  MSG_LIST_ENTITIES_REQUEST = 11,
  MSG_LIST_ENTITIES_SWITCH_RESPONSE = 17,
  MSG_SWITCH_STATE_RESPONSE = 26,
  MSG_SWITCH_COMMAND_REQUEST = 33,
  MSG_LIST_ENTITIES_MEDIA_PLAYER_RESPONSE = 63,
  MSG_MEDIA_PLAYER_STATE_RESPONSE = 64,
  MSG_MEDIA_PLAYER_COMMAND_REQUEST = 65,
  MSG_LIST_ENTITIES_DONE_RESPONSE = 19,
  MSG_SUBSCRIBE_STATES_REQUEST = 20,
  MSG_SUBSCRIBE_VA_REQUEST = 89,
  MSG_VA_REQUEST = 90,
  MSG_VA_RESPONSE = 91,
  MSG_VA_EVENT_RESPONSE = 92,
  MSG_VA_AUDIO = 106,
  MSG_LIST_ENTITIES_SENSOR_RESPONSE = 16,
  MSG_SENSOR_STATE_RESPONSE = 25,
  MSG_LIST_ENTITIES_BUTTON_RESPONSE = 61,
  MSG_BUTTON_COMMAND_REQUEST = 62,
  MSG_VA_TIMER_EVENT = 115,
  MSG_VA_ANNOUNCE_REQUEST = 119,
  MSG_VA_ANNOUNCE_FINISHED = 120,
  MSG_VA_CONFIG_REQUEST = 121,
  MSG_VA_CONFIG_RESPONSE = 122,
  MSG_VA_SET_CONFIG = 123,
  MSG_DEVICE_CAPABILITIES_REQUEST = 149,
  MSG_DEVICE_CAPABILITIES_RESPONSE = 150,
  // ---- 蓝牙代理（ESPHome bluetooth_proxy）----
  // ID 全部取自官方 esphome/components/api/api.proto（2026-11 核对 dev 分支）：
  //   SubscribeBluetoothLEAdvertisementsRequest=66（flags=1）
  //   UnsubscribeBluetoothLEAdvertisementsRequest=87（无字段）
  //   BluetoothLERawAdvertisementsResponse=93（advertisements=1，repeated inline）
  //   BluetoothScannerStateResponse=126（state=1, mode=2, configured_mode=3）
  //   BluetoothScannerSetModeRequest=127（mode=1）
  MSG_SUBSCRIBE_BLE_ADVERTISEMENTS_REQUEST = 66,
  MSG_UNSUBSCRIBE_BLE_ADVERTISEMENTS_REQUEST = 87,
  MSG_BLE_RAW_ADVERTISEMENTS_RESPONSE = 93,
  MSG_BLE_SCANNER_STATE_RESPONSE = 126,
  MSG_BLE_SCANNER_SET_MODE_REQUEST = 127,
  // ---- B 期：GATT 客户端（主动连接）----
  // ID 全部取自官方 api.proto（2026-11-13 逐条核对 dev 分支 + api_pb2.cpp 编码实现）
  MSG_BLE_DEVICE_REQUEST = 68,             // address=1 / request_type=2 / address_type=4
  MSG_BLE_DEVICE_CONNECTION_RESPONSE = 69, // address=1 / connected=2 / mtu=3 / error=4
  MSG_BLE_GATT_GET_SERVICES_REQUEST = 70,  // address=1
  MSG_BLE_GATT_GET_SERVICES_RESPONSE = 71, // address=1 / services=2(repeated)
  MSG_BLE_GATT_GET_SERVICES_DONE = 72,     // address=1
  MSG_BLE_GATT_READ_REQUEST = 73,          // address=1 / handle=2
  MSG_BLE_GATT_READ_RESPONSE = 74,         // address=1 / handle=2 / data=3
  MSG_BLE_GATT_NOTIFY_REQUEST = 78,        // address=1 / handle=2 / enable=3
  MSG_BLE_GATT_NOTIFY_DATA_RESPONSE = 79,  // address=1 / handle=2 / data=3
  MSG_BLE_GATT_ERROR_RESPONSE = 82,        // address=1 / handle=2 / error=3
  MSG_BLE_GATT_NOTIFY_RESPONSE = 84,       // address=1 / handle=2（订阅确认）
  // 文本传感器（配对码用）。ID 从 aioesphomeapi 的 MESSAGE_TYPE_TO_PROTO 取，
  // 不是猜的：ListEntitiesTextSensorResponse=18、TextSensorStateResponse=27。
  MSG_LIST_ENTITIES_TEXT_SENSOR_RESPONSE = 18,
  MSG_TEXT_SENSOR_STATE_RESPONSE = 27,
  // Sendspin 配对码请求/应答（官方新增消息，ID 159/160）。
  // HA 侧主动问"你的配对码是多少"，设备回 status + token，
  // 这样用户在 HA 里点一下就能复制，不用去翻日志。
  MSG_SENDSPIN_PAIRING_TOKEN_REQUEST = 159,
  MSG_SENDSPIN_PAIRING_TOKEN_RESPONSE = 160,
};

// ---------------- 蓝牙代理：数据结构 ----------------
// 一条 BLE 原始广播，字段与官方 BluetoothLERawAdvertisement 一一对应：
//   address=1(uint64, MAC 大端) / rssi=2(sint32) / address_type=3(uint32) / data=4(固定 62 字节)
struct BleRawAdv {
  uint8_t mac[6] = {0};    // 原始顺序：AA:BB:CC:DD:EE:FF 的 AA 在 mac[0]
  int32_t rssi = 0;        // dBm，负数
  uint8_t addr_type = 0;   // 0=public 1=random 2=public_identity 3=random_static_identity
  uint8_t data[62] = {0};  // 原始 AD，不足 62 补 0
  uint8_t data_len = 0;    // 实际长度（≤62），仅内部校验用
};

// ---------------- B 期：GATT 数据库上报结构 ----------------
// 与官方 BluetoothGATTService / BluetoothGATTCharacteristic 对应。
// uuid 用 128 位大端数组承载，编码时拆成两个 uint64（high = 前 8 字节）。
// 不填 short_uuid：那是 v1.12+ 的省流量字段，aioesphomeapi 在 short_uuid==0 时
// 走 128 位分支（官方 model.py 的 _convert_bluetooth_uuid 已核对）。
// 特征值下的描述符。HA 靠 0x2902(CCCD) 的句柄决定往哪个属性写订阅，
// 不上报描述符的话 HA 找不到 CCCD，订阅会失败。
struct BleGattDesc {
  uint8_t uuid[16] = {0};
  uint16_t handle = 0;
};
struct BleGattChar {
  uint8_t uuid[16] = {0};
  uint16_t handle = 0;
  uint32_t properties = 0;
  std::vector<BleGattDesc> descs;
};
struct BleGattService {
  uint8_t uuid[16] = {0};
  uint16_t handle = 0;
  std::vector<BleGattChar> chars;
};

// BluetoothProxyFeature（官方 bluetooth_proxy.h）
enum BleProxyFeature : uint32_t {
  BLE_FEATURE_PASSIVE_SCAN = 1u << 0,
  BLE_FEATURE_ACTIVE_CONNECTIONS = 1u << 1,
  BLE_FEATURE_REMOTE_CACHING = 1u << 2,
  BLE_FEATURE_PAIRING = 1u << 3,
  BLE_FEATURE_CACHE_CLEARING = 1u << 4,
  BLE_FEATURE_RAW_ADVERTISEMENTS = 1u << 5,
  BLE_FEATURE_STATE_AND_MODE = 1u << 6,
  BLE_FEATURE_CONNECTION_PARAMS_SETTING = 1u << 7,
};

// BluetoothScannerState / Mode（官方 api.proto）
enum BleScannerState : uint32_t {
  BLE_SCANNER_IDLE = 0,
  BLE_SCANNER_STARTING = 1,
  BLE_SCANNER_RUNNING = 2,
  BLE_SCANNER_FAILED = 3,
  BLE_SCANNER_STOPPING = 4,
  BLE_SCANNER_STOPPED = 5,
};
enum BleScannerMode : uint32_t {
  BLE_SCANNER_MODE_PASSIVE = 0,
  BLE_SCANNER_MODE_ACTIVE = 1,
};

// SendspinPairingTokenStatus（官方枚举）
enum SendspinPairingStatus : uint32_t {
  SENDSPIN_PAIRING_NOT_READY = 0,
  SENDSPIN_PAIRING_OK = 1,
  SENDSPIN_PAIRING_ENCRYPTION_REQUIRED = 2,
  SENDSPIN_PAIRING_DISABLED = 3,
  SENDSPIN_PAIRING_FAILED = 4,
};

// VoiceAssistantFeature（官方 voice_assistant.h）
enum VaFeature : uint32_t {
  VA_FEATURE_VOICE_ASSISTANT = 1u << 0,
  VA_FEATURE_SPEAKER = 1u << 1,
  VA_FEATURE_API_AUDIO = 1u << 2,
  VA_FEATURE_TIMERS = 1u << 3,
  VA_FEATURE_ANNOUNCE = 1u << 4,
  VA_FEATURE_START_CONVERSATION = 1u << 5,
  VA_FEATURE_MULTI_CHANNEL_AUDIO = 1u << 6,
};

// VoiceAssistantEvent
enum VaEvent : uint32_t {
  VA_EVENT_ERROR = 0,
  VA_EVENT_RUN_START = 1,
  VA_EVENT_RUN_END = 2,
  VA_EVENT_STT_START = 3,
  VA_EVENT_STT_END = 4,
  VA_EVENT_INTENT_START = 5,
  VA_EVENT_INTENT_END = 6,
  VA_EVENT_TTS_START = 7,
  VA_EVENT_TTS_END = 8,
  VA_EVENT_WAKE_WORD_START = 9,
  VA_EVENT_WAKE_WORD_END = 10,
  VA_EVENT_STT_VAD_START = 11,
  VA_EVENT_STT_VAD_END = 12,
  VA_EVENT_TTS_STREAM_START = 98,
  VA_EVENT_TTS_STREAM_END = 99,
  VA_EVENT_INTENT_PROGRESS = 100,
};

// VoiceAssistantWakeWord { id(1) string, wake_word(2) string, trained_languages(3) repeated string }
struct WakeWordInfo {
  std::string id;                             // 稳定标识，如 "tian_mao_jing_ling"
  std::string wake_word;                      // 显示词，如 "天猫精灵"
  std::vector<std::string> trained_languages; // 如 ["zh-CN"]
};

// ---------------- 解码：客户端 → 设备 ----------------

struct HelloRequest {
  std::string client_info;
  uint32_t api_version_major = 0;
  uint32_t api_version_minor = 0;
};

struct AuthRequest {
  std::string password;
};

struct VaRequest {
  bool start = false;
  std::string conversation_id;
  uint32_t flags = 0;
  uint32_t noise_suppression_level = 0;
  uint32_t auto_gain = 0;
  float volume_multiplier = 0;
  std::string wake_word_phrase;
};

struct SubscribeVaRequest {
  bool subscribe = false;
  uint32_t flags = 0;
};

struct VaAudioIn {
  const uint8_t *data = nullptr;
  size_t len = 0;
  bool end = false;
};

// VoiceAssistantEventResponse（HA → 设备）：管线进度事件，data 是 name/value 对
struct VaEventIn {
  uint32_t event_type = 0;
  std::vector<std::pair<std::string, std::string>> data;
};
bool DecodeVaEvent(const uint8_t *p, size_t n, VaEventIn *out);

// VoiceAssistantResponse（HA → 设备）：音频模式由 port 决定
struct VaResponse {
  uint32_t port = 0;  // 0 = 走 API 音频；非 0 = UDP 端口
  bool error = false;
};

// VoiceAssistantAnnounceRequest { media_id(1), text(2), preannounce_media_id(3), start_conversation(4) }
// VoiceAssistantTimerEventResponse(115)：★ 方向是 HA → 设备
// （ESPHome 的 voice_assistant.cpp 里 on_timer_event() 负责接收）。
// 计时在 HA 侧，设备只镜像状态并在到点时做本地反馈（响铃/灯效）。
//   event_type: 0=STARTED 1=UPDATED 2=CANCELLED 3=FINISHED
struct VaTimerEvent {
  uint32_t event_type = 0;
  std::string timer_id;
  std::string name;
  uint32_t total_seconds = 0;
  uint32_t seconds_left = 0;
  bool is_active = false;
};
bool DecodeVaTimerEvent(const uint8_t *p, size_t n, VaTimerEvent *out);

struct VaAnnounceRequest {
  std::string media_id;
  std::string text;
  std::string preannounce_media_id;
  bool start_conversation = false;
};

// VoiceAssistantAnnounceFinished { bool success = 1; }
std::vector<uint8_t> EncodeVaAnnounceFinished(bool success);

bool DecodeHelloRequest(const uint8_t *p, size_t n, HelloRequest *out);
bool DecodeAuthRequest(const uint8_t *p, size_t n, AuthRequest *out);
bool DecodeSubscribeVa(const uint8_t *p, size_t n, SubscribeVaRequest *out);
bool DecodeVaRequest(const uint8_t *p, size_t n, VaRequest *out);
bool DecodeVaAudio(const uint8_t *p, size_t n, VaAudioIn *out);
bool DecodeVaResponse(const uint8_t *p, size_t n, VaResponse *out);
bool DecodeVaAnnounce(const uint8_t *p, size_t n, VaAnnounceRequest *out);
// VoiceAssistantSetConfiguration { repeated string active_wake_words = 1; }
bool DecodeVaSetConfig(const uint8_t *p, size_t n, std::vector<std::string> *active_wake_words);

// ---------------- 编码：设备 → 客户端 ----------------

struct DeviceIdentity {
  std::string name;             // 节点名（mDNS 主机名）
  std::string friendly_name;    // 显示名
  std::string mac;              // AA:BB:CC:DD:EE:FF
  std::string esphome_version;  // 声称的版本，如 "2025.1.0"
  std::string compilation_time;
  std::string model;
  std::string manufacturer;
  uint32_t va_feature_flags = 0;
};

std::vector<uint8_t> EncodeHelloResponse(uint32_t major, uint32_t minor, const std::string &server_info,
                                         const std::string &name);
std::vector<uint8_t> EncodeAuthResponse(bool invalid_password);
std::vector<uint8_t> EncodeDeviceInfo(const DeviceIdentity &id, uint32_t bt_proxy_flags = 0,
                                     const std::string &bt_mac = "");
std::vector<uint8_t> EncodeDeviceCapabilities(uint32_t va_feature_flags,
                                              uint32_t bt_proxy_flags = 0,
                                              const std::string &bt_mac = "");
// 蓝牙代理 BluetoothLERawAdvertisementsResponse(93)：advertisements=1，每条 inline
std::vector<uint8_t> EncodeBleRawAdvertisements(const std::vector<BleRawAdv> &advs);
// 蓝牙代理 BluetoothScannerStateResponse(126)：state=1 / mode=2 / configured_mode=3
std::vector<uint8_t> EncodeBleScannerState(uint32_t state, uint32_t mode, uint32_t configured_mode);

// ---- B 期：GATT 客户端编码 ----
// addr 是 MAC 的高 48 位（(mac[0]<<40)|...|mac[5]），与 93 号消息里的表示一致
std::vector<uint8_t> EncodeBleDeviceConnection(uint64_t addr, bool connected, uint32_t mtu,
                                               int32_t error);
std::vector<uint8_t> EncodeBleGattServices(uint64_t addr, const std::vector<BleGattService> &svcs);
std::vector<uint8_t> EncodeBleGattServicesDone(uint64_t addr);
std::vector<uint8_t> EncodeBleGattRead(uint64_t addr, uint16_t handle, const uint8_t *data,
                                       size_t len);
std::vector<uint8_t> EncodeBleGattNotifyData(uint64_t addr, uint16_t handle, const uint8_t *data,
                                             size_t len);
std::vector<uint8_t> EncodeBleGattError(uint64_t addr, uint16_t handle, int32_t error);
std::vector<uint8_t> EncodeBleGattNotifyResponse(uint64_t addr, uint16_t handle);
std::vector<uint8_t> EncodeListEntitiesDone();

// ---- switch 实体（本设备目前用它做"连续对话总开关"）----
struct SwitchEntity {
  uint32_t key = 0;        // HA 靠 key 路由 SwitchCommandRequest，必须稳定
  std::string object_id;   // entity_id 后半段
  std::string name;
  std::string icon;
  bool state = false;
  bool assumed_state = false;
};

std::vector<uint8_t> EncodeListEntitiesSwitch(const SwitchEntity &e);
std::vector<uint8_t> EncodeSwitchState(uint32_t key, bool state);

struct SwitchCommand {
  uint32_t key = 0;
  bool state = false;
  uint32_t device_id = 0;  // 新版协议按 device_id+key 路由，一并解出来便于排查
};
bool DecodeSwitchCommand(const uint8_t *p, size_t n, SwitchCommand *out);

// ---- media_player 实体 ----
struct MediaPlayerEntity {
  uint32_t key = 0;
  std::string object_id;
  std::string name;
  std::string icon;
  uint32_t feature_flags = 0;
  std::vector<std::string> formats;
};

// ---- sensor 实体（诊断：WiFi 信号 / 运行时长 / 可用内存）----
struct SensorEntity {
  uint32_t key = 0;
  std::string object_id;
  std::string name;
  std::string icon;
  std::string unit;          // dBm / s / KB
  std::string device_class;  // signal_strength / duration / 空
  int accuracy = 0;
  int state_class = 0;       // 0=none 1=measurement 2=total_increasing
  int entity_category = 2;   // 2=DIAGNOSTIC（0=none 1=config 2=diagnostic）
  // 推送去重阈值：变化小于它就不发。必须按量纲单独给——统一 0.5 会让
  // 「运行时长」(单位小时，10s 才涨 0.0028) 30 分钟才更新一次，
  // 而「可用内存」1MB 的抖动却每次都推（实测 5.5h 推了 172 次纯噪音）。
  float change_threshold = 0.5f;
  float value = 0;
  bool has_value = false;
};
std::vector<uint8_t> EncodeListEntitiesSensor(const SensorEntity &e);
std::vector<uint8_t> EncodeSensorState(uint32_t key, float value);

// ---- button 实体（重启助手）----
struct ButtonEntity {
  uint32_t key = 0;
  std::string object_id;
  std::string name;
  std::string icon;
  std::string device_class;  // "restart"
  int entity_category = 2;   // 2=DIAGNOSTIC
};
std::vector<uint8_t> EncodeListEntitiesButton(const ButtonEntity &e);

// 文本传感器：只读字符串实体。HA 里显示为"sensor"，状态就是那段文本，
// 用户点开 more-info 可以直接复制（配对码 107 字符，靠人念是不现实的）。
struct TextSensorEntity {
  uint32_t key = 0;
  std::string object_id;
  std::string name;
  std::string icon;
  std::string device_class;
  int entity_category = 2;  // 2=DIAGNOSTIC
};
std::vector<uint8_t> EncodeListEntitiesTextSensor(const TextSensorEntity &e);
std::vector<uint8_t> EncodeTextSensorState(uint32_t key, const std::string &state);

// SendspinPairingTokenResponse { status=1(enum), token=2(string) }
std::vector<uint8_t> EncodeSendspinPairingTokenResponse(uint32_t status,
                                                        const std::string &token);

std::vector<uint8_t> EncodeListEntitiesMediaPlayer(const MediaPlayerEntity &e);
std::vector<uint8_t> EncodeMediaPlayerState(uint32_t key, uint32_t state, float volume, bool muted);

struct MediaCommand {
  uint32_t key = 0;
  bool has_command = false;
  uint32_t command = 0;
  bool has_volume = false;
  float volume = 0;
  bool has_media_url = false;
  std::string media_url;
  uint32_t device_id = 0;
};
bool DecodeMediaCommand(const uint8_t *p, size_t n, MediaCommand *out);
std::vector<uint8_t> EncodeVaResponse(uint32_t port, bool error);
std::vector<uint8_t> EncodeVaEvent(uint32_t event_type, const std::vector<std::pair<std::string, std::string>> &data);
std::vector<uint8_t> EncodeVaAudio(const uint8_t *data, size_t len, bool end);
// VoiceAssistantConfigurationResponse { available_wake_words(1), active_wake_words(2), max_active_wake_words(3) }
std::vector<uint8_t> EncodeVaConfigurationResponse(const std::vector<WakeWordInfo> &available,
                                                  const std::vector<std::string> &active,
                                                  uint32_t max_active);

}  // namespace api

#endif  // X1VA_MESSAGES_H
