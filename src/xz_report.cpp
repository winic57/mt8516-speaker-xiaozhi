#include "xz_report.h"

#include "xz_dlna.h"
#include "xz_alarm.h"
#include "xz_airplay.h"
#include "xz_bt_audio.h"
#include "voiceprint.h"
#include "xz_http.h"
#include "xz_log.h"
#include "xz_sendspin.h"
#include "acoustic_calib.h"
#include "esphome_backend.h"
#include "led_policy.h"
#include "xz_session.h"
#include "xz_volume.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>

namespace xz_report {
namespace {

std::atomic<bool> g_run{false};
std::thread g_thread;
std::mutex g_mu;
Info g_info;
xz_session::Session *g_session = nullptr;
std::string g_url;  // 完整地址：http://127.0.0.1:8080/api/report

std::string json_esc(const std::string &s) {
  std::string o;
  o.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) {
          char b[8];
          std::snprintf(b, sizeof(b), "\\u%04x", c);
          o += b;
        } else {
          o += static_cast<char>(c);
        }
    }
  }
  return o;
}

// 按字节截断，但不切断 UTF-8 多字节字符（否则 JSON 里会出现非法字节）
std::string clip_utf8(const std::string &s, size_t max_bytes) {
  if (s.size() <= max_bytes) return s;
  size_t n = max_bytes;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
  return s.substr(0, n);
}

