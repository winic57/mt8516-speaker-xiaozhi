// esphome_backend.cpp —— 叮咚融合版 ESPHome API/VA 宿主适配器
//
// 协议部分来自只读 X1 x1-voice-assistant（已验证的 messages/api_server）；这里实现：
//   · P1 独立身份、显式开关、mDNS、非阻塞 poll；
//   · P2 设备发起 VA 的轻量 generation 状态机：本地实时语音只看原子 phase；
//   · HA TTS 16k/mono/S16 写入当前统一 audio_out::Voice（硬件增益/duck/静音仍由 audio_bus 管）。
#include "esphome_backend.h"

#include "api_server.h"
#include "audio_out.h"
#include "ble_proxy.h"
#include "led_policy.h"
#include "esphome_mdns.h"
#include "messages.h"
#include "wake_words.h"
#include "xz_config.h"
#include "xz_net.h"
#include "xz_log.h"
#include "xz_volume.h"
#include "xz_alarm.h"
#include "xz_dlna.h"
#include "xz_airplay.h"
#include "xz_bt_audio.h"
#include "xz_sendspin.h"
#include "voiceprint.h"
#include "acoustic_calib.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <unistd.h>
#include <vector>

namespace esphome {
namespace {

std::unique_ptr<api::ApiServer> g_api;
std::unique_ptr<mdns::Responder> g_mdns;
std::atomic<bool> g_configured{false};
std::atomic<bool> g_running{false};
std::atomic<bool> g_mdns_running{false};
std::atomic<bool> g_connected{false};
std::atomic<bool> g_subscribed{false};
std::atomic<int> g_phase_i{static_cast<int>(Phase::kIdle)};
std::atomic<bool> g_cancel_req{false};
std::atomic<bool> g_start_req{false};
std::atomic<bool> g_voice_ready{false};
std::atomic<long long> g_last_rx_age_ms{-1};
std::atomic<uint32_t> g_round_seq{0};
std::atomic<bool> g_round_fallback{false};
std::string g_reason = "disabled";
std::string g_name;
long long g_last_mdns_ms = 0;
long long g_started_ms = 0;

// 唤醒词映射：中文显示名 → 配置拼音。引擎回调是归一化拼音，需 phrase_match 而非字符串相等。
std::string g_esp_py;
std::string g_xz_py;

// ---- VA 轮次状态：只在宿主 run 线程读写；编码线程仅读 g_phase_i ----------------
std::string g_cid;
uint64_t g_seq = 0;
long long g_deadline = 0;
bool g_tts_stream = false;
bool g_tts_accept = false;
bool g_tts_done = false;
bool g_turn_had_speech = false;
size_t g_tts_bytes = 0;
uint32_t g_last_media_state = 0;
std::string g_last_alarms_text;
int g_last_media_vol = -1;
bool g_last_media_muted = false;

// 上行 PCM 由编码线程生产，run/tick 消费者发到 TCP。上限约 2 秒，满则丢最旧防延迟堆积。
std::mutex g_up_mu;
std::vector<int16_t> g_up;
constexpr size_t kUpMaxSamples = 32000;

long long mono_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string hex_tail(const std::string &mac) {
  std::string t;
  for (unsigned char c : mac) {
    if (std::isxdigit(c)) t.push_back(static_cast<char>(std::tolower(c)));
  }
  if (t.size() > 6) t = t.substr(t.size() - 6);
  return t;
}

Phase phase_now() { return static_cast<Phase>(g_phase_i.load()); }
void set_phase(Phase p) { g_phase_i.store(static_cast<int>(p)); }

void clear_uplink() {
  std::lock_guard<std::mutex> lk(g_up_mu);
  g_up.clear();
}

void reset_turn() {
  g_tts_stream = false;
  g_tts_accept = false;
  g_tts_done = false;
  g_turn_had_speech = false;
  g_tts_bytes = 0;
  clear_uplink();
}

void refresh() {
  if (!g_api) return;
  g_connected.store(g_api->connected());
  g_subscribed.store(g_api->va_subscribed());
  const long long age = g_api->last_rx_age_ms();
  g_last_rx_age_ms.store(age);
  // HA空闲时也会周期性发ping（真机间隔约30~37s）；90s内有真实入站才算活着，
  // 留足抖动余量避免误判正常空闲连接；已确认断网/对端关闭由xz_net和socket路径即时处理。
  constexpr long long kHaFreshMs = 90000;
  g_voice_ready.store(g_running.load() && g_connected.load() && g_subscribed.load() &&
                      (g_api->va_subscribe_flags() & 4u) != 0 && age >= 0 && age <= kHaFreshMs);
  if (g_mdns) g_mdns_running.store(g_mdns->running());
}

void fail_round(const char *why, bool clear_voice, bool no_response_timeout = false) {
  const Phase p = phase_now();
  if (p == Phase::kIdle) return;
  const bool fallback = !xz_net::online() || no_response_timeout;
  xz_log::warn("esphome: 本轮结束（%s），phase=%s%s", why, phase_name(p),
               fallback ? " -> 本地补离线提醒" : "");
  if (g_api) {
    if (p == Phase::kStreaming) g_api->send_va_audio_end();
    if (!g_cid.empty()) g_api->send_va_stop(g_cid);
    // HA 在异常/静音取消时靠 120 结束它的 TTS/announce 状态，避免一直等待。
    if (p == Phase::kSpeaking || p == Phase::kWaitTts) g_api->send_va_announce_finished(false);
  }
  if (clear_voice) audio_out::clear(audio_out::Src::Voice);
  g_cid.clear();
  reset_turn();
  g_round_fallback.store(fallback, std::memory_order_relaxed);
  g_round_seq.fetch_add(1, std::memory_order_release);
  set_phase(Phase::kError);
  g_deadline = mono_ms() + 1200;
}

void on_va_response(const api::VaResponse &r) {
  if (phase_now() != Phase::kWaitingResponse || !g_api || !g_api->va_active()) {
    xz_log::warn("esphome: 忽略非当前轮的 VA response");
    return;
  }
  if (r.error) {
    fail_round("HA 拒绝 pipeline", false);
    return;
  }
  if (r.port != 0) {
    xz_log::warn("esphome: HA 选择 UDP audio port=%u，本版只支持 API audio(TCP)", r.port);
    fail_round("UDP audio 未实现", false);
    return;
  }
  reset_turn();
  set_phase(Phase::kStreaming);
  g_deadline = mono_ms() + 15000;
  xz_log::info("esphome: HA pipeline 已接受，开始 API audio 上行 cid=%s", g_cid.c_str());
}

void on_tts_audio(const uint8_t *data, size_t len, bool end) {
  if (!g_tts_accept || (phase_now() != Phase::kSpeaking && phase_now() != Phase::kWaitTts)) {
    if (end) xz_log::warn("esphome: 丢弃非当前轮的 TTS 尾块");
    return;
  }
  if (xz_volume::muted()) return;
  if (len > 0 && data != nullptr) {
    audio_out::push_s16_mono_16k(audio_out::Src::Voice,
                                 reinterpret_cast<const int16_t *>(data), len / 2);
    g_tts_bytes += len;
    g_deadline = mono_ms() + 5000;  // 长回复每来一块续期，防误超时
  }
  if (end) g_tts_done = true;
}

std::string field_of(const std::vector<std::pair<std::string, std::string>> &data,
                     const char *key) {
  for (const auto &kv : data) if (kv.first == key) return kv.second;
  return std::string();
}

void on_va_event(uint32_t type, const std::vector<std::pair<std::string, std::string>> &data) {
  const Phase p = phase_now();
  if (type == 0) {  // ERROR
    const std::string code = field_of(data, "code");
    if (p != Phase::kIdle) {
      // stt-no-text-recognized 是常见良性误唤醒/没听清，不另播吓人的语音。
      fail_round(code.empty() ? "HA pipeline error" : code.c_str(), true);
    }
    return;
  }
  if (p == Phase::kIdle || p == Phase::kError) return;  // 旧轮/取消后迟到事件一律忽略
  if (type == 1) {  // RUN_START
    g_turn_had_speech = false;
    xz_log::info("esphome: VA RUN_START cid=%s", g_cid.c_str());
  } else if (type == 2) {  // RUN_END：仅元数据，不决定音频结束
    xz_log::info("esphome: VA RUN_END cid=%s", g_cid.c_str());
  } else if (type == 11) {  // VAD_START
    g_turn_had_speech = true;
  } else if (type == 4 || type == 12) {  // STT_END / STT_VAD_END
    if (p == Phase::kStreaming) {
      if (g_api) g_api->send_va_audio_end();
      clear_uplink();
      set_phase(Phase::kWaitTts);
      g_deadline = mono_ms() + 15000;
      xz_log::info("esphome: HA 判定说完(event=%u)，停止上行等 TTS", type);
    }
  } else if (type == 98) {  // TTS_STREAM_START
    g_tts_stream = true;
    g_tts_accept = true;
    g_tts_done = false;
    set_phase(Phase::kSpeaking);
    g_deadline = mono_ms() + 30000;
    xz_log::info("esphome: TTS 流开始，只接受本轮 106 音频");
  } else if (type == 7) {  // TTS_START 文本
    if (p == Phase::kStreaming || p == Phase::kWaitTts) set_phase(Phase::kSpeaking);
    xz_log::info("esphome: TTS 文本 %s", field_of(data, "text").substr(0, 180).c_str());
  } else if (type == 8) {  // TTS_END
    if (!g_tts_stream) xz_log::warn("esphome: 收到 URL 型 TTS_END，本版只支持 API 流式音频，忽略 URL");
  } else if (type == 99) {  // TTS_STREAM_END：等本地 Voice 队列真正排空
    if (p == Phase::kSpeaking || p == Phase::kWaitTts) {
      g_tts_accept = false;
      g_tts_done = true;
      xz_log::info("esphome: TTS 流结束，已收 %zu 字节，等 Voice 播完", g_tts_bytes);
    }
  }
  (void)g_turn_had_speech;
}

api::ApiServer::Callbacks make_callbacks() {
  api::ApiServer::Callbacks cb;
  cb.on_va_response = on_va_response;
  cb.on_tts_audio = on_tts_audio;
  cb.on_va_event = on_va_event;
  cb.on_va_request = [](const api::VaRequest &req) {
    xz_log::info("esphome: HA 发起 VA start=%d（仅接受本地唤醒租约）", req.start ? 1 : 0);
  };
  cb.on_wake_words_changed = [](const std::vector<std::string> &) {
    // 本地 Web 路由是权威；不因 HA 旧配置静默禁用本地已映射词。
  };
  cb.on_announce = [](const std::string &, const std::string &, bool) {
    xz_log::warn("esphome: announce 已接收但 P2 暂未开放（需先走共享租约仲裁）");
  };
  cb.on_timer_event = [](const api::VaTimerEvent &) {};
  cb.on_button = [](uint32_t key) {
    if (key == 21) {
      xz_log::info("esphome: HA 请求本地响铃测试");
      xz_alarm::ring_test();
    } else if (key == 22) {
      if (acoustic_calib::enabled()) {
        xz_log::info("esphome: HA 请求声学校准（由Session校验Idle/无播放后执行）");
        acoustic_calib::request();
      } else {
        xz_log::warn("esphome: HA 请求声学校准但 acoustic_calib 未启用");
      }
    }
  };
  cb.on_switch_command = [](uint32_t, bool) {};
  cb.on_media_command = [](const api::MediaCommand &cmd) {
    // 写命令只在 tick/run 线程执行，经共享 xz_volume/audio_out，不维护第二套音量。
    if (cmd.has_volume) {
      int pct = static_cast<int>(cmd.volume * 100.0f + 0.5f);
      if (pct < 0) pct = 0;
      if (pct > 100) pct = 100;
      xz_volume::set(pct);
      xz_log::info("esphome: HA 设置设备主音量 %d%% -> %d%%", pct, xz_volume::get());
    }
    // HA media_player.play_media：只接网络 URL，复用 DLNA 拉流/解码/混音/duck。
    // HA 的 PLAY_MEDIA 命令号默认 0 时 protobuf 可能省略 has_command，按 PLAY 处理。
    if (cmd.has_media_url && (!cmd.has_command || cmd.command == 0)) {
      if (voice_active() || xz_sendspin::status().playing || xz_airplay::status().playing ||
          xz_bt_audio::playing()) {
        xz_log::warn("esphome: 语音或蓝牙/AirPlay/Sendspin 正在占用媒体，拒绝 HA URL 点播: %s",
                     cmd.media_url.substr(0, 96).c_str());
        return;
      }
      if (!xz_dlna::play_url(cmd.media_url, "HA 网络媒体")) {
        xz_log::warn("esphome: HA URL 点播失败（DLNA未启用/URL非法/拉流失败）");
      }
      return;
    }
    if (!cmd.has_command) return;
    switch (cmd.command) {
      case 2:  // STOP
      case 13: // TURN_OFF（当前同样只停止 Media 路）
        if (xz_dlna::stop_music("HA")) {
          xz_log::info("esphome: HA 请求停止 Media 路");
        } else {
          xz_log::info("esphome: HA 请求停止，但当前没有可停止的 DLNA/URL 媒体");
        }
        break;
      case 3:
        xz_volume::set_mute(true);
        led_policy::refresh();
        xz_log::info("esphome: HA MUTE -> 共享静音");
        break;
      case 4:
        xz_volume::set_mute(false);
        led_policy::refresh();
        xz_log::info("esphome: HA UNMUTE -> 解除共享静音");
        break;
      case 6: xz_log::info("esphome: HA VOLUME_UP -> %d%%", xz_volume::step(1)); break;
      case 7: xz_log::info("esphome: HA VOLUME_DOWN -> %d%%", xz_volume::step(-1)); break;
      default:
        xz_log::warn("esphome: HA media command %u 未声明/未实现，忽略", cmd.command);
        break;
    }
  };
  return cb;
}

// 声纹命名录入/管理由 WebUI 专属投递：每请求一个 /tmp 文件，run/tick 线程串行消费。
// HA 只保留只读状态传感器，不再暴露易造成“成员1/2”无业务含义的录入按钮。
void poll_voiceprint_commands(long long now) {
  static long long last_scan = 0;
  if (now - last_scan < 150) return;
  last_scan = now;
  DIR *d = ::opendir("/tmp");
  if (!d) return;
  std::vector<std::string> names;
  while (dirent *e = ::readdir(d)) {
    if (std::strncmp(e->d_name, "xiaozhi-vp.cmd.", 15) == 0) names.emplace_back(e->d_name);
  }
  ::closedir(d);
  std::sort(names.begin(), names.end());
  for (const auto &n : names) {
    const std::string path = "/tmp/" + n;
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) continue;
    char buf[512];
    const size_t got = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[got] = 0;
    std::string line(buf);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    ::unlink(path.c_str());
    std::vector<std::string> v;
    size_t p = 0;
    while (p <= line.size()) {
      const size_t q = line.find('|', p);
      const size_t end = q == std::string::npos ? line.size() : q;
      v.push_back(line.substr(p, end - p));
      if (q == std::string::npos) break;
      p = q + 1;
    }
    if (v.empty()) continue;
    if (v[0] == "enroll" && v.size() >= 2) {
      if (voiceprint::begin_enroll(v[1])) {
        xz_log::info("voiceprint/web: 开始录入命名声纹 [%s]（请清晰说话数秒）", v[1].c_str());
      } else {
        xz_log::warn("voiceprint/web: 录入 [%s] 被拒绝: %s", v[1].c_str(),
                     voiceprint::status_text().c_str());
      }
    } else if (v[0] == "test") {
      if (voiceprint::begin_test()) xz_log::info("voiceprint/web: 开始试识别（请说话数秒）");
      else xz_log::warn("voiceprint/web: 试识别被拒绝: %s", voiceprint::status_text().c_str());
    } else if (v[0] == "delete" && v.size() >= 2) {
      if (voiceprint::delete_speaker(v[1])) xz_log::info("voiceprint/web: 已删除 [%s]", v[1].c_str());
      else xz_log::warn("voiceprint/web: 删除被拒绝: %s", voiceprint::status_text().c_str());
    } else if (v[0] == "rename" && v.size() >= 3) {
      if (voiceprint::rename_speaker(v[1], v[2])) {
        xz_log::info("voiceprint/web: 已重命名 [%s] -> [%s]", v[1].c_str(), v[2].c_str());
      } else {
        xz_log::warn("voiceprint/web: 重命名被拒绝: %s", voiceprint::status_text().c_str());
      }
    } else if (v[0] == "clear") {
      if (voiceprint::clear_all()) xz_log::info("voiceprint/web: 已清空声纹库");
      else xz_log::warn("voiceprint/web: 清空被拒绝: %s", voiceprint::status_text().c_str());
    }
  }
}

}  // namespace

