// main_xz.cpp —— 小智客户端入口
//
// 流程：
//   加载配置 → 初始化日志/身份 → 官方 OTA（或 custom 直连）
//   未绑定 → 起激活页面 + 轮询 /activate
//   已绑定 → session.init → session.start → session.run
//
// 诊断：
//   --version / --help / --diag / --ota-test / --selftest
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>
#include <sys/statvfs.h>

#include "audio_out.h"
#include "acoustic_calib.h"
#include "xz_alarm.h"
#include "xz_airplay.h"
#include "xz_bt_audio.h"
#include "voiceprint.h"
#include "esphome_backend.h"
#include "keys.h"
#include "led.h"
#include "led_policy.h"
#include "prompt.h"
#include "xz_report.h"
#include "xz_vad.h"
#include "xz_activate_voice.h"
#include "xz_config.h"
#include "xz_dlna.h"
#include "xz_sendspin.h"
#include "xz_http.h"
#include "xz_log.h"
#include "xz_net.h"
#include "xz_opus.h"
#include "xz_ota.h"
#include "xz_proto.h"
#include "xz_aec.h"
#include "xz_session.h"
#include "xz_tls.h"
#include "xz_timesync.h"
#include "xz_volume.h"
#include "xz_ws.h"
#include "wake_words.h"
#include "build_defs.h"   // 生成的版本宏（只有引用 XZ_VERSION 的文件才 include：
                          // 改 VERSION 只重编这几个文件，不再全量）

#ifndef XZ_VERSION
#define XZ_VERSION "0.1.0"
#endif