std::string build_json() {
  xz_session::Session::Status st;
  xz_session::Session *s = nullptr;
  Info info;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    info = g_info;
    s = g_session;
  }
  // 快照在锁外取：snapshot 内部有自己的锁，避免嵌套
  if (s != nullptr) s->snapshot(&st);

  const int vol = xz_volume::get();
  const bool muted = xz_volume::muted();

  // 全部用 std::string 拼：ASR 文本长度不可控，定长 buffer + snprintf 会把
  // 字符串截在中间，产生非法 JSON，webui 会整条丢弃
  std::string j;
  j.reserve(768);
  j += "{\"state\":\"";
  j += json_esc(st.state);
  j += "\",\"uploading\":";
  j += st.uploading ? "true" : "false";
  j += ",\"net\":";
  j += st.net_connected ? "true" : "false";
  j += ",\"session_id\":\"";
  j += json_esc(clip_utf8(st.session_id, 64));
  j += "\",\"volume\":";
  j += std::to_string(vol);
  j += ",\"muted\":";
  j += muted ? "true" : "false";
  j += ",\"uptime_s\":";
  j += std::to_string(st.uptime_s);
  j += ",\"last_stt\":\"";
  j += json_esc(clip_utf8(st.last_stt, 300));
  j += "\",\"last_tts\":\"";
  j += json_esc(clip_utf8(st.last_tts, 300));
  j += "\",\"aec\":{\"erle_db\":";

  char num[48];
  std::snprintf(num, sizeof(num), "%.1f", static_cast<double>(st.erle_db));
  j += num;
  j += ",\"resets\":";
  j += std::to_string(st.resets);
  j += ",\"uplink_frames\":";
  j += std::to_string(st.uplink_frames);
  j += ",\"blocks\":" + std::to_string(st.aec_blocks);
  j += ",\"avg_us\":" + std::to_string(st.aec_avg_us);
  j += ",\"p95_us\":" + std::to_string(st.aec_p95_us);
  j += ",\"max_us\":" + std::to_string(st.aec_max_us);
  j += ",\"over4ms\":" + std::to_string(st.aec_over4ms);
  j += ",\"over6ms\":" + std::to_string(st.aec_over6ms);
  j += ",\"over8ms\":" + std::to_string(st.aec_over8ms);
  j += ",\"nn_runs\":" + std::to_string(st.aec_nn_runs);
  j += ",\"nn_skips\":" + std::to_string(st.aec_nn_skips);
  j += ",\"nn_fail\":" + std::to_string(st.aec_nn_fail);
  j += "},";

  // ---- DLNA 投放状态（webui 只缓存不解析，做状态卡时直接可用）----
  // xz_dlna::status() 内部拿 dlna_state 锁；这里在 g_mu 之外调用，不嵌套。
  {
    const xz_dlna::Status d = xz_dlna::status();
    j += "\"dlna\":{\"enabled\":";
    j += d.running ? "true" : "false";
    j += ",\"playing\":";
    j += d.playing ? "true" : "false";
    j += ",\"ducking\":";
    j += d.ducking ? "true" : "false";
    j += ",\"state\":\"";
    j += json_esc(d.transport_state);
    j += "\",\"title\":\"";
    j += json_esc(clip_utf8(d.title, 120));
    j += "\",\"codec\":\"";
    j += json_esc(d.codec);
    j += "\",\"pos_ms\":";
    j += std::to_string(d.position_ms);
    j += ",\"dur_ms\":";
    j += std::to_string(d.duration_ms);
    j += ",\"client_volume\":";
    j += std::to_string(xz_dlna::client_volume());
    j += ",\"last_error\":\"";
    j += json_esc(clip_utf8(d.last_error, 120));
    j += "\"}";
  }
  // ---- Sendspin（Music Assistant 推流）：状态 + 配对码（webui 状态区展示）----
  // 只在功能启用时才取配对码：pairing_token() 首次会写凭据文件，关着功能时不该落盘。
  {
    const xz_sendspin::Status ss = xz_sendspin::status();
    j += ",\"sendspin\":{\"enabled\":";
    j += ss.enabled ? "true" : "false";
    j += ",\"running\":";
    j += ss.running ? "true" : "false";
    j += ",\"connected\":";
    j += ss.connected ? "true" : "false";
    j += ",\"playing\":";
    j += ss.playing ? "true" : "false";
    j += ",\"server\":\"";
    j += json_esc(clip_utf8(ss.server, 80));
    j += "\",\"name\":\"";
    j += json_esc(clip_utf8(ss.name, 80));
    j += "\",\"buffer_ms\":";
    j += std::to_string(ss.buffer_ms);
    j += ",\"frames\":";
    j += std::to_string(ss.frames);
    j += ",\"streams\":";
    j += std::to_string(ss.streams);
    j += ",\"gaps\":";
    j += std::to_string(ss.gaps);
    j += ",\"clock_rtt_ms\":";
    j += std::to_string(ss.clock_rtt_ms);
    j += ",\"last_error\":\"";
    j += json_esc(clip_utf8(ss.last_error, 120));
    // 可信局域网部署需要Web控制台能直接显示配对码（此前UI永远显示“—”，功能断线）。
    // 仅当Sendspin实际启用时读取；pairing_token()首次调用才落盘，关闭时不生成。
    j += "\",\"pairing_token\":\"";
    j += ss.enabled ? json_esc(xz_sendspin::pairing_token()) : "";
    j += "\"}";
  }
  // ---- AirPlay2 统一音频接收路（仅统计，不暴露凭据）----
  {
    const xz_airplay::Status ap = xz_airplay::status();
    j += ",\"airplay\":{\"running\":" + std::string(ap.running ? "true" : "false") +
         ",\"playing\":" + (ap.playing ? "true" : "false") +
         ",\"ducking\":" + (ap.ducking ? "true" : "false") +
         ",\"buffer_ms\":" + std::to_string(ap.buffer_ms) +
         ",\"frames\":" + std::to_string(ap.frames) +
         ",\"pushes\":" + std::to_string(ap.pushes) +
         ",\"received_frames\":" + std::to_string(ap.received_frames) +
         ",\"silent_frames\":" + std::to_string(ap.silent_frames) +
         ",\"last_error\":\"" + json_esc(clip_utf8(ap.last_error, 120)) + "\"}";
  }
  // ---- 蓝牙音箱A2DP SINK：助手/桥接FIFO/总线状态（不含手机地址等隐私）----
  {
    const xz_bt_audio::Status bt = xz_bt_audio::status();
    j += ",\"bt_audio\":{\"enabled\":" + std::string(bt.enabled ? "true" : "false") +
         ",\"running\":" + (bt.running ? "true" : "false") +
         ",\"playing\":" + (bt.playing ? "true" : "false") +
         ",\"ducking\":" + (bt.ducking ? "true" : "false") +
         ",\"pid\":" + std::to_string(bt.pid) +
         ",\"frames\":" + std::to_string(bt.frames) +
         ",\"pushes\":" + std::to_string(bt.pushes) +
         ",\"received_frames\":" + std::to_string(bt.received_frames) +
         ",\"silent_frames\":" + std::to_string(bt.silent_frames) +
         ",\"restarts\":" + std::to_string(bt.restarts) +
         ",\"buffer_ms\":" + std::to_string(bt.buffer_ms) +
         ",\"name\":\"" + json_esc(clip_utf8(bt.name, 64)) +
         "\",\"last_error\":\"" + json_esc(clip_utf8(bt.last_error, 120)) + "\"}";
  }
  // ---- 融合后端运行态：只读快照，不暴露密钥/配置 ----
  {
    const esphome::Snapshot es = esphome::snapshot();
    j += ",\"esphome\":{\"configured\":";
    j += es.configured ? "true" : "false";
    j += ",\"running\":";
    j += es.running ? "true" : "false";
    j += ",\"mdns_running\":";
    j += es.mdns_running ? "true" : "false";
    j += ",\"connected\":";
    j += es.connected ? "true" : "false";
    j += ",\"subscribed\":";
    j += es.subscribed ? "true" : "false";
    j += ",\"va_active\":";
    j += es.va_active ? "true" : "false";
    j += ",\"voice_ready\":";
    j += es.voice_ready ? "true" : "false";
    j += ",\"last_rx_age_ms\":" + std::to_string(es.last_rx_age_ms);
    const esphome::RoundResult rr = esphome::last_round_result();
    j += ",\"round_seq\":" + std::to_string(rr.seq);
    j += ",\"round_fallback\":";
    j += rr.fallback_offline ? "true" : "false";
    j += ",\"reason\":\"";
    j += json_esc(clip_utf8(es.reason, 64));
    j += "\"}";
  }
  // ---- 设备所在区域（客厅/卧室/厨房；空 = 未设置）----
  {
    const led_policy::Status ls = led_policy::status();
    j += ",\"led\":{\"effect\":\"" + std::string(led_policy::effect_name(ls.effect)) +
         "\",\"r\":" + std::to_string(ls.r) + ",\"g\":" + std::to_string(ls.g) +
         ",\"b\":" + std::to_string(ls.b) + ",\"brightness\":" +
         std::to_string(ls.brightness) + ",\"visible\":" + (ls.visible ? "true" : "false") +
         "}";
  }
  j += ",\"alarms\":";
  j += xz_alarm::list_json();
  // ---- 声纹（仅本机/局域网控制面可见的姓名、进度与状态，不含原始音频）----
  {
    voiceprint::WebState vp;
    voiceprint::web_state(&vp);
    j += ",\"voiceprint\":{\"enabled\":";
    j += voiceprint::enabled() ? "true" : "false";
    j += ",\"busy\":" + std::string(voiceprint::busy() ? "true" : "false") +
         ",\"status\":\"" + json_esc(clip_utf8(vp.status.empty() ? voiceprint::status_text() : vp.status, 180)) +
         "\",\"speaker\":\"" + json_esc(clip_utf8(vp.current_speaker.empty() ? voiceprint::speaker_text() : vp.current_speaker, 64)) +
         "\",\"enroll_state\":" + std::to_string(vp.enroll_state) +
         ",\"enroll_name\":\"" + json_esc(clip_utf8(vp.enroll_name, 48)) +
         "\",\"progress_ms\":" + std::to_string(vp.progress_ms) +
         ",\"speech_ms\":" + std::to_string(vp.speech_ms) +
         ",\"window_ms\":" + std::to_string(vp.window_ms) +
         ",\"test_state\":" + std::to_string(vp.test_state) +
         ",\"test_name\":\"" + json_esc(clip_utf8(vp.test_name, 64)) +
         "\",\"test_msg\":\"" + json_esc(clip_utf8(vp.test_msg, 120)) +
         "\",\"test_score\":" + std::to_string(vp.test_score) +
         ",\"test_margin\":" + std::to_string(vp.test_margin) +
         ",\"speakers\":[";
    for (size_t i = 0; i < vp.speakers.size(); ++i) {
      if (i) j += ",";
      j += "{\"name\":\"" + json_esc(clip_utf8(vp.speakers[i].name, 48)) +
           "\",\"frames\":" + std::to_string(vp.speakers[i].frames) +
           ",\"seconds\":" + std::to_string(vp.speakers[i].frames / 100.0) + "}";
    }
    j += "]}";
  }
  // ---- 声学校准：仅本机测量的状态/统计，结果同时原子落盘到 /data/xiaozhi ----
  {
    const acoustic_calib::Snapshot cs = acoustic_calib::snapshot();
    char num[320];
    std::snprintf(
        num, sizeof(num),
        "\"enabled\":%s,\"busy\":%s,\"has_result\":%s,\"frames\":%d,\"active_blocks\":%d,"
        "\"corr_min\":%.4f,\"corr_max\":%.4f,\"ref_delay_samples\":%d,"
        "\"ref_delay_ms\":%.2f,\"ref_corr\":%.4f",
        cs.enabled ? "true" : "false", cs.busy ? "true" : "false",
        cs.has_result ? "true" : "false", cs.frames, cs.active_blocks, cs.corr_min, cs.corr_max,
        cs.ref_delay_samples, cs.ref_delay_ms, cs.ref_corr);
    j += ",\"calib\":{";
    j += num;
    j += ",\"status\":\"" + json_esc(clip_utf8(cs.status, 240)) + "\"";
    auto arr = [&](const char *name, const double *v, int n, const char *fmt) {
      j += ",\"";
      j += name;
      j += "\":[";
      for (int i = 0; i < n; ++i) {
        if (i) j += ",";
        char one[48];
        std::snprintf(one, sizeof(one), fmt, v[i]);
        j += one;
      }
      j += "]";
    };
    double rms[6], rel[6], lag[6], clip[6];
    for (int i = 0; i < 6; ++i) {
      rms[i] = cs.mic_rms[i];
      rel[i] = cs.mic_rel_db[i];
      lag[i] = cs.mic_lag[i];
      clip[i] = static_cast<double>(cs.clip[i]);
    }
    arr("mic_rms", rms, 6, "%.1f");
    arr("mic_rel_db", rel, 6, "%.2f");
    arr("mic_lag", lag, 6, "%.0f");
    arr("clip", clip, 6, "%.0f");
    j += "}";
  }
  j += ",\"area\":\"";
  j += json_esc(clip_utf8(info.area, 64));
  j += "\",\"activation\":{\"device_id\":\"";
  j += json_esc(info.device_id);
  j += "\",\"code\":\"";
  j += json_esc(info.code);
  j += "\",\"status\":\"";
  j += json_esc(info.status);
  j += "\",\"server\":\"";
  j += json_esc(info.server);
  j += "\",\"message\":\"";
  j += json_esc(info.message);
  j += "\"}}";
  return j;
}