const char *phase_name(Phase p) {
  switch (p) {
    case Phase::kIdle: return "idle";
    case Phase::kWaitingResponse: return "waiting_response";
    case Phase::kStreaming: return "streaming";
    case Phase::kSpeaking: return "speaking";
    case Phase::kWaitTts: return "wait_tts";
    case Phase::kError: return "error";
  }
  return "?";
}

bool start(const xz_config::Config &cfg, const std::string &version, std::string *err) {
  stop();
  if (cfg.esphome == 0) {
    g_configured.store(false);
    g_reason = "disabled";
    return true;
  }
  g_configured.store(true);
  g_esp_py.clear();
  g_xz_py.clear();
  const wake_words::LoadResult ww = wake_words::load(cfg.wake_words_file);
  for (const auto &e : ww.words) {
    if (e.name == cfg.esphome_wake_word) g_esp_py = wake_words::normalize(e.pinyin);
    if (e.name == cfg.xiaozhi_wake_word) g_xz_py = wake_words::normalize(e.pinyin);
  }
  if (g_esp_py.empty()) {
    xz_log::warn("esphome: wake_words.conf 找不到 ESPHome 词「%s」，该词不会路由",
                 cfg.esphome_wake_word.c_str());
  }
  const std::string mac = xz_config::read_wlan_mac();
  if (mac.empty()) {
    g_reason = "no_mac";
    if (err) *err = "esphome: 无法读取 wlan0 MAC，未启动（不会冒用其他设备身份）";
    xz_log::warn("%s", err ? err->c_str() : "esphome start failed");
    return false;
  }
  const std::string tail = hex_tail(mac);
  const std::string name = cfg.esphome_name.empty() ? ("dingdong-mini2-" + tail) : cfg.esphome_name;
  const std::string friendly =
      cfg.esphome_friendly_name.empty() ? ("叮咚 mini2 小智 " + tail) : cfg.esphome_friendly_name;

  auto srv = std::make_unique<api::ApiServer>();
  api::DeviceIdentity id;
  id.name = name;
  id.friendly_name = friendly;
  id.mac = mac;
  id.esphome_version = "2025.1.0";  // 参考实现实测协议集；applications version 在 compilation_time
  id.compilation_time = version;
  id.model = "dingdong-mini2";
  id.manufacturer = "Dingdong";
  // P2 声明已验证的本地唤醒 + TCP API audio；announce/timers 尚未接共享仲裁，不宣告。
  id.va_feature_flags = api::VA_FEATURE_VOICE_ASSISTANT | api::VA_FEATURE_SPEAKER |
                        api::VA_FEATURE_API_AUDIO;
  // P3 起步：只暴露真实、只读的诊断实体；写实体必须等共享 CommandBus 接入后才声明。
  srv->add_sensor(11, "uptime", "运行时长", "mdi:clock-outline", "h", "", 1, 1, 0.05f);
  srv->add_sensor(12, "volume", "设备主音量", "mdi:volume-high", "%", "", 0, 1, 0.5f);
  srv->add_text_sensor(13, "esphome_phase", "ESPHome 语音阶段", "mdi:state-machine");
  srv->add_text_sensor(14, "alarms", "本地闹钟计划", "mdi:alarm-multiple");
  srv->add_button(21, "alarm_test", "本地响铃测试", "mdi:bell-ring", "alarm_test");
  srv->add_text_sensor(46, "current_speaker", "当前说话人", "mdi:account-voice");
  srv->add_text_sensor(47, "voiceprint_status", "声纹状态", "mdi:account-check");
  srv->set_text_sensor_value(47, voiceprint::status_text());
  if (acoustic_calib::enabled()) {
    srv->add_button(22, "acoustic_calibrate", "声学校准", "mdi:tune-vertical",
                    "acoustic_calibrate");
    srv->add_text_sensor(48, "acoustic_calib_status", "校准状态", "mdi:tune");
    srv->set_text_sensor_value(48, acoustic_calib::status_text());
  }
  // 只声明已接入共享音量的能力：VOLUME_SET(4)|VOLUME_MUTE(8)。不声明播放/暂停/点播，
  // 避免暴露尚未连到统一 MediaRouter 的按钮。
  // PLAY_MEDIA(512) 与 STOP(4096) 已接共享 DLNA Media 路；不声明 PAUSE/PLAY/TURN_OFF。
  srv->add_media_player(1, "media_player", "叮咚 mini2 主音量", 4u | 8u | 512u | 4096u, {"wav"});
  srv->set_media_volume_hint(static_cast<float>(xz_volume::get()) / 100.0f);
  // HA的sendspin/pairing_token查询此前永远not_ready：启动时把真实配对码交给API。
  // 与Web同理，仅在Sendspin启用时取（必要时首次生成）；关闭功能不碰凭据文件。
  if (cfg.sendspin != 0) srv->set_sendspin_token(xz_sendspin::pairing_token());
  srv->set_callbacks(make_callbacks());

  // 基础蓝牙代理（可选、默认关）：只被动扫描并上报原始广播，不宣告主动连接。
  // 配置在 API 开始接受连接前就绪，确保 device_info/capabilities 的 flags 正确。
  ble_proxy::Config bt_cfg;
  bt_cfg.enabled = cfg.bt_proxy != 0;
  bt_cfg.scan_mode = 0;
  bt_cfg.batch_ms = 200;
  bt_cfg.max_batch = 10;
  bt_cfg.max_per_sec = 100;
  bt_cfg.scan_interval_ms = 0;
  bt_cfg.scan_window_ms = 0;
  bt_cfg.fake_source = false;
  ble_proxy::set_config(bt_cfg);
  ble_proxy::set_enabled(bt_cfg.enabled);
  if (bt_cfg.enabled)
    xz_log::info("esphome: 基础蓝牙代理已启用（仅被动扫描/原始广播；GATT主动连接不支持）");

  if (!srv->start(static_cast<uint16_t>(cfg.esphome_port), id)) {
    g_reason = "bind_failed";
    if (err) *err = "esphome: API 监听失败（端口 " + std::to_string(cfg.esphome_port) + "）";
    xz_log::warn("%s", err ? err->c_str() : "esphome bind failed");
    return false;
  }
  g_api = std::move(srv);
  g_name = name;
  g_reason = "ok";

  auto responder = std::make_unique<mdns::Responder>();
  mdns::Config mc;
  mc.hostname = name;
  mc.instance = friendly;
  mc.api_port = static_cast<uint16_t>(cfg.esphome_port);
  mc.version = id.esphome_version;
  mc.config_hash = mdns::MakeConfigHash(name + "|" + friendly + "|" +
                                        std::to_string(cfg.esphome_port) + "|" + version);
  mc.mac = mac;
  mc.board = "mt8167";
  mc.platform = "MT8167";
  if (!responder->start(mc)) {
    g_reason = "mdns_failed";
    xz_log::warn("esphome: mDNS 启动失败，API 仍监听从 %d（需手工地址）", cfg.esphome_port);
  } else {
    g_mdns = std::move(responder);
  }
  g_running.store(true);
  g_started_ms = mono_ms();
  g_last_mdns_ms = 0;
  refresh();
  xz_log::info("esphome: API 就绪 name=%s port=%d mdns=%d version=%s（实验功能，明文仅可信内网）",
               name.c_str(), cfg.esphome_port, g_mdns ? 1 : 0, version.c_str());
  xz_log::info("esphome: 路由 esp=%s→%s xiaozhi=%s→%s", cfg.esphome_wake_word.c_str(),
               g_esp_py.empty() ? "(missing)" : g_esp_py.c_str(),
               cfg.xiaozhi_wake_word.c_str(), g_xz_py.empty() ? "(missing)" : g_xz_py.c_str());
  return true;
}

