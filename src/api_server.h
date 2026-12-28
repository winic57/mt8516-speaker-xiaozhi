// api_server.h —— ESPHome 原生 API 服务端（P1：握手 + 设备信息 + VA 订阅骨架）
//
// 帧格式（官方 api_frame_helper_plaintext.cpp）：
//   [0x00][varint payload_size][varint msg_type][payload...]
// Noise 加密帧（P6 再做）：[0x01][u16 BE size][u16 BE type][u16 BE data_len][payload][16B MAC]
#ifndef X1VA_API_SERVER_H
#define X1VA_API_SERVER_H

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "messages.h"

namespace api {

class ApiServer {
 public:
  struct Callbacks {
    // 设备发起会话（唤醒后调用）：返回 true 表示已发出 VoiceAssistantRequest
    std::function<void(const std::string &wake_word)> on_start_requested;
    // 收到 HA 的 TTS 音频
    std::function<void(const uint8_t *, size_t, bool)> on_tts_audio;
    // 收到会话控制（HA 主动发起 / 停止）
    std::function<void(const VaRequest &)> on_va_request;
    // 收到 HA 的 VoiceAssistantResponse（port=0 → API 音频）
    std::function<void(const VaResponse &)> on_va_response;
    // HA 下发了启用的唤醒词（id 列表）
    std::function<void(const std::vector<std::string> &)> on_wake_words_changed;
    // HA 请求会话开始（announce）/结束
    std::function<void(const std::string &media_id, const std::string &text, bool start_conversation)>
        on_announce;
    // 定时器事件（HA 下发 115）：到点响铃 / 亮灯
    std::function<void(const VaTimerEvent &)> on_timer_event;
    // 按钮实体被按下（62）：目前只有"重启助手"
    std::function<void(uint32_t key)> on_button;
    // HA 发来的管线事件（STT_VAD_END / STT_END / TTS_END 等）
    std::function<void(uint32_t, const std::vector<std::pair<std::string, std::string>> &)>
        on_va_event;
    // HA 切换了某个 switch 实体（key 见 add_switch）
    std::function<void(uint32_t key, bool state)> on_switch_command;
    // HA 对 media_player 下发的命令（播放 URL / 停止 / 音量 / 静音）
    std::function<void(const MediaCommand &)> on_media_command;
  };

  // 注册一个 switch 实体，并在订阅状态后推送给 HA
  void add_switch(uint32_t key, const std::string &object_id, const std::string &name,
                  const std::string &icon, bool state);
  void add_sensor(uint32_t key, const std::string &object_id, const std::string &name,
                  const std::string &icon, const std::string &unit,
                  const std::string &device_class, int accuracy, int state_class,
                  float change_threshold = 0.5f);
  void add_button(uint32_t key, const std::string &object_id, const std::string &name,
                  const std::string &icon, const std::string &device_class);
  // 只读文本实体（配对码用）。value 为空表示"还没有内容"（不推送）。
  void add_text_sensor(uint32_t key, const std::string &object_id, const std::string &name,
                       const std::string &icon);
  void set_text_sensor_value(uint32_t key, const std::string &value);
  // 更新并推送 sensor 值（只有变化时发，避免刷屏）
  void set_sensor_value(uint32_t key, float value);
  void send_all_sensor_states();
  // 更新某个 switch 的状态（若已订阅则推给 HA）
  void set_switch_state(uint32_t key, bool state);

  // 注册 media_player 实体
  void add_media_player(uint32_t key, const std::string &object_id, const std::string &name,
                        uint32_t feature_flags, const std::vector<std::string> &formats);
  void set_media_player_state(uint32_t state, float volume, bool muted);
  // 启动时把设备真实音量同步给 HA（否则 HA 永远显示默认 0.8）
  void set_media_volume_hint(float v);

  // 设置配对码（供官方 159 号消息应答；空串 = 未启用/已配对）
  void set_sendspin_token(const std::string &token) { sendspin_token_ = token; }

  // 唤醒词清单（供 121/122 应答；P1 由 vendor 模型决定，P4 由后端上报）
  void set_wake_words(std::vector<WakeWordInfo> list, uint32_t max_active = 1);
  const std::vector<std::string> &active_wake_words() const { return active_wake_words_; }
  // 启动时用本地记录覆盖默认激活词（必须在 start() 之前调用，单线程初始化阶段）。
  // 不触发 on_wake_words_changed 回调，避免把读回来的值又写一遍。
  void set_active_wake_words(std::vector<std::string> ids);

  // ---- 蓝牙代理（bluetooth_proxy）----
  // 主循环调用：把环形缓冲里的广播打包成 93 发出去（无数据则什么都不做）
  void flush_ble_advertisements();
  // 把当前扫描状态回给订阅者（126）
  void send_ble_scanner_state();
  // 主循环调用：把 ble_gatt 攒下的事件（连接/服务/读/通知/错误）打包上报
  void flush_ble_gatt_events();