// 解析 webui 在 /api/report 响应里下发的实时命令。
// 格式：{"ok":true,"cmd":{"volume":60,"mute":0}}
// 只做运行时调整（不写 conf）：持久化由 webui 的"保存"走 /api/config。
void apply_command(const std::string &body) {
  const size_t c = body.find("\"cmd\"");
  if (c == std::string::npos) return;

  // 位置 + 长度后必须紧跟数字，否则 atoi 会把 "null"/"true" 解析成 0，
  // 音量被误设成 0（静音）——宁可这条命令不生效。
  auto num_after = [&](size_t pos, size_t off) -> bool {
    const size_t i = pos + off;
    return i < body.size() && body[i] >= '0' && body[i] <= '9';
  };

  const size_t vp = body.find("\"volume\":", c);
  if (vp != std::string::npos && num_after(vp, 9)) {
    const int v = std::atoi(body.c_str() + vp + 9);
    if (v >= 0 && v <= 100) {
      xz_volume::set(v);
      xz_log::info("report: webui 设置音量 %d", v);
    }
  }
  const size_t mp = body.find("\"mute\":", c);
  if (mp != std::string::npos && num_after(mp, 7)) {
    const int m = std::atoi(body.c_str() + mp + 7);
    const bool want = m != 0;
    const bool changed = xz_volume::muted() != want;
    xz_volume::set_mute(want);
    if (changed) led_policy::refresh();  // Web静音也必须有可见红灯，解除后恢复待机灯效
    xz_log::info("report: webui 设置静音 %d", m != 0 ? 1 : 0);
  }
  const size_t ap = body.find("\"assistant\":\"", c);
  if (ap != std::string::npos) {
    const size_t b = ap + 13;
    const size_t e = body.find('"', b);
    if (e != std::string::npos) {
      const std::string who = body.substr(b, e - b);
      if (who == "esphome") {
        xz_log::info("report: webui 请求 ESPHome 后端发起一轮");
        esphome::request_voice_start();
      } else if (who == "xiaozhi" && g_session != nullptr) {
        xz_log::info("report: webui 请求小智后端唤醒一轮");
        g_session->wake_by_key();
      }
    }
  }
  const size_t cal = body.find("\"calibrate\":", c);
  if (cal != std::string::npos && num_after(cal, 12) && std::atoi(body.c_str() + cal + 12) == 1) {
    if (acoustic_calib::enabled()) {
      acoustic_calib::request();
      xz_log::info("report: webui 请求声学校准（由Session在Idle且无播放时执行）");
    } else {
      xz_log::warn("report: webui 请求声学校准但 acoustic_calib 未启用");
    }
  }
}