namespace {

std::atomic<bool> g_stop{false};
xz_session::Session *g_session = nullptr;
// 按键回调里要用到播放设备；main 里从配置填一次。
std::string g_spk_dev = "hw:0,0";

// 独立媒体服务的退出保护：OTA/激活路径上的任何return也要停线程，
// 正常退出由下方显式停完媒体后disarm，保持原有停服顺序。
struct MediaServicesGuard {
  bool armed = false;
  ~MediaServicesGuard() {
    if (!armed) return;
    // 未绑定小智即可先启动ESPHome；任何早退/异常返回都必须停API/mDNS/代理线程。
    esphome::stop();
    xz_sendspin::stop();
    xz_airplay::stop();
    xz_dlna::stop();
    xz_bt_audio::stop();
  }
};

long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// 按配置的中文名在本地词表CSV里找拼音，供待激活监听区分小智/ESPHome路由词。
std::string configured_wake_phrase(const xz_config::Config &cfg, const std::string &name) {
  if (cfg.wake_words_file.empty()) return "";
  const wake_words::LoadResult ww = wake_words::load(cfg.wake_words_file);
  for (const auto &e : ww.words) {
    if (e.name == name) return wake_words::normalize(e.pinyin);
  }
  return "";
}

// 按键：整套程序共用一个监听（激活阶段也要生效），所以放在 main 层。
// 叮咚物理键：237=唤醒（由 Session::wake_by_key 统一交给 run 线程），
// 249=静音/睡眠（本地静音语义见 xz_volume.h，红灯）。
// 音量提示音：只在"没有语音在播"时响，避免打断 TTS/唤醒提示音。
// 静音期间不响（听不到，且不该有任何出声）。
void volume_prompt() {
  if (xz_volume::muted()) return;
  if (audio_out::queued_ms(audio_out::Src::Voice) > 0) return;
  prompt::play_volume(g_spk_dev.c_str());
}

void on_key(uint16_t code, bool pressed) {
  if (!pressed) return;
  if (code == keys::kVolumeUp) {
    xz_volume::step(+1);
    led_policy::show_volume(xz_volume::get());
    volume_prompt();
    xz_log::info("key: volume up -> %d", xz_volume::get());
  } else if (code == keys::kVolumeDown || code == keys::kVolumeDownAlt) {
    xz_volume::step(-1);
    led_policy::show_volume(xz_volume::get());
    volume_prompt();
    xz_log::info("key: volume down -> %d", xz_volume::get());
  } else if (code == keys::kWake) {
    // 237：与语音唤醒走同一条 on_wake 路径（提示音 → 建连 → 聆听；
    // 播放中按下则打断）。按键线程只向会话投递原子请求。
    if (g_session != nullptr) {
      g_session->wake_by_key();
      xz_log::info("key: wake -> requested");
    } else {
      xz_log::info("key: wake ignored (session not ready)");
    }
  } else if (code == keys::kMute) {
    const bool now_muted = !xz_volume::muted();
    xz_volume::set_mute(now_muted);
    if (now_muted) {
      // 静音期间"没有播放"：连队列一起清掉，不只是把音量压到 0。
      // ★ 只清 Voice/Media：Sendspin 的静音是"增益 0 静默消费"，清它的队列会
      //   破坏时间线（它的静音已由 xz_volume::set_mute → xz_sendspin::set_muted 处理）。
      audio_out::clear(audio_out::Src::Voice);
      audio_out::clear(audio_out::Src::Media);
      // 对话中静音 = 立即结束当前会话（发 goodbye + 断连），不能只静音继续收。
      if (g_session != nullptr) g_session->end_for_mute();
    }
    led_policy::refresh();
    xz_log::info("key: mute -> %s", now_muted ? "on" : "off");
  }
}

void on_signal(int) {
  g_stop = true;
  if (g_session != nullptr) g_session->request_stop();
}

void usage(const char *argv0) {
  std::printf(
      "xiaozhi %s\n"
      "用法: %s [--config PATH] [--version] [--diag] [--ota-test] [--ws-test] [--selftest]\n"
      "默认配置: /data/xiaozhi/xiaozhi.conf\n",
      XZ_VERSION, argv0);
}

int selftest() {
  int fails = 0;
  std::printf("xiaozhi selftest\n");

  std::printf("[1/4] opus available ... ");
  if (xz_opus::available()) {
    std::printf("OK\n");
  } else {
    std::printf("FAIL (%s)\n", xz_opus::last_error());
    fails++;
  }

  std::printf("[2/4] opus encode/decode ... ");
  {
    xz_opus::Encoder enc;
    xz_opus::Decoder dec;
    if (enc.init(16000, 1, 24000, 5) && dec.init(16000, 1)) {
      int16_t pcm[960];
      for (int i = 0; i < 960; i++) {
        pcm[i] = static_cast<int16_t>(8000.0 * std::sin(2.0 * 3.14159265 * 440.0 * i / 16000.0));
      }
      uint8_t opus[512];
      int n = enc.encode(pcm, 960, opus, sizeof(opus));
      int16_t out[960];
      int m = (n > 0) ? dec.decode(opus, n, out, 960) : -1;
      if (n > 0 && m == 960) {
        std::printf("OK (%d bytes)\n", n);
      } else {
        std::printf("FAIL (encode=%d decode=%d)\n", n, m);
        fails++;
      }
    } else {
      std::printf("FAIL (%s)\n", xz_opus::last_error());
      fails++;
    }
  }

  std::printf("[3/4] TLS libssl ... ");
  if (xz_tls::available()) {
    std::printf("OK\n");
  } else {
    std::printf("WARN (不可用；官方 wss 需要它)\n");
  }

  std::printf("[4/4] config ... ");
  {
    xz_config::Config cfg;
    std::string err;
    if (xz_config::load("/data/xiaozhi/xiaozhi.conf", &cfg, &err)) {
      std::printf("OK (%s, %zu wake words)\n",
                  cfg.server_mode.c_str(), cfg.wake_words.size());
    } else {
      std::printf("FAIL (%s)\n", err.c_str());
      fails++;
    }
  }

  std::printf("结果: %d 项失败\n", fails);
  return fails == 0 ? 0 : 1;
}

int diag(const xz_config::Config &cfg) {
  std::printf("xiaozhi diag\n");
  std::printf("version        : %s\n", XZ_VERSION);
  std::printf("server_mode    : %s\n", cfg.server_mode.c_str());
  std::printf("ota_url        : %s\n", cfg.ota_url.c_str());
  std::printf("ws_url         : %s\n", cfg.ws_url.empty() ? "(由 OTA 下发)" : cfg.ws_url.c_str());
  std::printf("protocol       : v%d\n", cfg.protocol_version);
  std::printf("mic/spk        : %s / %s\n", cfg.mic_dev.c_str(), cfg.spk_dev.c_str());
  std::printf("wake words     :");
  for (size_t i = 0; i < cfg.wake_words.size(); i++) {
    std::printf(" %s(%.2f)", cfg.wake_words[i].c_str(),
                i < cfg.wake_thresh.size() ? cfg.wake_thresh[i] : 0.0f);
  }
  std::printf("\n");
  std::printf("连续对话       : %s (窗口 %d ms)\n", cfg.continuous ? "开" : "关",
              cfg.continuous_timeout);
  std::printf("opus           : %s\n", xz_opus::available() ? "OK" : "MISSING");
  std::printf("tls            : %s\n", xz_tls::available() ? "OK" : "MISSING");
  std::printf("device mac     : %s\n",
              xz_config::read_wlan_mac().empty() ? "(none)" : xz_config::read_wlan_mac().c_str());
  return 0;
}

// --ws-test：单独验证 wss 连接 + hello 交换，不碰 ALSA/按键。
// 未绑定设备也能跑：官方 OTA 同样下发 websocket.url（token 为 test-token），
// 用它可以把「TLS/Upgrade/hello」与「激活」两件事分开定位。
int ws_test(const xz_config::Config &cfg) {
  std::string url = cfg.ws_url;
  std::string token = cfg.ws_token;
  int proto_ver = cfg.protocol_version;

  if (cfg.server_mode == "official") {
    std::string err;
    if (!xz_ota::init(cfg, &err)) {
      std::printf("ota init failed: %s\n", err.c_str());
      return 1;
    }
    xz_ota::OtaResult r = xz_ota::query(cfg);
    if (!r.ws_url.empty()) {
      url = r.ws_url;
      token = r.ws_token;
      proto_ver = r.ws_version;
    }
    if (!r.activation_code.empty()) {
      std::printf("注意: 设备未绑定，激活码 %s（本次只验证协议层）\n",
                  r.activation_code.c_str());
    }
  }
  if (url.empty()) {
    std::printf("没有可用 ws_url\n");
    return 1;
  }

  bool tls = false;
  std::string host, path, err;
  int port = 0;
  // xz_http::parse_url 已支持 ws/wss（与 http/https 同语义，默认端口 80/443）
  if (!xz_http::parse_url(url, &tls, &host, &port, &path, &err)) {
    std::printf("URL 解析失败: %s\n", err.c_str());
    return 1;
  }
  std::printf("连接 %s://%s:%d%s (token=%s, v%d)\n", tls ? "wss" : "ws", host.c_str(), port,
              path.c_str(), token.empty() ? "(空)" : token.c_str(), proto_ver);

  std::vector<std::pair<std::string, std::string>> headers;
  headers.emplace_back("Authorization", token.empty() ? "" : ("Bearer " + token));
  headers.emplace_back("Protocol-Version", std::to_string(proto_ver));
  headers.emplace_back("Device-Id", xz_ota::device_id());
  headers.emplace_back("Client-Id", xz_ota::client_id());

  xz_ws::Client ws;
  if (!ws.connect(host.c_str(), port, path.c_str(), headers, tls, 8000)) {
    std::printf("WS 连接失败: %s\n", ws.last_error());
    return 1;
  }
  std::printf("WS 握手成功（HTTP Upgrade 通过）\n");

  xz_proto::Codec codec(proto_ver);
  const std::string hello = codec.hello(1);
  std::printf("→ %s\n", hello.c_str());
  if (!ws.send_text(hello)) {
    std::printf("hello 发送失败: %s\n", ws.last_error());
    return 1;
  }

  int opcode = 0;
  std::vector<uint8_t> payload;
  if (!ws.recv(&opcode, &payload, 10000)) {
    std::printf("等 hello 回包失败: %s (timed_out=%d)\n", ws.last_error(),
                ws.timed_out() ? 1 : 0);
    return 1;
  }
  std::string text(payload.begin(), payload.end());
  std::printf("← opcode=%d %s\n", opcode, text.c_str());

  xz_proto::Event ev;
  std::string perr;
  if (codec.parse_json(text, &ev, &perr) && ev.type == xz_proto::Event::kHello) {
    std::printf("hello 解析成功: session_id=%s 下行 %d Hz / %d ch / %d ms\n",
                ev.session_id.c_str(), ev.audio_params.sample_rate,
                ev.audio_params.channels, ev.audio_params.frame_duration);
    return 0;
  }
  std::printf("回包不是 hello（parse_err=%s）\n", perr.c_str());
  return 2;
}

int ota_test(const xz_config::Config &cfg) {
  std::string err;
  if (!xz_ota::init(cfg, &err)) {
    std::printf("init failed: %s\n", err.c_str());
    return 1;
  }
  xz_ota::OtaResult r = xz_ota::query(cfg);
  std::printf("result=%d http=%d err=%s\n", static_cast<int>(r.result), r.http_status,
              r.error.c_str());
  if (!r.ws_url.empty()) std::printf("ws_url=%s v=%d token=%s\n", r.ws_url.c_str(),
                                     r.ws_version, r.ws_token.c_str());
  if (!r.activation_code.empty()) {
    std::printf("activation code=%s challenge=%s\n", r.activation_code.c_str(),
                r.activation_challenge.c_str());
  }
  return r.result == xz_ota::Result::kOk ? 0 : 2;
}

}  // namespace