void stop() {
  if (g_mdns) {
    g_mdns->stop();
    g_mdns.reset();
  }
  if (g_api) {
    g_api->stop();
    g_api.reset();
  }
  clear_uplink();
  g_cancel_req.store(false);
  g_start_req.store(false);
  set_phase(Phase::kIdle);
  g_cid.clear();
  g_running.store(false);
  g_mdns_running.store(false);
  g_connected.store(false);
  g_subscribed.store(false);
  g_voice_ready.store(false);
  g_last_rx_age_ms.store(-1);
  g_round_seq.store(0);
  g_round_fallback.store(false);
}

bool matches_esphome_wake(const std::string &engine_words) {
  return !g_esp_py.empty() && wake_words::phrase_match(engine_words, g_esp_py);
}

bool matches_xiaozhi_wake(const std::string &engine_words) {
  return !g_xz_py.empty() && wake_words::phrase_match(engine_words, g_xz_py);
}

bool begin_voice(const std::string &wake_phrase) {
  if (!g_api || !g_running.load()) {
    xz_log::warn("esphome: 后端未就绪，拒绝静默回落小智");
    return false;
  }
  if (xz_volume::muted()) {
    xz_log::info("esphome: 已静音，忽略唤醒");
    return false;
  }
  if (!voice_ready()) {
    xz_log::warn("esphome: HA连接已失效或订阅不新鲜（最近入站%lldms前），拒绝发起本轮",
                 g_last_rx_age_ms.load());
    return false;
  }
  if (!g_api->va_subscribed() || (g_api->va_subscribe_flags() & 4u) == 0) {
    xz_log::warn("esphome: HA 未订阅或未协商 API_AUDIO(flags=0x%x)，route unavailable",
                 g_api->va_subscribe_flags());
    return false;
  }
  if (phase_now() != Phase::kIdle) fail_round("new wake supersedes old turn", true);
  reset_turn();
  audio_out::clear(audio_out::Src::Voice);
  g_cid = "dd-fusion-" + std::to_string(++g_seq) + "-" + std::to_string(mono_ms() % 100000000);
  if (!g_api->send_va_request(g_cid, wake_phrase, true)) {
    xz_log::warn("esphome: VoiceAssistantRequest 发送失败");
    g_cid.clear();
    return false;
  }
  set_phase(Phase::kWaitingResponse);
  g_deadline = mono_ms() + 10000;
  xz_log::info("esphome: 本地唤醒命中「%s」，已请求 HA pipeline cid=%s", wake_phrase.c_str(),
               g_cid.c_str());
  return true;
}