void loop() {
  bool last_ok = true;
  int fails = 0;

  while (g_run.load()) {
    xz_http::Request req;
    req.method = "POST";
    req.url = g_url;
    req.body = build_json();
    req.timeout_ms = 1500;
    req.headers.emplace_back("Content-Type", "application/json");

    xz_http::Response resp;
    std::string err;
    const bool ok = xz_http::perform(req, &resp, &err) && resp.status == 200;

    if (!ok) {
      ++fails;
      if (last_ok) {
        std::string why = err;
        if (why.empty()) why = "HTTP " + std::to_string(resp.status);
        xz_log::warn("report: 上报失败（%s），恢复前不再重复打日志", why.c_str());
        last_ok = false;
      }
    } else if (!last_ok) {
      xz_log::info("report: 上报恢复（此前连续失败 %d 次）", fails);
      last_ok = true;
      fails = 0;
    }
    // 上报成功时，响应体里可能带 webui 下发的实时命令
    if (ok && !resp.body.empty()) apply_command(resp.body);

    // 1 秒周期，扣掉请求耗时；分片 sleep 以便 stop() 能及时退出
    for (int i = 0; i < 10 && g_run.load(); ++i) ::usleep(100000);
  }
}

}  // namespace

bool start(const std::string &webui_url, const Info &info) {
  if (g_run.load()) {
    update(info);
    return true;
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_info = info;
  }

  if (webui_url.empty()) {
    xz_log::info("report: 未配置 webui_url，状态上报关闭");
    return false;
  }

  std::string base = webui_url;
  while (!base.empty() && base.back() == '/') base.pop_back();
  g_url = base + "/api/report";

  g_run.store(true);
  g_thread = std::thread(loop);
  xz_log::info("report: 每秒上报 %s", g_url.c_str());
  return true;
}

void update(const Info &info) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_info = info;
}

void attach(xz_session::Session *session) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_session = session;
}

void stop() {
  if (!g_run.exchange(false)) return;
  if (g_thread.joinable()) g_thread.join();
  xz_log::info("report: stopped");
}

}  // namespace xz_report