int main(int argc, char **argv) {
  // 设备上 stdout 重定向到 /tmp 日志：按行刷新，避免唤醒引擎原生日志滞留缓冲区。
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  std::string config_path = "/data/xiaozhi/xiaozhi.conf";
  bool want_selftest = false;
  bool want_diag = false;
  bool want_ota_test = false;
  bool want_ws_test = false;

  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
      config_path = argv[++i];
    } else if (std::strcmp(argv[i], "--version") == 0) {
      std::printf("xiaozhi %s\n", XZ_VERSION);
      return 0;
    } else if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
      usage(argv[0]);
      return 0;
    } else if (std::strcmp(argv[i], "--selftest") == 0) {
      want_selftest = true;
    } else if (std::strcmp(argv[i], "--diag") == 0) {
      want_diag = true;
    } else if (std::strcmp(argv[i], "--ota-test") == 0) {
      want_ota_test = true;
    } else if (std::strcmp(argv[i], "--ws-test") == 0) {
      want_ws_test = true;
    } else {
      std::fprintf(stderr, "未知参数: %s\n", argv[i]);
      usage(argv[0]);
      return 2;
    }
  }

  xz_config::Config cfg;
  // 先按默认路径开日志，保证"配置解析期"的告警也能落进日志文件（阶段 2）。
  // 解析完再按配置里的 log_file / log_max_kb 重开一次。
  xz_log::init("/data/xiaozhi/xiaozhi.log", 2048);
  std::string err;
  if (!xz_config::load(config_path.c_str(), &cfg, &err)) {
    xz_log::error("配置错误: %s", err.c_str());
    std::fprintf(stderr, "配置错误: %s\n", err.c_str());
    return 2;
  }

  xz_log::init(cfg.log_file.c_str(), static_cast<size_t>(cfg.log_max_kb));
  xz_log::info("===== xiaozhi %s start =====", XZ_VERSION);
  // 设备无 RTC，内核时钟停在 2018/2019。启动早期用纯 libc SNTP 校准；失败不阻断。
  xz_timesync::sync_if_needed();
  xz_log::info("config: %s", config_path.c_str());
  xz_alarm::init("/data/xiaozhi/alarms.conf");
  // P5：复用 X1 经典声纹（MFCC+GMM-UBM，无神经模型/额外运行时），数据仅存 /data/xiaozhi。
  {
    voiceprint::Config vc;
    vc.enabled = true;
    vc.db_path = "/data/xiaozhi/voiceprint/voiceprints.dat";
    if (!voiceprint::start(vc)) xz_log::warn("voiceprint: 启动失败，声纹功能保持关闭");
  }
  // 声学校准：上游 x1va v0.9.0 测量/JSON输出能力移植；只在Idle且无播放/静音时触发，
  // 结果仅展示，不自动修改波束/AEC参数。
  if (cfg.acoustic_calib != 0) {
    acoustic_calib::Config cc;
    cc.enabled = true;
    cc.out_path = cfg.acoustic_calib_file;
    if (acoustic_calib::start(cc))
      xz_log::info("calib: 声学校准已启用（输出 %s）", cfg.acoustic_calib_file.c_str());
    else
      xz_log::warn("calib: 启动失败，校准功能保持关闭");
  }
  // 生效配置摘要（阶段 2）：一行看清关键项，排查"改了没生效"时不用翻文件。
  xz_log::info("生效: server=%s duplex=%d aec=%d continuous=%d "
               "nospeech=%d max=%d reply_wait=%d protocol=%d log=%dKB "
               "dlna=%d port=%d dlna_duck=%.2f sendspin=%d ss_port=%d",
               cfg.server_mode.c_str(), cfg.full_duplex, cfg.aec,
               cfg.continuous, cfg.listen_nospeech_ms, cfg.listen_max_ms,
               cfg.reply_wait_ms, cfg.protocol_version, cfg.log_max_kb,
               cfg.dlna, cfg.dlna_port, static_cast<double>(cfg.dlna_duck),
               cfg.sendspin, cfg.sendspin_port);

  // 空间自检（阶段 1.5）：/data 快满时禁用诊断录音，避免把分区写死。
  // 只降级 dump，不阻止启动——录音是诊断功能，不能因为它让主程序起不来。
  {
    struct statvfs vfs {};
    if (::statvfs("/data", &vfs) == 0) {
      const unsigned long long avail =
          static_cast<unsigned long long>(vfs.f_bavail) * vfs.f_frsize;
      xz_log::info("空间: /data 可用 %llu MB", avail >> 20);
      if (avail < 10ull * 1024 * 1024) {
        xz_log::error("空间不足：/data 可用 %llu MB（<10MB），已禁用 dump_uplink",
                      avail >> 20);
        cfg.dump_uplink = 0;
      }
    }
  }

  // 信号要在激活循环之前注册：激活阶段可能停留很久，
  // 期间 Ctrl+C / systemd stop 必须能走正常退出路径。
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  // 任何socket对端RST都可能触发SIGPIPE；默认动作会杀掉整个核心，而非仅发送失败。
  std::signal(SIGPIPE, SIG_IGN);

  if (want_selftest) return selftest();
  if (want_diag) return diag(cfg);
  if (want_ota_test) return ota_test(cfg);
  if (want_ws_test) return ws_test(cfg);

  // ---- 音频 / 音量 / 按键：必须早于 OTA ----
  // X1 没有屏幕，官方激活码只能靠语音播报；同时用户要能随时按静音键。
  // 这两件事原先在 Session::init 里，而激活成功之后才走到那里 —— 来不及。
  //
  // 顺序硬约束：audio_out::start() 内部会 audio_bus::init_default()，
  // 把三路增益重置为 1.0，所以 xz_volume::init() 必须在它之后。
  if (!audio_out::start(cfg.spk_dev.c_str())) {
    xz_log::warn("audio_out 启动失败：激活播报不可用（页面/日志仍可查码）");
  }
  xz_volume::init(cfg.volume);
  g_spk_dev = cfg.spk_dev.empty() ? "hw:0,0" : cfg.spk_dev;

  // 音量提示音：独立素材（x1va 的 assets/volume.wav），不能和唤醒提示音共用。
  // 找不到就退回内置三音 —— 但那和唤醒音一样，用户会分不清。
  {
    const std::string pdir =
        cfg.prompt_dir.empty() ? "/data/xiaozhi/prompts" : cfg.prompt_dir;
    const std::string vwav = pdir + "/volume.wav";
    if (prompt::load_volume_wav(vwav.c_str())) {
      xz_log::info("prompt: 音量提示音 %s", vwav.c_str());
    } else {
      xz_log::warn("prompt: 音量提示音缺失，回退内置三音（与唤醒音相同）: %s",
                   vwav.c_str());
    }
  }

  // 激活阶段没有 Session 实例，但静音键必须能显示红灯，
  // 所以 LED 要在 main 层就初始化，并建立一次基线（待机=灭）。
  led::init();
  led_policy::init("/data/xiaozhi/led.conf");
  led_policy::set_mode(led_policy::Mode::Idle);

  bool keys_ok = keys::start(on_key);
  if (!keys_ok) {
    xz_log::warn("keys 启动失败：音量/静音键不可用");
  }

  if (!xz_ota::init(cfg, &err)) {
    xz_log::error("ota init: %s", err.c_str());
    return 1;
  }

  // ---- 官方 OTA / 激活 ----
  std::string ws_url;
  std::string ws_token;
  int ws_version = cfg.protocol_version;
  xz_session::Session session;
  bool session_inited = false;

  // ---- 独立媒体功能：不依赖小智账号绑定，也不依赖会话/HA/网络服务状态 ----
  // 只依赖本机音频输出(audio_out/audio_bus)与局域网配置；在进入OTA激活循环之前
  // 启动一次。待激活期间手机DLNA投放、Music Assistant Sendspin、AirPlay接收照常可用。
  MediaServicesGuard media_guard;
  media_guard.armed = true;
  if (!xz_dlna::start(cfg)) {
    xz_log::warn("dlna: 启动失败，音乐投送不可用（语音功能不受影响）");
  }
  if (!xz_sendspin::start(cfg, XZ_VERSION)) {
    xz_log::warn("sendspin: 启动失败（语音功能不受影响）");
  }
  if (!xz_airplay::start(cfg.dlna_duck)) {
    xz_log::warn("airplay: 统一接收路启动失败（不影响其他媒体）");
  }
  if (!xz_bt_audio::start(cfg, XZ_VERSION)) {
    xz_log::warn("bt_audio: 蓝牙音箱启动失败（不影响小智/其他媒体）");
  }
  if (cfg.server_mode == "official") {
    // 首轮联网前就上报真实进程/媒体状态，避免网络故障时WebUI继续显示上一个核心的陈旧快照。
    xz_report::Info boot_info;
    boot_info.device_id = xz_ota::device_id();
    boot_info.area = cfg.area;
    boot_info.status = "connecting";
    xz_report::start(cfg.webui_url, boot_info);
  }

  // ---- ESPHome/HA必须是独立本地功能：official尚未绑定小智也先启动API/mDNS/BLE ----
  // 旧实现只在session.start()成功后启动，导致小智未激活时HA完全发现不了设备。
  // 待机循环持续调用esphome::tick()驱动API；HA语音由待机采集线程直接喂上行。
  // 若早期启动失败（如暂时读不到MAC），正常会话启动后仍会再尝试一次。
  if (cfg.server_mode == "official" && cfg.esphome != 0) {
    std::string eerr;
    if (esphome::start(cfg, XZ_VERSION, &eerr)) {
      xz_log::info("esphome: 本地服务已独立启动（不等小智绑定/ws会话）");
    } else if (!eerr.empty()) {
      xz_log::warn("%s", eerr.c_str());
    }
  }

  // ---- 官方模式：本地唤醒监听/提示音必须在首次联网查询之前就绪 ----
  // OTA/DNS可能在网络抖动时阻塞几十秒；本地反馈不能等网络，更不能因此没有反应。
  bool voice_ok = false;
  bool wake_monitor = false;
  std::string xz_wake_py;
  std::string esp_wake_py;
  long long wake_guard_until = 0;
  bool standby_duck = false;
  // ESPHome唤醒先播本地提示音并留出尾音衰减，再向HA发VoiceAssistantRequest；
  // 不能立刻上行，否则“在呢/叮”会被HA STT当作用户说话。
  bool esp_wake_pending = false;
  wake::WakeEvent esp_wake_ev;
  std::string esp_wake_phrase;
  long long esp_wake_at = 0;
  // 已经播过“叮”并发起HA请求的轮次：只认本轮结束事件，断网/等响应超时补一次离线提醒。
  uint32_t esp_round_seen_seq = esphome::last_round_result().seq;
  bool esp_round_wait = false;
  // 离线提醒由扬声器播出后会被人声唤醒引擎再次听到；留够播放结束后的声学拖尾/调度余量，
  // 防止在没有用户再次唤醒时自触发、形成重复提醒循环。
  constexpr long long kOfflineTailMs = 2200;
  auto set_standby_duck = [&](bool on) {
    standby_duck = on;
    xz_sendspin::set_duck(on);
    xz_airplay::set_duck(on);
    xz_bt_audio::set_duck(on);
    if (on) xz_dlna::on_wake();
    else xz_dlna::on_idle();
  };
  auto play_esp_round_offline = [&](long long now, const char *why) {
    if (xz_volume::muted()) return;
    if (now < wake_guard_until || audio_out::queued_ms(audio_out::Src::Voice) > 0) {
      xz_log::info("standby: %s，已有提示音/保护窗，忽略重复离线提醒", why);
      return;
    }
    const int off_ms = prompt::offline_ms();
    if (off_ms > 0) prompt::play_offline(cfg.spk_dev.c_str());
    wake_guard_until = now + off_ms + kOfflineTailMs;
    set_standby_duck(true);
    xz_log::warn("standby: %s -> 本地补离线提醒（offline.wav %dms）", why, off_ms);
  };
  if (cfg.server_mode == "official" && (cfg.activation_voice || cfg.esphome != 0)) {
    if (cfg.activation_voice) {
      voice_ok = xz_activate_voice::init(cfg.activation_prompt_dir);
      if (!voice_ok) xz_log::warn("standby: 激活提示音素材不可用，小智只能看页面/日志");
    }
    // esphome=1 时即使关闭小智激活播报，也必须启动本地唤醒采集供HA语音使用。
    // 激活提示音素材缺失不能连带禁用HA：只要esphome开启仍启动采集/唤醒引擎。
    if (!cfg.activation_voice || voice_ok || cfg.esphome != 0) {
      std::string merr;
      if (!session.init(cfg, &err)) {
        xz_log::warn("standby: 本地唤醒监听初始化失败（%s），仅页面/日志可用", err.c_str());
      } else {
        session_inited = true;
        if (session.start_wake_monitor(&merr)) {
          wake_monitor = true;
          xz_wake_py = configured_wake_phrase(cfg, cfg.xiaozhi_wake_word);
          if (cfg.esphome != 0)
            esp_wake_py = configured_wake_phrase(cfg, cfg.esphome_wake_word);
          xz_log::info("standby: 本地唤醒监听已启动（不建立小智连接）：%s(%s) / %s(%s)",
                       cfg.xiaozhi_wake_word.c_str(), xz_wake_py.empty() ? "默认" : xz_wake_py.c_str(),
                       cfg.esphome_wake_word.c_str(), esp_wake_py.empty() ? "未配置" : esp_wake_py.c_str());
          if (prompt::offline_ms() > 0)
            xz_log::info("standby: 离线提示音 offline.wav 就绪（%d ms）", prompt::offline_ms());
          else
            xz_log::warn("standby: 缺少 prompts/offline.wav，离线提醒将无声");
        } else {
          xz_log::warn("standby: 唤醒监听启动失败（%s）", merr.c_str());
        }
      }
    }
  }

  // 待机本地服务：与是否已取得激活码无关，网络等待期间也持续运行。
  auto service_local_standby = [&](long long now) {
    led_policy::tick();
    // ESPHome API/mDNS/HA语音是独立本地服务：official未激活时也由这里驱动，
    // 与正常Session.run里调tick()语义相同（互斥：进入Session.run前待机循环已结束）。
    const bool esp_running = esphome::snapshot().running;
    if (esp_running) {
      if (xz_volume::muted() && esphome::voice_active()) esphome::request_cancel();
      esphome::tick();
    }
    {
      const esphome::RoundResult rr = esphome::last_round_result();
      if (esp_round_wait) {
        if (rr.seq != esp_round_seen_seq) {
          esp_round_seen_seq = rr.seq;
          esp_round_wait = false;
          if (rr.fallback_offline)
            play_esp_round_offline(now, "HA语音轮次中断/无响应");
        } else if (!esphome::voice_active()) {
          // 静音/切换导致取消：不补播，解除本轮等待。
          esp_round_wait = false;
        }
      } else {
        esp_round_seen_seq = rr.seq;
      }
    }
    // 本地HA一轮对话期间压低其它媒体（与正常会话duck同一套接口）。
    if (esphome::voice_active() && !standby_duck) {
      wake_guard_until = 0;
      set_standby_duck(true);
    }
    if (standby_duck && !esphome::voice_active() && now >= wake_guard_until &&
        audio_out::queued_ms(audio_out::Src::Voice) == 0) {
      set_standby_duck(false);
    }
    if (esp_wake_pending && now >= esp_wake_at) {
      esp_wake_pending = false;
      if (xz_net::online() && esphome::voice_ready() && !xz_volume::muted() &&
          session.begin_standby_esphome(esp_wake_ev, esp_wake_phrase)) {
        wake_guard_until = 0;
        esp_round_seen_seq = esphome::last_round_result().seq;
        esp_round_wait = true;
        xz_log::info("standby: 唤醒提示音结束 -> 发起HA本地语音（不依赖小智绑定）");
      } else if (!xz_volume::muted()) {
        // 提示音已经播过，这里只补离线提示，避免重复“在呢/叮”。
        play_esp_round_offline(now, !xz_net::online() ? "网络已断开"
                                                       : "HA会话不新鲜/未订阅API audio");
      }
    }
    if (acoustic_calib::enabled()) {
      acoustic_calib::tick();
      if (acoustic_calib::take_request()) {
        if (xz_volume::muted()) {
          acoustic_calib::reject("设备已静音，请先解除静音");
        } else if (esphome::voice_active() || esphome::phase() != esphome::Phase::kIdle) {
          acoustic_calib::reject("ESPHome语音正在使用");
        } else if (xz_dlna::media_playing() || xz_sendspin::playing() ||
                   xz_airplay::status().playing || xz_bt_audio::playing() ||
                   audio_out::busy(audio_out::Src::Voice)) {
          acoustic_calib::reject("正在播放媒体/提示音，请先停止");
        } else if (voiceprint::busy()) {
          acoustic_calib::reject("声纹录入/试识别进行中");
        } else if (acoustic_calib::busy()) {
          acoustic_calib::reject("校准正在进行");
        } else {
          std::vector<int16_t> sweep;
          if (!acoustic_calib::begin(&sweep)) {
            acoustic_calib::reject("校准正在进行");
          } else if (!audio_out::push_s16_mono_16k(audio_out::Src::Voice, sweep.data(),
                                                    sweep.size())) {
            acoustic_calib::abort("扫频播放入队失败");
          } else {
            xz_log::info("calib: 待激活待机声学校准开始：播放 2 秒扫频（%zu 帧）并采集原始 8ch",
                         sweep.size());
          }
        }
      }
      if (acoustic_calib::collecting() &&
          (xz_volume::muted() || esphome::voice_active() || xz_dlna::media_playing() ||
           xz_sendspin::playing() || xz_airplay::status().playing || xz_bt_audio::playing())) {
        acoustic_calib::abort("采集期间设备被静音或媒体/外部会话介入");
      }
    }
    if (!esp_running && !(acoustic_calib::enabled() && acoustic_calib::busy())) {
      esphome::poll_local_commands();
      if (voiceprint::enabled()) voiceprint::tick();
    }
    xz_alarm::tick();
  };

  // 本地唤醒反馈：have_code=false（首次联网未完成）时，小智唤醒也只能先提醒服务未连接；
  // 取得激活码后小智词才播激活码。天猫精灵始终按X1离线设定播“在呢+offline.wav”。
  auto handle_standby_wake = [&](long long now, bool have_code, const std::string &code) {
    const wake::WakeEvent ev = session.take_wake_event();
    if (!wake_monitor) return;
    if (ev.valid) {
      const bool is_esp = cfg.esphome != 0 && !esp_wake_py.empty() &&
                          wake_words::phrase_match(ev.words, esp_wake_py);
      const bool is_xz = !is_esp &&
                         (xz_wake_py.empty() || wake_words::phrase_match(ev.words, xz_wake_py));
      if (!is_xz && !is_esp) {
        xz_log::info("standby: 忽略未配置路由的唤醒 %s", ev.words.c_str());
      } else if (xz_volume::muted()) {
        xz_log::info("standby: 检测到唤醒 %s，但设备已静音，不播报", ev.words.c_str());
      } else if (now < wake_guard_until || audio_out::queued_ms(audio_out::Src::Voice) > 0) {
        xz_log::info("standby: 提示音播放中/尾音保护，忽略重复唤醒 %s", ev.words.c_str());
      } else if (is_esp && xz_net::online() && esphome::voice_ready()) {
        // 先本地回应，再等提示音+余量结束后才发HA请求；不再落入旧路径“直接上行、完全无声”。
        const int ack_ms = prompt::play_wake_esphome(cfg.spk_dev.c_str());
        const int wait_ms = ack_ms + std::max(180, prompt::guard_ms()) + 120;
        esp_wake_ev = ev;
        esp_wake_phrase = cfg.esphome_wake_word;
        esp_wake_at = now + wait_ms;
        esp_wake_pending = true;
        set_standby_duck(true);
        wake_guard_until = esp_wake_at;
        xz_log::info("standby: ESPHome唤醒命中 -> 播提示音(%dms)，%dms后发起HA本地语音",
                     ack_ms, wait_ms);
      } else if (is_esp || !have_code || !xz_net::online()) {
        const int ack_ms = is_esp ? prompt::play_wake_esphome(cfg.spk_dev.c_str())
                                  : prompt::play_wake(cfg.spk_dev.c_str());
        const int off_ms = prompt::offline_ms();
        if (off_ms > 0) prompt::play_offline(cfg.spk_dev.c_str());
        set_standby_duck(true);
        wake_guard_until = now + ack_ms + off_ms + kOfflineTailMs;
        const char *why = !xz_net::online()
                              ? "本地网络已断开"
                              : (is_esp ? "HA未运行/连接不新鲜/未订阅API audio"
                                        : "官方服务未确认待激活");
        xz_log::info("standby: %s唤醒命中 score=%.3f；%s -> 本地提醒（回应%dms + offline.wav %dms）",
                     ev.words.c_str(), ev.score, why, ack_ms, off_ms);
      } else {
        xz_volume::set(cfg.activation_voice_volume);
        xz_log::info("activation: 小智唤醒命中 word=%s score=%.3f -> 播报激活码1次",
                     ev.words.c_str(), ev.score);
        if (xz_activate_voice::play_round(code)) {
          set_standby_duck(true);
          wake_guard_until = now + xz_activate_voice::round_ms() + 800;
          xz_log::info("activation: 已播报1次激活码（本轮不再重复；再次唤醒可重播）");
        } else {
          xz_log::warn("activation: 激活码入队失败（码格式/音频异常），仅看页面/日志");
        }
      }
    }
    // Web 控制台“与HA对话”也走同一条本地入口；之前待机态没人消费这个请求。
    if (esphome::take_voice_start_request()) {
      if (xz_volume::muted()) {
        xz_log::info("standby: Web请求HA对话被拒绝：设备已静音");
      } else if (esphome::snapshot().running) {
        wake::WakeEvent wev;
        wev.valid = true;
        wev.words = "web_console";
        wev.score = 1.0f;
        wev.doa_valid = dsp::normalize_doa(cfg.doa_fallback, &wev.doa);
        if (session.begin_standby_esphome(wev, cfg.esphome_wake_word)) {
          set_standby_duck(true);
          wake_guard_until = 0;
          xz_log::info("standby: Web控制台请求 -> HA本地语音（不依赖小智绑定）");
        } else {
          xz_log::warn("standby: Web请求HA对话失败（HA未连接/未订阅/未启用API audio）");
        }
      }
    }
  };

  // 首次/重试OTA查询也在后台跑，主循环持续处理本地唤醒和闹钟等独立能力。
  auto wait_ota_query = [&]() -> xz_ota::OtaResult {
    std::mutex qmu;
    xz_ota::OtaResult qresult;
    std::atomic<int> qstate{1};
    std::thread qthread([&]() {
      xz_ota::OtaResult x = xz_ota::query(cfg);
      {
        std::lock_guard<std::mutex> lk(qmu);
        qresult = x;
      }
      qstate.store(2);
    });
    while (!g_stop.load() && qstate.load() != 2) {
      const long long now = now_ms();
      service_local_standby(now);
      handle_standby_wake(now, false, "");
      usleep(100000);
    }
    if (qthread.joinable()) qthread.join();
    std::lock_guard<std::mutex> lk(qmu);
    return qresult;
  };

  if (cfg.server_mode == "official") {
    int retry = 0;
    while (!g_stop.load()) {
      xz_ota::OtaResult r = wait_ota_query();
      if (g_stop.load()) break;

      if (r.result == xz_ota::Result::kOk) {
        ws_url = r.ws_url;
        ws_token = r.ws_token;
        ws_version = r.ws_version;
        // 官方逻辑：二进制协议版本听 OTA 的（websocket.version）。
        // 配置里显式写了别的版本时按配置走 —— 这是为了验证 v2 + 服务端 AEC 的实验项，
        // 必须打日志说明偏离，否则以后排查会被"配置不生效"坑住。
        if (cfg.protocol_version != r.ws_version) {
          xz_log::warn("ota: OTA 下发 version=%d，按配置强制 %d（实验项，服务端可能不接受）",
                       r.ws_version, cfg.protocol_version);
          ws_version = cfg.protocol_version;
        }
        if (wake_monitor) {
          session.stop_wake_monitor();
          (void)session.take_wake_event();
          wake_monitor = false;
          xz_log::info("standby: 云端会话就绪，停止待机唤醒监听");
        }
        break;
      }
      if (r.result == xz_ota::Result::kFatal) {
        xz_log::error("ota fatal: %s", r.error.c_str());
        return 1;
      }
      if (r.result == xz_ota::Result::kActivation) {
        xz_report::Info info;
        info.device_id = xz_ota::device_id();
        info.area = cfg.area;
        info.code = r.activation_code;
        info.status = "waiting";
        info.message = r.activation_message;
        xz_report::start(cfg.webui_url, info);
        xz_log::info("ACTIVATION CODE: %s", r.activation_code.c_str());
        if (!cfg.webui_url.empty()) {
          xz_log::info("activation: 激活码已上报到 %s/（手机浏览器打开即可看到）",
                       cfg.webui_url.c_str());
        }

        xz_log::info("activation: 已取得激活码，保持静默待机；仅小智唤醒后播报1次激活码");
        bool activated = false;
        // 只有官方近期确实响应并确认待激活时才允许播码；断网/云端不可达时走本地断网提醒。
        constexpr long long kCloudFreshMs = 12000;
        long long cloud_ok_until = now_ms() + kCloudFreshMs;
        long long last_poll_warn = 0;
        long long next_poll = now_ms() + 3000;
        // 激活轮询走后台线程：xz_ota::activate()是同步HTTP，网络抖动/同MAC冲突时
        // 可能阻塞数秒；绝不能让它卡住本地唤醒监听与提示音调度。
        std::mutex poll_mu;
        xz_ota::OtaResult poll_result;
        std::atomic<int> poll_state{0};  // 0=可发起 1=后台请求中 2=结果待主循环处理
        std::thread poll_thread;
        while (!g_stop.load()) {
          const long long now = now_ms();
          // 独立本地功能与真实唤醒提示统一由待机服务处理（小智播激活码，其余按X1离线提醒）。
          service_local_standby(now);
          handle_standby_wake(now, now < cloud_ok_until, r.activation_code);

          if (poll_state.load() == 2) {
            if (poll_thread.joinable()) poll_thread.join();
            xz_ota::OtaResult a;
            {
              std::lock_guard<std::mutex> lk(poll_mu);
              a = poll_result;
            }
            poll_state.store(0);
            if (a.result == xz_ota::Result::kOk) {
              activated = true;
              info.status = "activated";
              info.code.clear();
              xz_report::update(info);
              xz_log::info("activation: 绑定成功");
              break;
            }
            if (a.result == xz_ota::Result::kFatal) {
              xz_log::error("activate fatal: %s", a.error.c_str());
              break;
            }
            if (a.result == xz_ota::Result::kActivation && a.pending) {
              cloud_ok_until = now + kCloudFreshMs;
            } else if (a.result == xz_ota::Result::kRetry) {
              cloud_ok_until = 0;
              if (now - last_poll_warn >= 30000) {
                last_poll_warn = now;
                xz_log::warn("activation: 官方轮询失败（HTTP %d）：%s；暂停激活码播报",
                             a.http_status, a.error.c_str());
              }
            }
            // 202 继续等；失败期间保留原激活码供网络恢复后的下一次官方确认，不用于离线播报。
            next_poll = now + 3000;
          } else if (now >= next_poll && poll_state.load() == 0) {
            next_poll = now + 3000;
            poll_state.store(1);
            poll_thread = std::thread([&, challenge = r.activation_challenge]() {
              xz_ota::OtaResult a = xz_ota::activate(cfg, challenge);
              {
                std::lock_guard<std::mutex> lk(poll_mu);
                poll_result = a;
              }
              poll_state.store(2);
            });
          }
          usleep(100000);  // 100ms 粒度：OTA轮询/唤醒事件消费足够，CPU可忽略
        }

        if (wake_monitor) {
          session.stop_wake_monitor();
          // 丢弃监听线程退出前最后一刻的回调，绑定后的正常会话不能被旧事件立即唤醒。
          (void)session.take_wake_event();
          wake_monitor = false;
          xz_log::info("activation: 唤醒监听已停止");
        }
        if (poll_thread.joinable()) poll_thread.join();
        if (activated) {
          if (voice_ok) {
            xz_activate_voice::play_done();
            // 等"绑定成功"播完（上限 4s），别被会话启动提示音打断
            for (int i = 0; i < 40 && audio_out::queued_ms(audio_out::Src::Voice) > 0; i++) {
              usleep(100000);
            }
          }
          if (standby_duck) set_standby_duck(false);
          retry = 0;
          continue;  // 重新 query 拿 websocket
        }
        if (standby_duck) set_standby_duck(false);
        break;
      }

      // kRetry
      retry++;
      xz_log::warn("ota retry %d: %s", retry, r.error.c_str());
      if (retry >= 10) {
        // 无网络不是进程故障：保留本地唤醒/断网提醒/闹钟等离线能力，继续10秒退避重试。
        // 旧行为退出后靠看门狗拉起，离线时每约100秒出现重启/服务空窗。
        xz_log::warn("ota 连续失败 10 次：继续每10秒重试，保持本地离线服务");
        retry = 0;
      }
      // 重试退避期间仍服务本地唤醒/闹钟/声纹/校准，不再用阻塞sleep。
      for (int i = 0; i < 100 && !g_stop.load(); ++i) {
        const long long now = now_ms();
        service_local_standby(now);
        handle_standby_wake(now, false, "");
        usleep(100000);
      }
    }
  } else {
    ws_url = cfg.ws_url;
    ws_token = cfg.ws_token;
    ws_version = cfg.protocol_version;
  }

  if (g_stop.load()) return 0;
  if (ws_url.empty()) {
    xz_log::error("没有可用的 ws_url");
    return 1;
  }

  // ---- AEC（可选）：模型缺失就降级为不启用，不影响其它功能 ----
  // server_aec=1 时本地 AEC 必须不跑：两边都做会把近端语音削两遍。
  if (cfg.server_aec != 0) {
    xz_log::info("aec: 服务端 AEC 模式（本地 DTLN 不加载，上行发 AEC 前信号）");
    if (cfg.aec != 0) {
      xz_log::warn("aec: server_aec=1 时忽略 aec=1（两种模式互斥）");
    }
    if (cfg.protocol_version != 2) {
      xz_log::warn("aec: server_aec=1 需要 protocol_version=2，当前 %d —— 服务端无法对齐参考",
                   cfg.protocol_version);
    }
  } else if (cfg.aec != 0) {
    if (!aec::init(cfg.aec_model1.c_str(), cfg.aec_model2.c_str())) {
      xz_log::warn("aec: 初始化失败，按关闭处理（检查 %s / %s）",
                   cfg.aec_model1.c_str(), cfg.aec_model2.c_str());
    } else {
      xz_log::info("aec: 已启用（仅在播放时运行）");
    }
  }

  // ---- 厂家 VAD（可选）：只用于"有人开口"判定，不影响上传与打断 ----
  if (cfg.vad_vendor != 0) {
    if (!xz_vad::init(cfg.vad_lib, cfg.vad_model)) {
      xz_log::warn("vad: 初始化失败，回退到 rms 阈值检测");
    }
  }

  // ---- 模式 3（半双工 + 本地人声打断）的组合校验 ----
  // 这两种错配不会崩，但行为与预期不符，必须说出来，否则排查时会被"配置没生效"坑住。
  if (cfg.interrupt_vad != 0 && cfg.vad_vendor == 0) {
    xz_log::warn("interrupt: interrupt_vad=1 但 vad_vendor=0，VAD 未加载，按 rms 判据打断");
  }
  if (cfg.interrupt_voice != 0 && cfg.aec == 0) {
    xz_log::warn("interrupt: interrupt_voice=1 但 aec=0，ratio 恒为 -1，判据退化为纯能量，易误触发");
  }
  if (cfg.interrupt_voice != 0) {
    xz_log::info("interrupt: 本地人声打断已启用（frames=%d cooldown=%dms vad=%d）",
                 cfg.interrupt_frames, cfg.interrupt_cooldown_ms, cfg.interrupt_vad);
  }

  // ---- 会话 ----
  g_session = &session;

  // 待激活阶段已经为本地唤醒监听初始化过同一实例，直接复用其唤醒引擎。
  if (!session_inited && !session.init(cfg, &err)) {
    xz_log::error("session init: %s", err.c_str());
    session.stop();
    return 1;
  }
  if (!session.start(ws_url, ws_token, ws_version, xz_ota::device_id(),
                     xz_ota::client_id(), &err)) {
    xz_log::error("session start: %s", err.c_str());
    session.stop();
    return 1;
  }

  // ---- 融合后端：ESPHome 原生 API（显式 esphome=1；失败只降级自身，不影响小智）----
  {
    std::string eerr;
    // official已在待机前独立启动并持续运行：保留同一连接/实体身份，不要重绑或短暂下线。
    // 若早期启动失败，这里再重试一次；custom模式首次也在此启动。
    if (!esphome::snapshot().running &&
        !esphome::start(cfg, XZ_VERSION, &eerr) && !eerr.empty()) {
      xz_log::warn("%s", eerr.c_str());
    }
  }

  // 状态上报：每秒把快照 POST 给 x1-webui（webui_url 为空则关闭）。
  // 已激活的设备此前不会走激活分支，这里无条件拉起；start 内部对已运行只做 update。
  {
    xz_report::Info info;
    info.device_id = xz_ota::device_id();
    info.area = cfg.area;
    info.status = "activated";
    info.server = ws_url;
    xz_report::start(cfg.webui_url, info);
    xz_report::attach(&session);
  }

  session.run();
  // 先停上报再停会话：否则上报线程可能拿到正在析构的 session
  xz_report::stop();
  // ESPHome API/mDNS 是本进程内资源，必须在宿主退出前停止；不参与小智状态机。
  esphome::stop();
  // Sendspin/DLNA 要在 session 之前停：duck 逻辑会动 audio_bus 增益，而 audio_out 还活着
  xz_sendspin::stop();
  xz_airplay::stop();
  xz_dlna::stop();
  xz_bt_audio::stop();
  media_guard.armed = false;
  session.stop();
  if (acoustic_calib::enabled()) acoustic_calib::stop();
  if (voiceprint::enabled()) voiceprint::stop();
  xz_vad::close();
  g_session = nullptr;
  if (keys_ok) keys::stop();
  xz_log::info("===== xiaozhi exit =====");
  xz_log::close();
  return 0;
}