  bool start(uint16_t port, const DeviceIdentity &id);
  void stop();

  // 处理一次事件。timeout_ms=0 表示不阻塞（音频采集循环必须用 0，
  // 否则 poll 的等待会让录音 overrun —— 实测 50ms 超时导致 18% 的块丢帧）。
  void loop_once(int timeout_ms = 0);

  bool connected() const { return !conns_.empty(); }
  // 最近一次从已接入客户端收到字节距今毫秒数；从未收到返回-1。
  // 由主循环写、状态快照读；用于识别断网后仍残留的僵尸连接。
  long long last_rx_age_ms() const;
  bool handshaken() const;
  bool va_subscribed() const;
  bool va_active() const { return va_active_; }  // 当前是否有活跃的 pipeline（start=true 发出后为真）
  uint32_t va_subscribe_flags() const;

  // ---- 设备 → HA ----
  bool send_va_request(const std::string &conversation_id, const std::string &wake_word, bool use_vad);
  // 结束当前会话：VoiceAssistantRequest{start=false}
  // ★ 不能用 send_va_request(..., false) 代替 —— 那个函数的第三个参数是 use_vad，
  //   start 在编码里一直是 true。之前"静音后 HA 一直 listening"就是这么来的。
  bool send_va_stop(const std::string &conversation_id);
  bool send_va_event(uint32_t event_type,
                     const std::vector<std::pair<std::string, std::string>> &data = {});
  bool send_va_audio(const uint8_t *pcm, size_t len);  // 16k/mono/16bit
  bool send_va_audio_end();                            // Audio{end=true}：本端录音结束
  bool send_va_announce_finished(bool success);        // announce 播完回执（119 → 120）

  const DeviceIdentity &identity() const { return id_; }
  void set_callbacks(Callbacks cb) { cb_ = std::move(cb); }
  // 会话 id：HA 在 INTENT_END 里给回来，设备侧先本地生成
  std::string conversation_id() const { return conversation_id_; }

 private:
  // 一个连接一档：HA 有时会短时间开两条（重连/重载），只允许一条会导致
  // "reject ... already have a client" → 实体全部 unavailable（实测踩过）
  struct Conn {
    int fd = -1;
    std::vector<uint8_t> rx;
    bool handshake = false;
    bool va_sub = false;
    uint32_t va_flags = 0;
    bool dead = false;
  };

  bool send_frame(uint16_t type, const std::vector<uint8_t> &payload);  // 广播给所有已握手连接
  bool send_frame_to(int fd, uint16_t type, const std::vector<uint8_t> &payload);
  // 叮咚融合：语音 PCM/事件/回执只发给唯一 VA 订阅者，禁止向其他连接广播麦克风。
  bool send_to_va(uint16_t type, const std::vector<uint8_t> &payload);
  void handle_frame(Conn &c, uint16_t type, const uint8_t *payload, size_t len);
  bool try_parse_frames(Conn &c);
  void close_client(size_t idx, const char *why);
  void accept_new();

  int listen_fd_ = -1;
  uint16_t port_ = 6053;
  std::atomic<long long> last_rx_ms_{0};
  DeviceIdentity id_;
  Callbacks cb_;

  std::vector<Conn> conns_;
  std::vector<SwitchEntity> switches_;
  std::vector<SensorEntity> sensors_;
  std::vector<ButtonEntity> buttons_;
  // 文本实体：值单独存（TextSensorEntity 只描述元数据）
  struct TextSensorSlot {
    TextSensorEntity e;
    std::string value;
    bool has_value = false;
  };
  std::vector<TextSensorSlot> text_sensors_;
  // 配对码（供 MSG_SENDSPIN_PAIRING_TOKEN_REQUEST 应答）。空 = 未启用 Sendspin。
  std::string sendspin_token_;
  MediaPlayerEntity media_;
  bool has_media_ = false;
  uint32_t media_state_ = 1;      // IDLE
  uint32_t media_report_key_ = 1; // 回 state 用的 key（跟随 HA 实际使用的 key）
  float media_volume_ = 0.8f;
  bool media_muted_ = false;
  bool states_subscribed_ = false;
  // 订阅蓝牙广播的连接（可多个：HA 与调试工具能并存）。
  // 扫描只在**集合为空**时停；93/126 逐个发给集合里的每条连接。
  // 单订阅者时行为与原来完全一致。
  std::vector<int> ble_sub_fds_;
  bool va_active_ = false;
  std::string conversation_id_;
  uint32_t seq_ = 0;

  std::vector<WakeWordInfo> wake_words_;
  std::vector<std::string> active_wake_words_;
  uint32_t max_active_wake_words_ = 1;
};

}  // namespace api

#endif  // X1VA_API_SERVER_H