bool wants_uplink() {
  return phase_now() == Phase::kStreaming && !xz_volume::muted();
}

void feed_uplink(const int16_t *pcm, size_t frames) {
  if (!wants_uplink() || pcm == nullptr || frames == 0) return;
  std::lock_guard<std::mutex> lk(g_up_mu);
  if (g_up.size() + frames > kUpMaxSamples) {
    const size_t drop = g_up.size() + frames - kUpMaxSamples;
    const size_t n = std::min(drop, g_up.size());
    g_up.erase(g_up.begin(), g_up.begin() + static_cast<long>(n));
  }
  g_up.insert(g_up.end(), pcm, pcm + frames);
}

void request_cancel() { g_cancel_req.store(true); }
void request_voice_start() { g_start_req.store(true); }
bool take_voice_start_request() { return g_start_req.exchange(false); }
Phase phase() { return phase_now(); }
bool voice_active() { return phase_now() != Phase::kIdle; }
bool holds_audio() {
  const Phase p = phase_now();
  return p == Phase::kWaitingResponse || p == Phase::kStreaming || p == Phase::kSpeaking ||
         p == Phase::kWaitTts;
}

void tick() {
  if (!g_api) return;
  if (g_cancel_req.exchange(false)) {
    // 静音/切换/停用：不补播、不续聊，旧轮迟到块因 phase 改变自动丢弃。
    if (phase_now() != Phase::kIdle) {
      const Phase p = phase_now();
      if (p == Phase::kStreaming) g_api->send_va_audio_end();
      if (!g_cid.empty()) g_api->send_va_stop(g_cid);
      if (p == Phase::kSpeaking || p == Phase::kWaitTts) g_api->send_va_announce_finished(false);
      audio_out::clear(audio_out::Src::Voice);
      xz_log::info("esphome: 本轮已取消（静音/切换/停用），phase=%s", phase_name(p));
      g_cid.clear();
      reset_turn();
      set_phase(Phase::kIdle);
    } else {
      clear_uplink();
    }
  }
  // poll 超时必须为 0：本函数在宿主 Session::run 的实时主循环里执行。
  g_api->loop_once(0);
  {
    const Phase np = phase_now();
    if ((np == Phase::kWaitingResponse || np == Phase::kStreaming ||
         np == Phase::kSpeaking || np == Phase::kWaitTts) &&
        !xz_net::online()) {
      // 不等待10s超时：已确认本地断网，立即结束本轮并让宿主在已播过唤醒音后补一次离线提醒。
      fail_round("网络已断开", np == Phase::kStreaming, true);
    }
  }
  if (ble_proxy::enabled()) {
    ble_proxy::tick_retry();
    g_api->flush_ble_advertisements();
  }
  const long long now = mono_ms();

  if (phase_now() == Phase::kStreaming) {
    std::vector<int16_t> chunk;
    {
      std::lock_guard<std::mutex> lk(g_up_mu);
      chunk.swap(g_up);
    }
    if (!chunk.empty()) {
      if (!g_api->send_va_audio(reinterpret_cast<const uint8_t *>(chunk.data()), chunk.size() * 2))
        fail_round("VA audio 发送失败", true);
    }
  }

  const Phase p = phase_now();
  if (p == Phase::kWaitingResponse && now > g_deadline) {
    fail_round("等 HA response 超时 10s", false, true);
  } else if (p == Phase::kStreaming && now > g_deadline) {
    // 收音硬上限：停止上行但保留 pipeline 等 TTS 自然返回。
    g_api->send_va_audio_end();
    clear_uplink();
    set_phase(Phase::kWaitTts);
    g_deadline = now + 15000;
    xz_log::warn("esphome: 上行硬顶 15s，已 audio_end，等 TTS");
  } else if ((p == Phase::kSpeaking || p == Phase::kWaitTts) && g_tts_done &&
             !audio_out::busy(audio_out::Src::Voice)) {
    xz_log::info("esphome: 本轮 TTS 播放完成（收 %zu 字节），回 idle", g_tts_bytes);
    // 120 也用于 TTS 完成（HA assist_satellite 不另发媒体/announce 在等）。
    g_api->send_va_announce_finished(true);
    g_cid.clear();
    reset_turn();
    g_round_fallback.store(false, std::memory_order_relaxed);
    g_round_seq.fetch_add(1, std::memory_order_release);
    set_phase(Phase::kIdle);
  } else if ((p == Phase::kSpeaking || p == Phase::kWaitTts) && now > g_deadline) {
    fail_round("等 TTS/播放超时", true);
  } else if (p == Phase::kError && now >= g_deadline) {
    set_phase(Phase::kIdle);
  }

  if (g_mdns && (g_last_mdns_ms == 0 || now - g_last_mdns_ms >= 80)) {
    g_mdns->loop_once();
    g_last_mdns_ms = now;
  }
  if (g_running.load()) {
    if (voiceprint::enabled()) {
      poll_voiceprint_commands(now);
      voiceprint::tick();
      std::string vps;
      if (voiceprint::take_result(&vps)) {
        xz_log::info("voiceprint: 当前说话人 -> %s", vps.c_str());
        g_api->set_text_sensor_value(46, vps);
      }
      if (voiceprint::take_status(&vps)) {
        xz_log::info("voiceprint: %s", vps.c_str());
        g_api->set_text_sensor_value(47, vps);
      }
    }
    if (acoustic_calib::enabled()) {
      std::string cstat;
      if (acoustic_calib::take_status(&cstat)) {
        xz_log::info("calib: %s", cstat.c_str());
        g_api->set_text_sensor_value(48, cstat);
      }
    }
    g_api->set_sensor_value(11, static_cast<float>(now - g_started_ms) / 3600000.0f);
    g_api->set_sensor_value(12, static_cast<float>(xz_volume::get()));
    g_api->set_text_sensor_value(13, phase_name(phase_now()));
    std::string alarms_text = xz_alarm::list_json();
    if (alarms_text != g_last_alarms_text) {
      g_api->set_text_sensor_value(14, alarms_text);
      g_last_alarms_text = alarms_text;
    }
    const int vol = xz_volume::get();
    const bool muted = xz_volume::muted();
    const bool music = xz_dlna::status().playing;
    const uint32_t ms = (audio_out::busy(audio_out::Src::Voice) || music ||
                         xz_airplay::status().playing || xz_bt_audio::playing()) ? 2u : 1u;
    if (ms != g_last_media_state || vol != g_last_media_vol || muted != g_last_media_muted) {
      g_api->set_media_player_state(ms, static_cast<float>(vol) / 100.0f, muted);
      g_last_media_state = ms;
      g_last_media_vol = vol;
      g_last_media_muted = muted;
    }
  }
  refresh();
}

void poll_local_commands() {
  if (voiceprint::enabled()) poll_voiceprint_commands(mono_ms());
}

Snapshot snapshot() {
  Snapshot s;
  s.configured = g_configured.load();
  s.running = g_running.load();
  s.mdns_running = g_mdns_running.load();
  s.connected = g_connected.load();
  s.subscribed = g_subscribed.load();
  s.va_active = phase_now() != Phase::kIdle;
  s.voice_ready = g_voice_ready.load();
  s.last_rx_age_ms = g_last_rx_age_ms.load();
  s.reason = g_reason;
  return s;
}

RoundResult last_round_result() {
  RoundResult r;
  r.seq = g_round_seq.load(std::memory_order_acquire);
  r.fallback_offline = g_round_fallback.load(std::memory_order_relaxed);
  return r;
}

bool voice_ready() { return g_voice_ready.load(); }

void set_event_sink(void (*)(void *, int, const void *), void *) {}

}  // namespace esphome
