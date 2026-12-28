#include "xz_session.h"

#include "alsa_io.h"
#include "audio_bus.h"
#include "acoustic_calib.h"
#include "xz_alarm.h"
#include "xz_airplay.h"
#include "xz_bt_audio.h"
#include "voiceprint.h"
#include "audio_out.h"
#include "esphome_backend.h"
#include "led.h"
#include "led_policy.h"
#include "prompt.h"
#include "wake_words.h"
#include "xz_aec.h"
#include "xz_dlna.h"
#include "xz_sendspin.h"
#include "xz_http.h"
#include "xz_log.h"
#include "xz_net.h"
#include "xz_status.h"
#include "xz_vad.h"
#include "xz_volume.h"

#include <chrono>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <glob.h>
#include <sched.h>
#include <sys/stat.h>
#include <unistd.h>

namespace xz_session {
namespace {
std::atomic<bool> g_notify_busy{false};  // notify 下载单飞标志


std::string find_glob(const char *pattern) {
  glob_t g{};
  std::string out;
  if (glob(pattern, 0, nullptr, &g) == 0 && g.gl_pathc > 0) {
    out = g.gl_pathv[0];
  }
  globfree(&g);
  return out;
}

}  // namespace

long long Session::now_ms() const {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string Session::state_name() const {
  switch (state_.load()) {
    case State::kBoot: return "boot";
    case State::kConnecting: return "connecting";
    case State::kIdle: return "idle";
    case State::kListening: return "listening";
    case State::kSpeaking: return "speaking";
    case State::kError: return "error";
  }
  return "unknown";
}

void Session::snapshot(Status *out) const {
  if (out == nullptr) return;
  out->state = state_name();
  out->uploading = uploading_.load();
  out->net_connected = connected_.load();
  out->uptime_s = (started_ms_ > 0) ? (now_ms() - started_ms_) / 1000 : 0;
  {
    std::lock_guard<std::mutex> lk(sid_mu_);
    out->session_id = session_id_;
  }
  {
    std::lock_guard<std::mutex> lk(text_mu_);
    out->last_stt = last_stt_;
    out->last_tts = last_tts_;
  }
  // 只读不清：不能调用 take_*，否则会把 5 秒心跳的统计偷走。
  out->erle_db = aec::peek_erle_db();
  out->resets = aec::peek_reset_count();
  out->uplink_frames = up_frames_.load();
  const aec::BlockStats bs = aec::peek_block_stats();
  out->aec_blocks = bs.blocks;
  out->aec_avg_us = bs.avg_us;
  out->aec_p95_us = bs.p95_us;
  out->aec_max_us = bs.max_us;
  out->aec_over4ms = bs.over4ms;
  out->aec_over6ms = bs.over6ms;
  out->aec_over8ms = bs.over8ms;
  out->aec_nn_runs = bs.nn_runs;
  out->aec_nn_skips = bs.nn_skips;
  out->aec_nn_fail = bs.nn_fail;
}

// ---------------- Ring ----------------

void Session::Ring::init(size_t frames) {
  std::lock_guard<std::mutex> lk(mu_);
  cap_frames_ = frames > 0 ? frames : 16000;
  buf_.assign(cap_frames_ * 8, 0);
  r_ = 0;
  count_ = 0;
  stop_ = false;
}

void Session::Ring::push(const int16_t *p, size_t frames) {
  if (p == nullptr || frames == 0) return;
  std::lock_guard<std::mutex> lk(mu_);
  if (stop_) return;
  if (frames > cap_frames_) frames = cap_frames_;
  if (count_ + frames > cap_frames_) {
    size_t drop = count_ + frames - cap_frames_;
    r_ = (r_ + drop) % cap_frames_;
    count_ -= drop;
  }
  size_t w = (r_ + count_) % cap_frames_;
  for (size_t i = 0; i < frames; i++) {
    std::memcpy(&buf_[((w + i) % cap_frames_) * 8], p + i * 8, 8 * sizeof(int16_t));
  }
  count_ += frames;
  cv_.notify_one();
}

size_t Session::Ring::pop(int16_t *p, size_t frames) {
  if (p == nullptr || frames == 0) return 0;
  std::unique_lock<std::mutex> lk(mu_);
  cv_.wait(lk, [&] { return stop_ || count_ >= frames; });
  if (stop_ || count_ < frames) return 0;
  for (size_t i = 0; i < frames; i++) {
    std::memcpy(p + i * 8, &buf_[((r_ + i) % cap_frames_) * 8], 8 * sizeof(int16_t));
  }
  r_ = (r_ + frames) % cap_frames_;
  count_ -= frames;
  return frames;
}

size_t Session::Ring::count() {
  std::lock_guard<std::mutex> lk(mu_);
  return count_;
}

void Session::Ring::clear() {
  std::lock_guard<std::mutex> lk(mu_);
  r_ = 0;
  count_ = 0;
}

void Session::Ring::stop() {
  std::lock_guard<std::mutex> lk(mu_);
  stop_ = true;
  cv_.notify_all();
}

// ---------------- init / start ----------------

bool Session::open_audio(std::string *err) {
  // audio_bus 由 audio_out::start() 内部初始化。
  // main 在激活阶段已启动过音频（语音播报需要），这里不能重复 start/init ——
  // audio_bus::init_default() 会把三路增益重置为 1.0，用户的静音状态会被清掉。
  if (!audio_out::ready()) {
    if (!audio_out::start(cfg_.spk_dev.c_str())) {
      if (err) *err = std::string("audio_out: ") + audio_out::last_error();
      return false;
    }
  }
  xz_volume::reapply();  // 音频重启后重新施加音量/静音
  led::init();

  const std::string dir = cfg_.prompt_dir;
  // 唤醒提示音：默认 <prompt_dir>/wakeup_response_5.wav（"在呢"）；
  // 配置 wake_prompt_wav 可换文件，填 none 则退回内置合成音。
  // 注意：文件缺失时 load_wav 返回 false，此时必须用内置音，
  // 否则唤醒会变成"完全没声音"，用户会以为设备坏了。
  std::string wake_wav = cfg_.wake_prompt_wav;
  if (wake_wav.empty()) wake_wav = dir + "/wakeup_response_5.wav";
  bool wake_wav_ok = false;
  if (wake_wav != "none") wake_wav_ok = prompt::load_wav(wake_wav.c_str());
  // 守卫：显式配置优先；否则有自定义音 180ms（人声拖尾），无则 0（合成音）。
  // 该规则与 x1va 0.6.3 的实现一致（main.cpp:1076）。
  const int guard = cfg_.prompt_guard_ms >= 0 ? cfg_.prompt_guard_ms : (wake_wav_ok ? 180 : 0);
  prompt::set_guard_ms(guard);
  xz_log::info("prompt: 唤醒音=%s guard=%dms",
               wake_wav_ok ? wake_wav.c_str() : "(内置合成音)", guard);
  // ESPHome/HA唤醒提示音独立：空/none=内置“叮”，same=复用小智当前WAV，其余为WAV路径。
  // 无论缺失还是配置失败都回退短合成音，不会因此静默或影响小智提示音。
  std::string esp_wav = cfg_.esphome_wake_prompt_wav;
  bool esp_wav_ok = false;
  if (esp_wav == "same") esp_wav = wake_wav;
  if (!esp_wav.empty() && esp_wav != "none") {
    esp_wav_ok = prompt::load_esphome_wav(esp_wav.c_str());
    if (!esp_wav_ok) xz_log::warn("prompt: ESPHome唤醒音 %s 加载失败，回退内置提示音", esp_wav.c_str());
  }
  xz_log::info("prompt: ESPHome唤醒音=%s", esp_wav_ok ? esp_wav.c_str() : "(内置合成音)");
  prompt::load_offline_wav((dir + "/offline.wav").c_str());
  prompt::load_error_wav((dir + "/error.wav").c_str());
  prompt::load_startup_wav((dir + "/startup.wav").c_str());
  prompt::load_volume_wav((dir + "/volume.wav").c_str());
  prompt::load_timer_wav((dir + "/timer.wav").c_str());

  // 音量/静音由 main 统一初始化（激活阶段就要生效），这里不再 init，
  // 否则会把用户在激活阶段调好的音量/静音状态重置掉。
  ring_.init(16000);  // 1 秒
  return true;
}

bool Session::open_wake(std::string *err) {
  std::string lib = "/usr/lib64/libwakeup_sync_api.so";
  if (::access(lib.c_str(), R_OK) != 0) {
    lib = "/data/xiaozhi/vendor/libwakeup_sync_api.so";
  }
  if (::access(lib.c_str(), R_OK) != 0) {
    if (err) *err = "找不到 libwakeup_sync_api.so";
    return false;
  }

  std::string model = find_glob("/usr/lib/smartbox/alispeech/wakeup*.bin.x1");
  if (model.empty()) model = find_glob("/data/xiaozhi/vendor/wakeup*.bin.x1");
  if (model.empty()) {
    if (err) *err = "找不到 wakeup*.bin.x1";
    return false;
  }

  std::vector<std::string> words;
  std::vector<float> thresh;

  // 0.6.3 的 wake_words：CSV + 409 音节白名单。表外音节会让引擎 SIGSEGV，
  // 所以只要配置了文件就走它；失败/为空才退回简单配置。
  if (!cfg_.wake_words_file.empty()) {
    wake_words::LoadResult ww = wake_words::load(cfg_.wake_words_file);
    for (const auto &n : ww.notes) xz_log::warn("wake_words: %s", n.c_str());
    if (ww.file_missing) {
      const std::string text = wake_words::render_default_file();
      FILE *f = std::fopen(cfg_.wake_words_file.c_str(), "w");
      if (f != nullptr) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
        xz_log::info("wake_words: 生成默认词表 %s", cfg_.wake_words_file.c_str());
      } else {
        xz_log::warn("wake_words: 无法写入 %s，使用内置默认", cfg_.wake_words_file.c_str());
      }
    }
    for (const auto &e : ww.words) {
      words.push_back(e.pinyin);
      thresh.push_back(e.thresh);
    }
  }

  if (words.empty()) {
    words = cfg_.wake_words;
    thresh = cfg_.wake_thresh;
  }

  if (!wake_.init(lib, model, words, thresh)) {
    if (err) *err = std::string("wake: ") + wake_.last_error();
    return false;
  }
  xz_log::info("wake: %s | %s | %zu 个词", lib.c_str(), model.c_str(), words.size());
  return true;
}

void Session::setup_mcp() {
  xz_mcp::Context ctx;
  ctx.set_volume = [](int v) { return xz_volume::set(v); };
  ctx.get_volume = [] { return xz_volume::get(); };
  ctx.set_mute = [](bool m) {
    bool ok = xz_volume::set_mute(m);
    led_policy::refresh();  // MCP 改静音也要同步灯
    return ok;
  };
  ctx.get_mute = [] { return xz_volume::muted(); };
  // 静音优先：静音期间 MCP 改灯不生效，解除后由 led_policy 恢复。
  ctx.set_led_color = [](int r, int g, int b) {
    if (xz_volume::muted()) return true;
    return led::set_rgb(r, g, b);
  };
  ctx.set_led_state = [](const std::string &s) {
    if (xz_volume::muted()) return true;
    if (s == "idle") return led::idle();
    if (s == "listen") return led::listen();
    if (s == "speak") return led::speak();
    if (s == "error") return led::error();
    if (s == "off") return led::off();
    return false;
  };
  ctx.get_status = [this] { return get_status(); };
  // 投放音乐控制（P6）：MCP 的 pause/resume 与 SOAP 的 Pause/Play 共用实现，
  // source 仅用于日志区分来源（"语音" vs "投放端"）。
  ctx.pause_music = [] { return xz_dlna::pause_music("语音"); };
  ctx.resume_music = [] { return xz_dlna::resume_music("语音"); };
  ctx.reboot = [] { return std::system("reboot") == 0; };
  ctx.allow_reboot = (cfg_.allow_reboot != 0);
  // 设备工具默认只暴露最小集：音量读/写 + 状态 + 投放音乐暂停/续播（2026-12-16）。
  // set_mute / led.* 与"开关灯"语义重叠，实测会被 LLM 误选（2026-11-27）。
  ctx.expose = (cfg_.mcp_expose == "full") ? xz_mcp::Expose::kFull : xz_mcp::Expose::kMinimal;
  mcp_.set_context(ctx);
  xz_log::info("mcp: 暴露工具[%s]: %s", cfg_.mcp_expose.c_str(),
               xz_mcp::exposed_tool_names(ctx).c_str());
}

std::string Session::get_status() {
  xz_status::Media media;
  const xz_dlna::Status d = xz_dlna::status();
  media.transport = d.transport_state.empty() ? "NO_MEDIA_PRESENT" : d.transport_state;
  media.title = d.title;
  media.position_ms = d.position_ms;
  media.duration_ms = d.duration_ms;
  return xz_status::json(state_name(), xz_volume::get(), xz_volume::muted(), ws_url_,
                         cfg_.area, media);
}

bool Session::init(const xz_config::Config &cfg, std::string *err) {
  cfg_ = cfg;
  codec_ = xz_proto::Codec(cfg.protocol_version);

  // 阶段 1.3：清掉上次会话残留的录音文件。
  // fopen(...,"wb") 只会截断当前会话要写的三个文件，如果上次是别的配置
  // 或中途崩溃，残留的 .raw 会一直占着 /data。这里在启动时统一删一次。
  if (cfg_.dump_uplink == 0) {
    ::unlink("/data/xiaozhi/dump/uplink.raw");
    ::unlink("/data/xiaozhi/dump/mic_pre.raw");
    ::unlink("/data/xiaozhi/dump/ref.raw");
  }

  // 把聆听窗口的生效值打出来：这几项历史上有过"改了没生效"的坑，
  // 启动时留一行，排查时不用猜。
  xz_log::info("listen: nospeech=%dms max=%dms reply_wait=%dms voice_rms=%d debug=%d",
               cfg_.listen_nospeech_ms, cfg_.listen_max_ms, cfg_.reply_wait_ms,
               cfg_.listen_voice_rms, cfg_.listen_debug);

  if (!open_audio(err)) return false;
  if (!open_wake(err)) {
    // 唤醒失败不致命：仍可用（未来按键/手动触发），但不能语音唤醒
    xz_log::error("session: 唤醒引擎不可用: %s", err ? err->c_str() : "?");
  }
  if (!enc_.init(16000, 1, 24000, 5)) {
    if (err) *err = std::string("opus encoder: ") + xz_opus::last_error();
    return false;
  }
  dec_.init(24000);
  resampler_.init(24000);
  // 下行缓冲一次性分配好：handle_audio 每帧都要用，不能在回调里 resize。
  dec_pcm_.assign(5760, 0);
  res_pcm_.assign(8192 * 2, 0);
  setup_mcp();

  // 按键监听已在 main 启动（激活阶段的音量/静音必须生效），
  // 这里不能再起一份，否则两个线程同时读 /dev/input/event1，按键会被抢走一半。

  started_ms_ = now_ms();
  return true;
}

bool Session::start(const std::string &ws_url, const std::string &token, int version,
                    const std::string &device_id, const std::string &client_id,
                    std::string *err) {
  ws_url_ = ws_url;
  token_ = token;
  device_id_ = device_id;
  client_id_ = client_id;
  version_ = (version >= 1 && version <= 3) ? version : 1;
  codec_ = xz_proto::Codec(version_);

  if (!xz_http::parse_url(ws_url_, &use_tls_, &host_, &port_, &path_, err)) {
    return false;
  }
  if (host_.empty()) {
    if (err) *err = "ws_url 缺少 host";
    return false;
  }

  running_ = true;
  wake_monitor_only_.store(false);
  cap_th_ = std::thread(&Session::capture_loop, this);
  enc_th_ = std::thread(&Session::encode_loop, this);
  net_th_ = std::thread(&Session::net_loop, this);

  xz_log::info("session: start %s v%d (tls=%d)", ws_url_.c_str(), version_, use_tls_ ? 1 : 0);
  return true;
}

bool Session::start_wake_monitor(std::string *err) {
  if (cap_th_.joinable()) {
    if (err) *err = "wake monitor already running";
    return false;
  }
  if (!wake_.running()) {
    if (err) *err = "wake engine unavailable";
    return false;
  }
  running_ = true;
  wake_monitor_only_.store(true);
  cap_th_ = std::thread(&Session::capture_loop, this);
  return true;
}

void Session::stop_wake_monitor() {
  running_ = false;
  if (cap_th_.joinable()) cap_th_.join();
  wake_monitor_only_.store(false);
}

bool Session::begin_standby_esphome(const wake::WakeEvent &ev, const std::string &wake_phrase) {
  if (!wake_monitor_only_.load()) return false;
  float route_doa = 0.f;
  if (ev.doa_valid && dsp::normalize_doa(ev.doa, &route_doa)) {
    last_doa_ = static_cast<int>(std::lround(route_doa));
  } else {
    // 单次待机对话没有上一轮方向可沿用；非法/缺失DOA走全向平均，不能误指向0°。
    last_doa_ = kNoDoa;
  }
  if (!esphome::begin_voice(wake_phrase)) {
    last_doa_ = kNoDoa;
    return false;
  }
  beam_.reset();
  hp_.reset();
  xz_log::info("standby: 本地ESPHome语音已启动 word=%s score=%.2f doa=%d%s",
               ev.words.c_str(), ev.score, last_doa_.load(),
               last_doa_.load() == kNoDoa ? "（全向平均）" : "");
  return true;
}

// ---------------- 采集 / 编码 ----------------

void Session::capture_loop() {
  if (cfg_.rt_capture > 0) {
    sched_param sp{};
    sp.sched_priority = cfg_.rt_capture;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
      xz_log::warn("capture: SCHED_FIFO %d 失败: %s", cfg_.rt_capture,
                   std::strerror(errno));
    }
  }
  audio::PcmIn in;
  if (!in.open(cfg_.mic_dev.c_str(), 16000, 8, 320, 4)) {
    xz_log::error("capture: open %s failed: %s", cfg_.mic_dev.c_str(), in.last_error());
    return;
  }

  std::vector<int32_t> buf(320 * 8);
  std::vector<int16_t> s16(320 * 8);
  std::vector<int16_t> wake_silence(320 * 8, 0);

  while (running_) {
    long n = in.read(buf.data(), 320);
    if (n <= 0) {
      usleep(10000);
      continue;
    }
    const size_t samples = static_cast<size_t>(n) * 8;
    audio::s32_to_s16(buf.data(), s16.data(), samples);
    if (wake_.running()) {
      // 声学校准期间厂商唤醒引擎只收到等长静音：保留其连续运行状态，
      // 但不让扫频/回采触发唤醒或污染引擎内部状态；校准结束自动恢复真实8ch。
      const bool calib_mute = acoustic_calib::enabled() && acoustic_calib::busy();
      wake_.feed(calib_mute ? wake_silence.data() : s16.data(), static_cast<size_t>(n));
    }
    // 待激活监听没有encode线程：仅在声纹录入/试识别窗口把6个麦克风降混后喂给
    // 独立声纹模块；正常待机/播放不跑这段，校准期间不与声纹争用采集。
    if (wake_monitor_only_.load() && voiceprint::enabled() && voiceprint::wants_audio() &&
        !(acoustic_calib::enabled() && acoustic_calib::busy())) {
      std::vector<int16_t> vp_mono(static_cast<size_t>(n));
      for (long i = 0; i < n; ++i) {
        int acc = 0;
        for (int c = 0; c < 6; ++c) acc += s16[static_cast<size_t>(i) * 8 + c];
        vp_mono[static_cast<size_t>(i)] = static_cast<int16_t>(acc / 6);
      }
      voiceprint::feed(vp_mono.data(), static_cast<size_t>(n));
    }
    // 未绑定小智的本地 HA 语音：待机采集线程直接把 6 麦波束+高通后的 16k/mono
    // 送入 esphome 上行队列；此时没有 encode 线程，不经过小智编码/网络。
    // 只在上行阶段处理，WaitingResponse/Speaking 不空转，也避免与校准抢扫频。
    if (wake_monitor_only_.load() && esphome::wants_uplink() &&
        !(acoustic_calib::enabled() && acoustic_calib::busy())) {
      std::vector<int16_t> esp_mono(static_cast<size_t>(n));
      const int doa_i = last_doa_.load();
      beam_.process(s16.data(), esp_mono.data(), static_cast<size_t>(n),
                    doa_i == kNoDoa ? -1000.f : static_cast<float>(doa_i));
      hp_.process(esp_mono.data(), static_cast<size_t>(n));
      esphome::feed_uplink(esp_mono.data(), static_cast<size_t>(n));
    }
    // 校准吃采集线程刚读出的原始8ch S16（未经BeamSum/AEC），仅采集中缓存。
    if (acoustic_calib::enabled()) acoustic_calib::feed_raw(s16.data(), static_cast<size_t>(n));
    // 入队条件（2026-12-04 第三次调整）：会话存续期间一直入队。
    // 历史：只在 uploading_ 时入队 → 播放中队列空，AEC 一次都不跑（68 秒 0 块）；
    //       改成 uploading_ || kSpeaking → 播放能跑，但 tts stop 到下一轮之间
    //       state 掉回 kIdle，AEC 又断（用户指出"回话还没结束"）。
    // 现在加 want_connection_：会话存续（唤醒→结束）就一直喂帧，AEC 才能真正连续。
    if (uploading_.load() || state_ == State::kSpeaking || audio_active_.load()) {
      ring_.push(s16.data(), static_cast<size_t>(n));
    }
  }
  in.close();
}

void Session::encode_loop() {
  if (cfg_.rt_encode > 0) {
    sched_param sp{};
    sp.sched_priority = cfg_.rt_encode;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
      xz_log::warn("encode: SCHED_FIFO %d 失败: %s", cfg_.rt_encode,
                   std::strerror(errno));
    }
  }
  std::vector<int16_t> frame(960 * 8);
  std::vector<int16_t> mono(960);
  uint8_t opus[512];
  int loud_frames = 0;          // 连续超过阈值的帧数（判"有人开口"用）
  long long last_rms_log = 0;   // RMS 日志限速

  while (running_) {
    size_t got = ring_.pop(frame.data(), 960);
    if (got == 0) {
      if (!running_) break;
      usleep(5000);
      continue;
    }
    // 播放中也要继续处理：AEC 和"播放中人声检测→打断"都依赖这条链路。
    // 原来无条件 continue，导致 full_duplex=0 时播放中 AEC 根本不跑（实测 68 秒 0 块）。
    if (!uploading_.load() && state_ != State::kSpeaking && !audio_active_.load()) {
      // 会话已结束：清掉 pre-roll，避免下一轮把上一轮的旧音频当成本轮开头补发
      if (!preroll_.empty()) preroll_.clear();
      continue;
    }

    beam_.process(frame.data(), mono.data(), 960, static_cast<float>(last_doa_.load()));
    hp_.process(mono.data(), 960);

    // ---- 回声消除（2026-12-04 定稿的三条纪律）----
    //   1) 调用看"会话是否存续"（want_connection_），不看 state。
    //      state 混了 UI 语义（LED 颜色），tts stop 会把它设成 kIdle，
    //      原来因此把 AEC 也关了 —— 用户指出"回话还没结束"。
    //   2) 线性 NLMS 全程跑（在 run_block 里无条件执行），保证权重与窗连续。
    //   3) ch7 静音时 AEC 只跑线性、跳过 NN（DTLN 会把近端当残余回声压掉，
    //      实测 stt 变"手机。""方。"）。**输出仍然取 AEC 的结果**，不还原原始信号：
    //      AEC 输出经过 384 样本 FIFO 对齐（24ms），若在 ch7 静音时切回"无延迟的
    //      原始信号"，拼接处会整段跳过 24ms —— 实测"小满叫什么名字"里"满"的开头
    //      正好撞在拼接缝上，5 次全错（"马/你/果冻"）。保持单一时间轴，恒定 24ms
    //      延迟，pre-roll 补发段与实时段也就自然连续。
    if (aec::ready() && audio_active_.load()) {
      static std::vector<int16_t> ref960(960);
      for (int i = 0; i < 960; i++) ref960[i] = frame[i * 8 + 7];

      // 本帧参考能量（rms）。实测：静音 11~20，播放 1000~3000，门限 150 有 20 dB 余量。
      int64_t racc = 0;
      for (int i = 0; i < 960; i++) {
        const int32_t v = ref960[i];
        racc += static_cast<int64_t>(v) * v;
      }
      const int ref_rms_now = static_cast<int>(std::sqrt(static_cast<double>(racc) / 960.0));

      // 诊断录音：AEC 之前的 mono（beam + highpass 输出）
      // 上限 6MB：设备 /data 目前只剩 13MB，三路 96KB/s，6MB ≈ 65 秒。
      const bool dump_ok = (dump_bytes_ < (6u << 20));
      if (dump_mic_ && dump_ok) {
        fwrite(mono.data(), sizeof(int16_t), 960, dump_mic_);
        fflush(dump_mic_);
      }
      // server_aec=1：本地不做任何处理，直接把 beam 后的原始信号送上去，
      // 由服务端用 timestamp 对齐的参考做 AEC（两种模式互斥，见 main_xz）
      if (cfg_.server_aec == 0) {
        aec::process(mono.data(), ref960.data(), 960);
      }
      // 诊断录音：AEC 之后、实际发出去的上行，以及参考通道（逐帧对齐）
      if (dump_up_ && dump_ok) {
        fwrite(mono.data(), sizeof(int16_t), 960, dump_up_);
        fflush(dump_up_);
      }
      if (dump_ref_ && dump_ok) {
        fwrite(ref960.data(), sizeof(int16_t), 960, dump_ref_);
        fflush(dump_ref_);
      }
      if (dump_ok) dump_bytes_ += 960 * sizeof(int16_t) * 3;

      // 兜底观测：ch7 长时间静音但 mic 有明显能量 → 参考可能断线，回声会原样上行。
      // 先只告警，不自动切换行为（避免引入第二个变量）。
      // 只在"正在播放"时才有意义：半双工/模式 3 下 TTS 停了 ch7 本来就静音，
      // 而用户正在说话（mic 很响），这时告警纯属误报（实测 29 次，全是这种情况）。
      {
        static int quiet_run = 0;
        if (state_ != State::kSpeaking) {
          quiet_run = 0;
        } else if (ref_rms_now <= 150) {
          int64_t macc = 0;
          for (int i = 0; i < 960; i++) {
            const int32_t v = mono[i];
            macc += static_cast<int64_t>(v) * v;
          }
          const int mic_now = static_cast<int>(std::sqrt(static_cast<double>(macc) / 960.0));
          if (mic_now > 500 && ++quiet_run >= 25) {
            quiet_run = 0;
            xz_log::warn("aec: 播放中参考持续静音但 mic_rms=%d，疑似第 7 通道异常", mic_now);
          }
        } else {
          quiet_run = 0;
        }
      }
      const long long t = now_ms();
      // ---- 播放期间的人声检测 ----
      // 近端判据的滑动窗口：16 帧 = 960ms。
      // 为什么从 8 帧（480ms）扩大：漏触发的样本全部卡在 2/8，成功的全部是 3/8，
      // 差的就是音节间隙里掉下去的那一帧。语音"停一下"约 400~500ms，
      // 中间有 1~2 个 100~200ms 的间隙，8 帧窗口装不下 3 个有效帧。
      // 窗口变量必须声明在状态判断之外：它们是跨调用保持的 static，
      // 若放在 kSpeaking 分支内，聆听期既不更新也不清空，下次播放会拿旧帧
      // 直接触发（"自己打断自己"的可疑来源之一）。
      static bool win_near[16] = {};
      static int win_rms[16] = {};
      static int win_pos = 0;
      static State win_last_state = State::kIdle;
      if (state_ != win_last_state) {
        win_last_state = state_;
        for (int k = 0; k < 16; k++) {
          win_near[k] = false;
          win_rms[k] = 0;
        }
        win_pos = 0;
        near_start_ms_ = 0;   // 换状态：上一轮的命中时刻作废，否则延迟值会虚高
      }
      // 播放期间的人声检测依赖 AEC 的 ratio（近端/回声能量比）。
      // server_aec=1 时本地没有 AEC，ratio 无意义 → 整块跳过；
      // 打断本来就由服务端 VAD 判定（interrupt_voice=0）。
      if (state_ == State::kSpeaking && cfg_.server_aec == 0) {
        static long long last_trigger = 0;   // 触发节流（独立，不能被日志占用）
        static long long last_log = 0;       // 诊断日志节流
        static long long last_probe_log = 0;
        int64_t acc = 0;
        for (int i = 0; i < 960; i++) {
          const int32_t v = mono[i];
          acc += static_cast<int64_t>(v) * v;
        }
        const int rms = static_cast<int>(std::sqrt(static_cast<double>(acc) / 960.0));
        int64_t racc = 0;
        for (int i = 0; i < 960; i++) {
          const int32_t v = ref960[i];
          racc += static_cast<int64_t>(v) * v;
        }
        const int ref_rms = static_cast<int>(std::sqrt(static_cast<double>(racc) / 960.0));
        const float ratio = aec::last_near_ratio();

        // ---- 近端判据（2026-12-04 按实测重做）----
        // 单看 rms 分不开，这是实测数据（0.7.6，播放中用户说话 13 次）：
        //   真插话：ratio 0.003~0.164，rms 324~1272（多数只有 320~500）
        //   纯回声/串音：ratio 0.80~0.86，rms 350~525
        // 两者 rms 完全重叠，但 ratio 分离得很干净 —— 所以用 ratio 主导：
        //   ratio 有效：< 0.3 且 rms > 250 判为近端
        //   ratio = -1（参考静音，没有播放就没有回声）：rms > 350 直接判近端
        //
        // 模式 3（interrupt_vad=1）：判据换成"厂家 VAD 判人声 + ratio 判近端"。
        // VAD 管"像不像人声"（对小声敏感），ratio 管"是不是近端"（排除回声被
        // VAD 当人声）。两者互补，缺一个都会误触发或漏触发。
        const bool vad_irq = (cfg_.interrupt_vad != 0) && xz_vad::ready();
        // ratio 只在"参考有能量"时才有意义：TTS 句子间隙 ref 很小，ratio 会天然偏低，
        // 这时任何微小声音都满足阈值 —— 实测误打断（rms=232 就触发了）。
        // 门槛 0.3 来自实测（12-04，播放中用户说话 13 次）：
        //   真插话 ratio 0.003~0.164，纯回声/串音 0.80~0.86。
        // 敲桌子的实测值是 0.484 / 0.381 —— 用 0.3 能挡住，用 0.5 挡不住。
        const bool ref_active = ref_rms > 300;
        // 参考静音时 ratio 失效（恒 -1），只能靠绝对能量。门槛取 500 的权衡：
        //   敲桌子实测 341~439（峰值 530）—— 500 偶尔挡不住那一次，但很少；
        //   小声说话 300~500 —— 用 700 会把这些全漏掉，而"漏掉用户说话"
        //   比"偶尔误打断"更糟（误打断用户再说一次即可，漏了就没反应）。
        // VAD 状态只取一次：near 与跳变检测必须看同一个值，
        // 否则同一帧里 VAD 异步回调更新状态，两者会看到不同结果。
        const int vs = vad_irq ? xz_vad::state() : -1;
        const bool near = vad_irq
                              ? (vs == 1 &&
                                 (ref_active ? (ratio < 0.3f) : (rms > 500)))
                              : ((ratio < 0.f) ? (rms > 350) : (ratio < 0.3f && rms > 250));

        // ---- 第二步（pre-roll）的数据采集 ----
        // 起点必须是"近端首次命中"（VAD=1 且 ratio<0.3），**不能只看 VAD 跳变**：
        // VAD 会被残余回声误触发，导致起点提前、缓冲装不下、说话开头被挤出去
        // （实测 17:10 那次延迟=2040ms、补发 34 帧=缓冲全满，句子开头丢失）。
        // 迟滞 5 帧：VAD 在语音中会短暂掉到 0，不要一掉就重置起点。
        // 回溯 400ms：覆盖 VAD 自身 ~220ms 延迟 + 声学起头。
        //
        // 2026-12-06：句首擦音被 rms 门槛挡在外面（"小满"的"小" rms 只有 293，
        // 门槛 500，起点晚了 1.4 秒，4 次全丢）。修法：VAD 的 0→1 跳变记成
        // **候选**起点（VAD 看频谱不只看能量，擦音也能捕捉），等 near 确认后
        // 若候选点足够近就用它，否则仍用确认时刻。
        if (vs == 1 && prev_vad_state_ != 1) vad_edge_ms_ = t;
        prev_vad_state_ = vs;
        if (near) {
          if (near_start_ms_ == 0) {
            // 候选点必须与确认点相距不远，否则是回声先触发的 VAD
            const bool edge_ok = (vad_edge_ms_ > 0 && t - vad_edge_ms_ <= 1500);
            near_start_ms_ = edge_ok ? vad_edge_ms_ : t;
          }
          near_hold_ = 0;
        } else if (++near_hold_ > 5) {
          near_start_ms_ = 0;
          vad_edge_ms_ = 0;   // 这句话结束，候选点作废
        }

        // 标定日志：变化触发 + 5 秒保底；listen_debug=1 时逐帧（60ms）。
        // 2026-12-06 降噪：原来固定 500ms 一行，占 xiaozhi.log 的 34%，
        // 绝大多数是"什么都没变"。改成只在下面三种情况打：
        //   1) near 翻转（0→1 / 1→0）—— 最重要，打断判据的直接依据
        //   2) ratio 跨越 0.3（与 near 判据同一阈值）—— 近端/回声切换
        //   3) 距上次打印 >= 5 秒 —— 保底，确认程序还活着
        const long long probe_gap = cfg_.listen_debug ? 0 : 5000;
        const int near_now = near ? 1 : 0;
        const bool ratio_big_now = (ratio >= 0.3f);
        const bool probe_changed =
            (last_probe_near_ < 0) || (near_now != last_probe_near_) ||
            (ratio_big_now != last_probe_ratio_big_);
        if (probe_changed || t - last_probe_log >= probe_gap) {
          last_probe_log = t;
          last_probe_near_ = near_now;
          last_probe_ratio_big_ = ratio_big_now;
          xz_log::info("probe: ratio=%.3f mic_rms=%d ref_rms=%d warm=%d near=%d",
                       ratio, rms, ref_rms, aec::warming_up() ? 1 : 0, near_now);
        }
        // 冷启动期间禁用：此时 AEC 输出是旁路原始信号（含完整回声），
        // 检测器会把回声当人声立刻误触发（实测 rms 峰值 3954，接近满幅）。
        if (!aec::warming_up()) {
          win_near[win_pos] = near;
          win_rms[win_pos] = near ? rms : 0;
          win_pos = (win_pos + 1) & 15;
        } else {
          // 暖机期检测器禁用：窗口一并清空，避免暖机结束瞬间用旧帧触发。
          for (int k = 0; k < 16; k++) {
            win_near[k] = false;
            win_rms[k] = 0;
          }
        }
        int cnt = 0, peak = 0;
        for (int k = 0; k < 16; k++) {
          if (win_near[k]) {
            cnt++;
            if (win_rms[k] > peak) peak = win_rms[k];
          }
        }
        // 用滑动窗口而不是"连续 3 帧"：语音的音节起伏让 rms 每 2~3 帧掉一次，
        // 实测 07:53:30 的 1272（持续 720ms）就因为在第 3 帧掉下去而没触发。
        // 门槛 3/8（180ms 内有 3 帧近端）：实测用户说 2~3 个字时窗口只到 3~6/8。
        // 触发节流必须与日志节流分开 —— 上一版共用 last_burst_log，
        // 未达日志每 500ms 刷新它，把 CPU 判定用的 800ms 窗口一直占着，
        // 导致 cnt=4/8 peak=665 也不触发（07:56:35 实测）。
        // 触发条件：窗口内命中帧数、能量下限、冷却时间都可配。
        //   need   ：默认 6 帧（360ms）。敲桌子是短瞬态（实测只累计到 2~3 帧），
        //            人说话持续 >500ms，6 帧能把两者分开；代价是打断晚约 180ms
        //   floor  ：VAD 模式 300（敲桌子实测 rms 276/449，用 200 挡不住）；
        //            rms 模式 350
        //   cool   ：打断后冷却，防止 TTS 残留回声连续触发
        const int need = (cfg_.interrupt_frames > 0) ? cfg_.interrupt_frames : 6;
        const int floor_rms = vad_irq ? 300 : 350;
        const long long cool = (cfg_.interrupt_cooldown_ms > 0) ? cfg_.interrupt_cooldown_ms : 1500;
        if (cnt >= need && peak >= floor_rms && t - last_trigger > cool) {
          last_trigger = t;
          if (cfg_.interrupt_voice) {
            // 打断延迟 = 从"VAD 首次报人声"到此刻。这正是 pre-roll 要回溯的长度。
            const long long lag = (near_start_ms_ > 0) ? (t - near_start_ms_) : -1;
            xz_log::info("播放中检测到人声: rms峰值=%d 窗口=%d/16 ratio=%.3f vad=%d 延迟=%lldms，请求打断",
                         peak, cnt, ratio, vad_irq ? xz_vad::state() : -1, lag);
            // 补发起点 = 近端首次命中前 400ms（覆盖 VAD 220ms 延迟 + 声学起头）。
            // 必须在置 interrupt_req_ 之前写好：run 线程一收到就会把 uploading_ 打开，
            // 编码线程随即开始补发，起点晚了就会先发出实时音频、顺序错乱。
            preroll_from_.store((near_start_ms_ > 0 ? near_start_ms_ : t) - 400);
            interrupt_req_.store(true);
          } else {
            xz_log::info("播放中检测到人声: rms峰值=%d 窗口=%d/16 ratio=%.3f vad=%d（打断已关闭，仅记录）",
                         peak, cnt, ratio, vad_irq ? xz_vad::state() : -1);
          }
          // 无论是否真打断，都要重置：否则只记录模式下延迟值会一直累积
          near_start_ms_ = 0;
          vad_edge_ms_ = 0;   // 候选起点也作废，避免下一句误用
          for (int k = 0; k < 16; k++) {
            win_near[k] = false;
            win_rms[k] = 0;
          }
        } else if (cnt >= 2 && t - last_log > 1500) {
          last_log = t;
          xz_log::info("播放中检测到人声: rms峰值=%d 窗口=%d/16 ratio=%.3f（未达打断阈值）",
                       peak, cnt, ratio);
        }
      }

      // 心跳与 v2 时间戳统计已移到 AEC 块外（见下方），
      // 否则 server_aec=1 时 aec::ready()=false，整块不执行 → 完全没有日志。
    }

    // ---- 每 5 秒心跳（带状态名）----
    // 必须放在 AEC 块之外：server_aec 模式下本地 AEC 不加载，放里面就永远不输出。
    // kIdle/聆听期会看到"单块 0us、ERLE 0.0"，那是静音或服务端模式下的正常读数。
    {
      static long long last_hb = 0;
      const long long hb_now = now_ms();
      if (hb_now - last_hb > 5000) {
        last_hb = hb_now;
        const float erle = aec::take_erle_db();
        const aec::BlockStats bs = aec::take_block_stats();
        // up：这 5 秒实际发出的上行帧数。全双工验证的关键指标——
        // 播放期应持续增长（约 83 帧/5 秒），掉到 0 说明上传又断了。
        xz_log::info("aec[%s]: 本窗 %llu 块，平均 %llu us，P95≤%llu us，最大 %llu us；"
                     ">4ms %llu，>6ms %llu，>8ms %llu；ERLE %.1f dB；NN运行 %llu 跳过 %llu 失败 %llu；"
                     "上行 %d 帧，下行 %d 帧，复位 %d 次，限幅 %d 次",
                     state_name().c_str(),
                     static_cast<unsigned long long>(bs.blocks),
                     static_cast<unsigned long long>(bs.avg_us),
                     static_cast<unsigned long long>(bs.p95_us),
                     static_cast<unsigned long long>(bs.max_us),
                     static_cast<unsigned long long>(bs.over4ms),
                     static_cast<unsigned long long>(bs.over6ms),
                     static_cast<unsigned long long>(bs.over8ms), erle,
                     static_cast<unsigned long long>(bs.nn_runs),
                     static_cast<unsigned long long>(bs.nn_skips),
                     static_cast<unsigned long long>(bs.nn_fail),
                     up_frames_.exchange(0), down_frames_.exchange(0),
                     aec::take_reset_count(), aec::take_clamp_count());
        // 播放积压：官方在 OutputData 之后才把 ts 入队，积压≈0；
        // 我们在推进总线时入队，积压就是时间戳的偏差量（毫秒）。
        if (cfg_.server_aec != 0) {
          xz_log::info("ts[v2]: 播放积压 %zu ms（时间戳偏差量）",
                       audio_bus::queued_ms(audio_bus::Src::Voice));
        }

        // v2 时间戳对齐的实际效果：回填帧数 / 无下行按 0 发出的帧数。
        // 播放期应以前者为主（约 83 帧/5 秒）；全 0 说明服务端没下发 v2 时间戳。
        if (cfg_.protocol_version == 2) {
          int hits = 0;
          int miss = 0;
          uint32_t last = 0;
          {
            std::lock_guard<std::mutex> lk(ts_mu_);
            hits = ts_hits_;
            miss = ts_miss_;
            last = ts_last_;
            ts_hits_ = 0;
            ts_miss_ = 0;
          }
          if (hits + miss > 0) {
            xz_log::info("ts[v2]: 回填 %d 帧 / 无下行 %d 帧（最近 ts=%u）", hits, miss, last);
          }
        }
      }
    }

    // ---- 厂家 VAD：喂的是 beam + AEC 之后那一路（单声道 16k S16）----
    // 报告《专题_VAD接口与两版对比》§3：厂家链路里 VAD 吃的是增强后的单通道，
    // 不是 6 麦原始通道。这里正好是 mono（波束 → 高通 → AEC 之后）。
    if (cfg_.vad_vendor != 0) xz_vad::feed(mono.data(), 960);

    // ---- 语音存在检测（只判"有没有人开口"，不判"说完没有"）----
    // 说完由服务端 VAD 决定（它返回 stt）。这里的存在检测只为让"无人开口"计时器
    // 在用户一开口时立刻失效，避免说长句被本地计时掐断。
    {
      const long long t = now_ms();
      const long long start = listen_start_.load();
      // 开麦后 500ms 内不计：唤醒提示音的余音还没散尽，会误判成"有人说话"。
      if (start > 0 && t - start > 500) {
        int64_t acc = 0;
        for (int i = 0; i < 960; i++) {
          const int32_t v = mono[i];
          acc += static_cast<int64_t>(v) * v;
        }
        const int rms = static_cast<int>(std::sqrt(static_cast<double>(acc) / 960.0));
        // 判据二选一：
        //   VAD 可用 → 用厂家 VAD 的 state（0/1），1 帧即认；
        //   否则     → 用 rms 阈值，连续 4 帧（240ms）才算开口。
        // 注意用 ready() 而不是只看配置：库没加载成功时 state() 恒为 -1，
        // 若仍按 VAD 判，spoken_ 永远不会置位 → 长句被"无人开口"计时掐断。
        const bool vad_on = (cfg_.vad_vendor != 0) && xz_vad::ready();
        const bool voice = vad_on ? (xz_vad::state() == 1) : (rms > cfg_.listen_voice_rms);
        if (voice) {
          const int need = vad_on ? 1 : 4;
          if (++loud_frames >= need && !spoken_.load()) {
            spoken_ = true;
            if (vad_on) {
              xz_log::info("session: 检测到语音(vad=1 rms=%d)，结束判定交给服务端", rms);
            } else {
              xz_log::info("session: 检测到语音(rms=%d > %d)，结束判定交给服务端", rms,
                           cfg_.listen_voice_rms);
            }
          }
        } else {
          loud_frames = 0;
        }
        // RMS 采样日志：默认关闭，校准时把 listen_debug 置 1 即可。
        if (cfg_.listen_debug && t - last_rms_log >= 2000) {
          last_rms_log = t;
          xz_log::info("session: rms=%d (阈值 %d) vad=%d spoken=%d", rms, cfg_.listen_voice_rms,
                       vad_on ? xz_vad::state() : -1, spoken_.load() ? 1 : 0);
        }
      }
    }

    // ---- pre-roll 留存：TTS 播放中不上传，但用户可能已经在说话了 ----
    // 半双工下 uploading_=false，这一块处理完本来会被直接丢弃；
    // 打断生效后需要它来补发（检测延迟实测 377~1526ms）。
    // 存的必须是 AEC 之后的 mono，也就是真实会发出去的那一路。
    if (cfg_.interrupt_voice && !uploading_.load() && state_ == State::kSpeaking) {
      PrerollSlot slot;
      slot.t = now_ms();
      std::memcpy(slot.pcm, mono.data(), 960 * sizeof(int16_t));
      preroll_.push_back(slot);
      while (preroll_.size() > static_cast<size_t>(kPrerollSlots)) preroll_.pop_front();
    }

    // 融合 ESPHome 语音：AEC 后的同一路 16k/mono/S16 直接交 API audio 队列；
    // 不经过小智 Opus/WS。phase 由宿主 run 线程维护，编码线程只读原子。
    if (esphome::wants_uplink()) {
      esphome::feed_uplink(mono.data(), 960);
      // 不在这里 continue：声纹识别/录入也要吃同一路 AEC 后 PCM。
    }
    if (voiceprint::enabled()) voiceprint::feed(mono.data(), 960);
    if (esphome::wants_uplink()) continue;

    if (!uploading_.load()) continue;   // 只有上行开启才编码发送

    // ---- pre-roll 补发：打断生效后的第一件事 ----
    // 把"从 VAD 首次命中前 250ms 起"留存的音频先按序发上去，再发实时音频。
    // 不补发的话，检测延迟（377~1526ms）那段时间说的话就永久丢了。
    const long long pf = preroll_from_.exchange(-1);
    if (pf >= 0 && !preroll_.empty()) {
      int sent = 0;
      for (const auto &s : preroll_) {
        if (s.t < pf) continue;
        const int n2 = enc_.encode(s.pcm, 960, opus, sizeof(opus));
        if (n2 <= 0) continue;
        std::vector<uint8_t> out2;
        if (!codec_.wrap_audio(opus, static_cast<size_t>(n2), 0, &out2)) continue;
        send_binary(std::move(out2));
        up_frames_++;
        ++sent;
      }
      xz_log::info("preroll: 补发 %d 帧（约 %d ms）", sent, sent * 60);
      preroll_.clear();
    }

    int n = enc_.encode(mono.data(), 960, opus, sizeof(opus));
    if (n <= 0) {
      xz_log::warn("encode: %s", xz_opus::last_error());
      continue;
    }

    // v2：时间戳从队列出队回填（官方 audio_service.cc:580 同做法）。
    // 队列空 = 此刻没有下行在播，发 0，服务端据此只做近端处理。
    // v1/v3 不用时间戳，连计数都不做（否则 ts_miss_ 会无意义地一直涨）。
    uint32_t ts = 0;
    if (cfg_.protocol_version == 2) {
      std::lock_guard<std::mutex> lk(ts_mu_);
      if (!ts_q_.empty()) {
        ts = ts_q_.front();
        ts_q_.pop_front();
        ts_last_ = ts;
        ++ts_hits_;
      } else {
        ++ts_miss_;
      }
    }

    std::vector<uint8_t> out;
    if (!codec_.wrap_audio(opus, static_cast<size_t>(n), ts, &out)) continue;
    send_binary(std::move(out));
    up_frames_++;
  }
}

// ---------------- 网络 ----------------

void Session::send_text(const std::string &s) {
  OutMsg m;
  m.opcode = xz_ws::kText;
  m.data.assign(s.begin(), s.end());
  std::lock_guard<std::mutex> lk(out_mu_);
  if (out_q_.size() > 64) out_q_.pop_front();
  out_q_.push_back(std::move(m));
}

void Session::send_binary(std::vector<uint8_t> &&b) {
  OutMsg m;
  m.opcode = xz_ws::kBinary;
  m.data = std::move(b);
  std::lock_guard<std::mutex> lk(out_mu_);
  if (out_q_.size() > 64) out_q_.pop_front();
  out_q_.push_back(std::move(m));
}

void Session::flush_out() {
  std::deque<OutMsg> q;
  {
    std::lock_guard<std::mutex> lk(out_mu_);
    q.swap(out_q_);
  }
  for (auto &m : q) {
    bool ok = (m.opcode == xz_ws::kText)
                  ? ws_.send_text(std::string(m.data.begin(), m.data.end()))
                  : ws_.send_binary(m.data.data(), m.data.size());
    if (!ok) {
      xz_log::warn("net: send failed: %s", ws_.last_error());
      ws_.close();
      connected_ = false;
      break;
    }
  }
}

bool Session::net_connect_once(std::string *err) {
  std::vector<std::pair<std::string, std::string>> headers;
  if (!token_.empty()) {
    std::string t = token_;
    if (t.rfind("Bearer ", 0) != 0) t = "Bearer " + t;
    headers.emplace_back("Authorization", t);
  }
  headers.emplace_back("Protocol-Version", std::to_string(version_));
  headers.emplace_back("Device-Id", device_id_);
  headers.emplace_back("Client-Id", client_id_);
  headers.emplace_back("User-Agent", cfg_.user_agent);

  if (!ws_.connect(host_.c_str(), port_, path_.c_str(), headers, use_tls_, 5000)) {
    if (err) *err = ws_.last_error();
    return false;
  }
  connected_ = true;
  hdr_logged_ = false;        // 每个连接抓一次下行首帧帧头
  ts_first_logged_ = false;
  dbg_recv_ = 0;              // 临时诊断：每连接重新计数
  bad_frames_ = 0;

  // features.aec 的语义（xiaozhi-esp32 main/protocols/protocol.cc:17-21）：
  //   true  = 请求服务端做 AEC（设备不做，需要 v2 的 timestamp 对齐）
  //   false = 设备自己做 / 关闭
  // server_aec=1 时发 true；本地 DTLN 同时被跳过（见 encode_loop）。
  const bool aec_flag = (cfg_.server_aec != 0);
  // 区域只发给自建服务端（custom）：官方服务端不认这个字段，不发免得任何风险。
  const std::string area = (cfg_.server_mode == "custom") ? cfg_.area : std::string();
  if (!ws_.send_text(codec_.hello(version_, aec_flag, area))) {
    if (err) *err = "发送 hello 失败";
    ws_.close();
    connected_ = false;
    return false;
  }
  if (!wait_hello(10000)) {
    if (err) *err = "等待服务器 hello 超时";
    ws_.close();
    connected_ = false;
    return false;
  }
  return true;
}

bool Session::wait_hello(int timeout_ms) {
  const long long deadline = now_ms() + timeout_ms;
  while (running_ && now_ms() < deadline) {
    flush_out();
    int op = 0;
    std::vector<uint8_t> payload;
    if (!ws_.recv(&op, &payload, 200)) {
      if (ws_.timed_out()) continue;
      return false;
    }
    if (op != xz_ws::kText) continue;

    xz_proto::Event ev;
    std::string err;
    if (!codec_.parse_json(std::string(payload.begin(), payload.end()), &ev, &err)) continue;
    if (ev.type != xz_proto::Event::kHello) continue;

    {
      std::lock_guard<std::mutex> lk(sid_mu_);
      session_id_ = ev.session_id;
    }
    // 新 session_id = 新会话：listen start 必须重发一次（服务端按会话隔离 ASR）。
    listen_started_ = false;
    int rate = ev.audio_params.sample_rate > 0 ? ev.audio_params.sample_rate : 24000;
    down_rate_ = rate;
    dec_.init(rate);
    resampler_.init(rate);
    // 新会话必须清掉上一轮的绝对时间戳，否则旧的 deadline 会让
    // "播放超时/上行超时"在新会话开头立刻误触发。
    listen_start_ = 0;
    listen_cap_ = 0;
    reply_deadline_ = 0;
    spoken_ = false;
    speak_deadline_ = 0;
    set_state(State::kIdle);
    xz_log::info("net: hello ok session=%s down=%dHz", ev.session_id.c_str(), rate);

    if (pending_listen_.exchange(false)) {
      start_listening();
    } else if (audio_active_.load() && !pending_continuous_.load()) {
      // 会话中途断线重连：必须恢复聆听。
      // full_duplex 下不再有"每轮 tts stop → start_listening"这条路径，
      // 少了这一句，重连后会停在 idle，用户说话没有任何反应。
      // ★ 必须排除"唤醒后正在等提示音守卫"的情形（pending_continuous_ 为真）：
      //   有 DLNA 音乐会话时 on_wake() 的 AEC 预热会先把 audio_active_ 置真，
      //   而 hello 往往在唤醒后几十毫秒就回来 —— 原来只看 audio_active_，
      //   会把"预热"误判成"会话中途重连"，立刻 start_listening()，绕过
      //   on_wake 算好的 continuous_at_ 守卫（提示音播完 + 声学余量），
      //   于是"在呢"被收进上行、STT 变「在呢明天天气怎么样？」（2026-12-15 实测）。
      //   守卫到期后由 run() 的 pending_continuous_ 分支开麦，行为不变。
      xz_log::info("net: 重连成功，恢复聆听");
      start_listening();
    }
    return true;
  }
  return false;
}

void Session::net_loop() {
  while (running_) {
    // 会话结束：发 goodbye（能发就发）后关闭连接，并且不再自动重连。
    // socket 只在本线程操作，其它线程通过 pending_goodbye_ 请求。
    if (pending_goodbye_.exchange(false)) {
      std::string sid;
      {
        std::lock_guard<std::mutex> lk(sid_mu_);
        sid = session_id_;
      }
      if (ws_.connected() && !sid.empty()) {
        ws_.send_text(codec_.goodbye(sid));
      }
      ws_.close();
      connected_ = false;
      session_id_.clear();
    }

    if (!ws_.connected()) {
      // 没有会话需求时保持断开：这才是"待唤醒"状态，不要常驻连接。
      if (!want_connection_) {
        usleep(50000);
        continue;
      }
      set_state(State::kConnecting);
      std::string err;
      if (!net_connect_once(&err)) {
        cloud_fail_seq_.fetch_add(1);
        xz_log::warn("net: connect failed: %s", err.c_str());
        for (int i = 0; i < 50 && running_; i++) usleep(100000);  // 5s
        continue;
      }
    }

    flush_out();
    int op = 0;
    std::vector<uint8_t> payload;
    if (!ws_.recv(&op, &payload, 20)) {
      if (ws_.timed_out()) continue;
      xz_log::warn("net: recv failed: %s", ws_.last_error());
      const bool active = (state_ == State::kListening || state_ == State::kSpeaking);
      // 命中退出词后，服务端常常"播完告别语直接断连"，不发 tts stop。
      // 若这里仍按"中途掉线"重连，会重开一轮、多播一遍告别（12-05 07:17 实测）。
      const bool exiting = exit_pending_.load();
      ws_.close();
      connected_ = false;
      if (want_connection_ && active && !exiting) {
        cloud_fail_seq_.fetch_add(1);
        set_state(State::kConnecting);  // 会话中途掉线：保持重连
      } else {
        // 空闲态被对端关闭 = 服务端正常收尾（含静默超时），不再重连。
        want_connection_ = false;
        audio_active_ = false;   // 与 end_session 保持一致：AEC 一起停
        exit_pending_ = false;   // 清掉退出词标记，避免影响下一轮
        listen_started_ = false;
        listen_start_ = 0;
        listen_cap_ = 0;
        reply_deadline_ = 0;
        spoken_ = false;
        speak_deadline_ = 0;
        set_state(State::kIdle);
        xz_log::info("session: %s，等待唤醒", exiting ? "退出词后对端关闭" : "会话结束（对端关闭）");
      }
      continue;
    }

    {
      // 临时诊断：每个连接的前 6 帧打印 op 与长度，确认服务端到底发了什么
      if (dbg_recv_ < 6) {
        ++dbg_recv_;
        xz_log::info("net: 收帧 op=%d len=%zu", op, payload.size());
      }
    }

    if (op == xz_ws::kText) {
      xz_proto::Event ev;
      std::string err;
      if (!codec_.parse_json(std::string(payload.begin(), payload.end()), &ev, &err)) {
        xz_log::warn("net: json: %s", err.c_str());
        continue;
      }
      handle_event(ev);
    } else if (op == xz_ws::kBinary) {
      // 必须走 parse_binary：v2/v3 带帧头，直接丢给 Opus 解码器会把头当音频
      if (codec_.version() != 1 && !hdr_logged_) {
        hdr_logged_ = true;
        char hex[3 * 16 + 1];
        const size_t n = payload.size() < 16 ? payload.size() : 16;
        for (size_t i = 0; i < n; ++i) {
          std::snprintf(hex + i * 3, 4, "%02x ", payload[i]);
        }
        hex[n * 3] = '\0';
        xz_log::info("net: 下行首帧帧头(%zuB) %s", payload.size(), hex);
      }
      xz_proto::Event ev;
      std::string err;
      if (!codec_.parse_binary(payload.data(), payload.size(), &ev, &err)) {
        // 节流：服务端若不认 v2 仍按 v1 发帧，这里会每帧失败（20 次/秒），
        // 不限流会瞬间写满日志并拖慢网络线程
        ++bad_frames_;
        if (bad_frames_ <= 5 || (bad_frames_ % 200) == 0) {
          xz_log::warn("net: binary: %s（累计 %d 帧解析失败）", err.c_str(), bad_frames_);
        }
        continue;
      }
      ++down_frames_;
      handle_audio(ev.audio, ev.timestamp);
    } else if (op == xz_ws::kClose) {
      ws_.close();
      connected_ = false;
      set_state(State::kIdle);
    }
  }
}

// ---------------- 事件 ----------------

void Session::handle_audio(const std::vector<uint8_t> &data, uint32_t timestamp) {
  if (data.empty()) return;
  // 静音期间丢弃所有下行音频（用户 Q3=A）：不许出声，连解码都不做。
  if (xz_volume::muted()) {
    static long long last_log = 0;
    const long long t = now_ms();
    if (t - last_log > 5000) {
      last_log = t;
      xz_log::info("muted: 丢弃下行音频");
    }
    return;
  }

  // v2：把这个下行帧的时间戳排进队列，等上行编码时回填（服务端 AEC 靠它对齐参考）。
  // 放在解码之前：解码失败走 PLC 时 PCM 仍会进播放缓冲，时间戳也要跟着进队。
  if (timestamp > 0) {
    if (!ts_first_logged_) {
      ts_first_logged_ = true;
      xz_log::info("ts[v2]: 收到首个非零下行时间戳 ts=%u", timestamp);
    }
    std::lock_guard<std::mutex> lk(ts_mu_);
    if (ts_q_.size() >= 256) ts_q_.pop_front();   // 上限防积压（约 15 秒）
    ts_q_.push_back(timestamp);
  }

  int n = dec_.decode(data.data(), static_cast<int>(data.size()), dec_pcm_.data(), 5760);
  if (n <= 0) {
    const int frame = (down_rate_.load() / 1000) * 60;
    n = dec_.decode_plc(dec_pcm_.data(), frame > 0 ? frame : 1440);
    if (n <= 0) return;
  }

  size_t frames = resampler_.process(dec_pcm_.data(), static_cast<size_t>(n),
                                     res_pcm_.data(), 8192);
  if (frames > 0) audio_bus::push(audio_bus::Src::Voice, res_pcm_.data(), frames);
}

void Session::handle_event(const xz_proto::Event &ev) {
  switch (ev.type) {
    case xz_proto::Event::kHello:
      break;
    case xz_proto::Event::kStt:
      xz_log::info("stt: %s", ev.text.c_str());
      {
        std::lock_guard<std::mutex> lk(text_mu_);
        last_stt_ = ev.text;
      }
      // 退出词只对"连续对话"有意义：命中后不再自动续听。
      if (cfg_.continuous && !ev.text.empty()) {
        for (const auto &w : cfg_.exit_words) {
          if (!w.empty() && ev.text.find(w) != std::string::npos) {
            exit_pending_ = true;
            xz_log::info("session: 命中退出词「%s」，本句答完结束连续对话", w.c_str());
            break;
          }
        }
      }
      // 服务端已经判定"说完"：停止上传，转为等回复。
      // 这里**不发** listen stop —— 服务端的 VAD 已经收尾了，再发手动 stop
      // 有可能被实现当作"客户端打断"，把正在生成的回答丢掉。
      if (state_ == State::kListening) {
        // full_duplex（设备 AEC + realtime）下**不停上传**：
        // 官方收到 stt 只更新 UI（application.cc:693-705），上传由语音处理开关控制，
        // 全程连续。我们一停，stt → tts start 之间就是一段空档。
        if (!cfg_.full_duplex) uploading_ = false;
        listen_cap_ = 0;
        const int wait = cfg_.reply_wait_ms > 0 ? cfg_.reply_wait_ms : 30000;
        reply_deadline_ = now_ms() + wait;
        xz_log::info("session: 收到 stt，%s（上限 %d ms）",
                     cfg_.full_duplex ? "保持上传等回复" : "停止上传等回复", wait);
      }
      break;
    case xz_proto::Event::kTtsStart:
      // 会话已经主动结束：忽略残留的 tts 事件，避免灯又变绿、音频又进队列。
      // 先清等待标记：哪怕被 ended_ 拦掉，也不能把 deadline 留给下一轮。
      reply_deadline_ = 0;
      // 新一句开始播放 = 上一轮打断的 stop 已经处理完，关掉"本地打断"时间窗，
      // 否则这句短答的 tts stop 落在窗内会被继续当成打断，跳过正常续听。
      local_abort_until_ = 0;
      if (ended_) break;
      // 全双工：播放期间保持上行，服务端才能听到用户插话并打断。
      // 半双工（默认）：停止上行，避免回声被服务端当成用户语音。
      if (cfg_.full_duplex == 0) {
        uploading_ = false;
      } else {
        uploading_ = true;
      }
      // 重置 Opus 解码器（2026-12-05）。
      // 打断后上一段流被中途截断，解码器内部状态停在句子中间；
      // 新流第一帧带着旧状态解码，失败时还会走 decode_plc 用旧状态"预测"一帧，
      // 结果就是 TTS 起播瞬间的爆音（正常播完不会有，因为状态是流结束）。
      // 官方在进入 Speaking 时调 ResetDecoder（application.cc:1090），我们对齐。
      {
        const int rate = down_rate_.load();
        if (rate > 0) {
          dec_.destroy();
          dec_.init(rate);
        }
      }
      audio_bus::clear(audio_bus::Src::Voice);
      set_state(State::kSpeaking);
      speak_deadline_ = now_ms() + 60000;
      break;
    case xz_proto::Event::kTtsStop: {
      speak_deadline_ = 0;
      // 本地打断引起的 stop：interrupt_speaking() 已经发过 abort + listen start，
      // 此刻必须保持在聆听态。否则会出现 0.7.6 实测的那条链：
      //   state=listening → state=idle → "idle 下检测到上行，已强制停止" → 重开麦
      // 结果是用户插话的前 200~300ms 被丢弃，服务端只收到残句（stt: "讲。"）。
      // 用时间窗而不是"消费一次"：本项目已记录服务端一次应答会发多条 tts stop
      // （见 ended_ 的注释），只吸收第一条、第二条仍会掉回 idle。
      const long long abort_until = local_abort_until_.load();
      if (abort_until > 0 && now_ms() <= abort_until && !ended_) {
        uploading_ = true;   // 打断后必须继续上行，服务端才听得到后半句
        if (state_ != State::kListening) set_state(State::kListening);
        xz_log::info("tts: stop 由本地打断触发，保持聆听（不回 idle）");
        break;
      }
      if (ended_) break;
      // full_duplex：对齐官方 application.cc:668-677 —— 收到 tts stop 时若在播放，
      // 直接切到 Listening，不落 idle、不等 guard、不重发 listen start
      // （listen start 由 start_listening 的 listen_started_ 拦掉）。
      // 原实现先进 idle 再等 180ms，两段都会丢音频，而且 idle+uploading 会被
      // run() 的旧规则强制掐断上传，这正是"插话那句收不到"的直接原因。
      // 注意：本分支必须在 set_state(kIdle) 之前，否则 state_ 已经不是 Speaking。
      if (cfg_.full_duplex && state_ == State::kSpeaking) {
        // 退出词仍然要收尾（先于续听判断）
        if (cfg_.continuous && exit_pending_.exchange(false)) {
          xz_log::info("session: 连续对话结束（退出词），等待唤醒");
          end_session("退出词");
          break;
        }
        uploading_ = true;
        set_state(State::kListening);
        const long long now2 = now_ms();
        listen_start_ = now2;
        listen_cap_ = now2 + (cfg_.listen_max_ms > 0 ? cfg_.listen_max_ms : 30000);
        spoken_ = false;
        reply_deadline_ = 0;
        xz_log::info("tts: stop → 直接聆听（full_duplex，不落 idle，上传不断）");
        break;
      }
      // 服务端一次应答可能发多条 tts stop（见上方注释）。第一条已把状态切到
      // Listening，第二条若走下面的 idle 分支，会把状态抖回 idle 并触发一次
      // 续听（start_listening 里还会 hp_.reset()，在连续流上产生瞬态）。
      // full_duplex 下重复的 stop 直接忽略。
      if (cfg_.full_duplex && state_ == State::kListening) {
        xz_log::info("tts: stop 重复到达（已在聆听态），忽略");
        break;
      }
      set_state(State::kIdle);
      if (cfg_.continuous) {
        if (exit_pending_.exchange(false)) {
          // 用户说了"再见"之类：这句答完就真正结束会话（发 goodbye + 断连），
          // 不只是不再续听。否则服务端还会保持会话，用户再说话仍会被采集。
          xz_log::info("session: 连续对话结束（退出词），等待唤醒");
          end_session("退出词");
        } else {
          // 连续对话：tts 结束后紧接着再开一轮聆听。
          // 只等一个短回声保护（prompt::guard_ms）。窗口由 start_listening 统一设置：
          // 无人开口 nospeech 收尾、有人说话交给服务端 VAD、max 硬顶兜底。
          // 顺序同 on_wake：先写时刻、再置 pending（避免 run() 看到 pending 真但时刻是旧的）。
          continuous_at_ = now_ms() + prompt::guard_ms();
          pending_continuous_ = true;
        }
      }
      break;
    }
    case xz_proto::Event::kTtsSentence:
      xz_log::info("tts: %s", ev.text.c_str());
      {
        std::lock_guard<std::mutex> lk(text_mu_);
        // 逐句下发，这里保留"最后一句"，够网页显示当前在说什么。
        last_tts_ = ev.text;
      }
      break;
    case xz_proto::Event::kTtsSentenceEnd:
      break;  // 句子边界，无需处理
    case xz_proto::Event::kLlm:
      xz_log::info("llm: emotion=%s text=%s", ev.emotion.c_str(), ev.text.c_str());
      // 静音期间不要用情绪色盖掉静音红
      // 情绪色保留（用户 2026-11-25：有变化好玩）。每种情绪必须有明确颜色，
      // 未知情绪回到状态色，否则会"保留上一轮的颜色"，看起来像随机。
      if (!xz_volume::muted()) {
        const std::string &e = ev.emotion;
        if (e == "happy") led::set_rgb(0, 180, 60);          // 绿
        else if (e == "laughing" || e == "funny") led::set_rgb(255, 150, 0);  // 橙
        else if (e == "sad") led::set_rgb(0, 60, 180);       // 蓝
        else if (e == "angry") led::set_rgb(200, 20, 20);     // 红
        else if (e == "surprised") led::set_rgb(150, 0, 200); // 紫
        else if (e == "relaxed") led::set_rgb(0, 140, 140);   // 青
        else led::speak();                                    // 未知：回状态色
      }
      break;
    case xz_proto::Event::kNotify: {
      // 云端主动播报：{"type":"notify","audio_url":"...","subtitles":[{start_ms,text}]}
      //
      // 官方语义（78/xiaozhi-esp32 application.cc）：
      //   1) 仅当 state==Idle 且通知播放器空闲时受理，否则整条丢弃；
      //   2) 进入 kDeviceStateNotifying，关闭语音处理、丢弃残留麦克风包；
      //   3) audio_url 由 NotifyPlayer 由设备自行下载播放，播完回 Idle。
      //
      // 我们当前只做"识别 + 取证"：下载音频并打印头部字节，用于确定云端
      // 实际下发的编码格式。**已知格式之前不播放**——盲猜格式会解码失败甚至崩溃。
      // 因此这里不做状态切换，也不动语音处理，行为上只多一条日志 + 一次下载。
      const bool idle = (state_.load() == State::kIdle);
      xz_log::info("notify: url=%.80s subtitles=%d idle=%d", ev.url.c_str(), ev.subtitles,
                   idle ? 1 : 0);
      if (ev.url.empty()) {
        xz_log::warn("notify: 缺少 audio_url，忽略");
        break;
      }
      if (!idle) {
        // 与官方一致：设备忙时不打断当前会话
        xz_log::info("notify: 设备非空闲，忽略（官方同行为）");
        break;
      }
      // 单飞：上一条还没处理完就不再起线程，避免并发写同文件
      if (g_notify_busy.exchange(true)) {
        xz_log::warn("notify: 上一条仍在处理，忽略");
        break;
      }
      std::thread([url = ev.url] {
        xz_http::Request req;
        req.method = "GET";
        req.url = url;
        req.timeout_ms = 20000;
        req.max_body = 8 * 1024 * 1024;
        xz_http::Response resp;
        std::string err;
        if (!xz_http::perform(req, &resp, &err) || resp.status != 200) {
          xz_log::warn("notify: 下载失败 status=%d err=%s", resp.status, err.c_str());
          g_notify_busy = false;
          return;
        }
        char hex[3 * 16 + 1] = {0};
        const size_t n = resp.body.size() < 16 ? resp.body.size() : 16;
        for (size_t i = 0; i < n; i++) {
          std::snprintf(hex + i * 3, 4, "%02x ", static_cast<unsigned char>(resp.body[i]));
        }
        // 只保留第一份样本，避免反复写 flash
        const char *path = "/data/xiaozhi/notify.bin";
        FILE *probe = std::fopen(path, "rb");
        if (probe) {
          std::fclose(probe);
          xz_log::info("notify: 样本已存在，仅记录 size=%zu 头部=%s", resp.body.size(), hex);
        } else {
          FILE *f = std::fopen(path, "wb");
          if (f) {
            std::fwrite(resp.body.data(), 1, resp.body.size(), f);
            std::fclose(f);
            xz_log::info("notify: 样本 %zu 字节 -> %s 头部=%s", resp.body.size(), path, hex);
          } else {
            xz_log::warn("notify: 写文件失败 size=%zu 头部=%s", resp.body.size(), hex);
          }
        }
        g_notify_busy = false;
      }).detach();
      break;
    }
    case xz_proto::Event::kAlert:
      xz_log::warn("alert: %s %s", ev.status.c_str(), ev.message.c_str());
      prompt::play_error(cfg_.spk_dev.c_str());
      if (!xz_volume::muted()) led::error();
      break;
    case xz_proto::Event::kSystem:
      if (ev.command == "reboot" && cfg_.allow_reboot) {
        xz_log::warn("system: reboot requested");
        std::system("reboot");
      } else {
        xz_log::warn("system: 忽略 command=%s (allow_reboot=%d)", ev.command.c_str(),
                     cfg_.allow_reboot);
      }
      break;
    case xz_proto::Event::kMcp: {
      std::string sid;
      std::string payload = mcp_.handle(ev.payload, &sid);
      if (!payload.empty()) {
        if (sid.empty()) {
          std::lock_guard<std::mutex> lk(sid_mu_);
          sid = session_id_;
        }
        send_text(codec_.mcp(sid, payload));
      }
      break;
    }
    case xz_proto::Event::kGoodbye:
      audio_bus::clear(audio_bus::Src::Voice);
      end_session("对端 goodbye");
      break;
    case xz_proto::Event::kAudio:
      handle_audio(ev.audio, ev.timestamp);
      break;
    case xz_proto::Event::kCustom:
      xz_log::info("custom: %s", ev.payload.c_str());
      break;
    case xz_proto::Event::kUnknown:
      xz_log::warn("unknown message: %s", ev.text.c_str());
      break;
    case xz_proto::Event::kNone:
      break;
  }
}

void Session::set_state(State s) {
  // 只改状态与日志，不碰 LED。
  // 为什么：set_state 会被网络线程（tts stop）和 run 线程（续听）同时调用，
  // 两次"写状态 + 写 LED"的交错会让硬件显示与 state_ 不一致 ——
  // 实测表现为"还在收音对话，灯却是灭的"。
  // LED 统一由 run() 单线程按 state_ 刷（20ms，模式不变不写硬件）。
  state_ = s;
  xz_log::info("session: state=%s", state_name().c_str());
}

led_policy::Mode Session::led_mode_for(State s) {
  switch (s) {
    case State::kConnecting: return led_policy::Mode::Connecting;
    case State::kListening: return led_policy::Mode::Listening;
    case State::kSpeaking: return led_policy::Mode::Speaking;
    case State::kError: return led_policy::Mode::Error;
    case State::kIdle:
    case State::kBoot:
    default: return led_policy::Mode::Idle;
  }
}

void Session::interrupt_speaking(const char *reason) {
  if (state_ != State::kSpeaking) return;
  std::string sid;
  {
    std::lock_guard<std::mutex> lk(sid_mu_);
    sid = session_id_;
  }
  // 先登记时间窗，再发 abort：服务端回的 tts stop 必须被识别成"本地打断引起的"，
  // 否则 kTtsStop 会把它当"播完"，掉回 idle 并重开麦（0.7.6 实测的丢字链）。
  local_abort_until_ = now_ms() + 3000;
  if (!sid.empty()) send_text(codec_.abort(sid, reason));
  audio_bus::clear(audio_bus::Src::Voice);
  // 半双工下的 listen start 由 start_listening() 的 force_send 统一处理，
  // 这里不再单独改 listen_started_（两处都改容易漏掉"正常播完续听"那条路）。
  // 不再需要"混合段还需要几帧 AEC"的计数：
  // ring 里残留的混合帧其 ch7 有播放信号，应用条件（ch7 rms>150）自然成立；
  // 播放停止后新采集的帧 ch7 静音，自动还原原始信号。分段是判据的副产品。
  xz_log::info("播放中被打断(%s)，转为聆听", reason);
  // 不清 ring：打断瞬间已采到的几百毫秒正是用户说的头几个字，
  // 清掉会让服务端只收到残句（实测 stt 变成"手机。""方。"）。
  start_listening(false);
}

void Session::start_listening(bool clear_ring) {
  // 会话已被主动结束（退出词/ goodbye）：拒绝残留的续听请求，
  // 只有下一次唤醒（on_wake 会清 ended_）才能重新开始。
  if (ended_) return;
  // 静音期间不监听（用户明确要求）
  if (xz_volume::muted()) return;
  // 诊断录音：只在"新会话"打开一次（覆盖写）。必须在 audio_active_ 置真之前完成，
  // 否则 encode_loop 可能拿着刚被 fclose 的指针去 fwrite。
  // 同一次会话内重复调用 start_listening（hello 前后各一次）不重开，避免把
  // 唤醒后的前几秒覆盖掉。
  const bool new_session = !audio_active_.load();
  if (cfg_.dump_uplink && new_session) {
    ::mkdir("/data/xiaozhi/dump", 0755);
    if (dump_up_) fclose(dump_up_);
    if (dump_mic_) fclose(dump_mic_);
    if (dump_ref_) fclose(dump_ref_);
    dump_up_ = fopen("/data/xiaozhi/dump/uplink.raw", "wb");
    dump_mic_ = fopen("/data/xiaozhi/dump/mic_pre.raw", "wb");
    dump_ref_ = fopen("/data/xiaozhi/dump/ref.raw", "wb");
    dump_bytes_ = 0;
    xz_log::info("dump: 开始录音 uplink/mic_pre/ref（16k S16 mono，上限 6MB≈65 秒）");
  }
  // 音频链路激活：从这里开始 AEC 连续运行，直到 end_session。
  // 放在两个 return 之后，保证被拒绝的续听请求不会误激活。
  audio_active_ = true;
  // 新一轮聆听：清掉 VAD 的内部状态，避免上一轮的语音尾巴把"已开口"直接置位
  if (cfg_.vad_vendor != 0) xz_vad::reset();
  // 用户主动发起（或被连续对话续接）：需要连接，允许 net_loop 建连
  want_connection_ = true;
  std::string sid;
  {
    std::lock_guard<std::mutex> lk(sid_mu_);
    sid = session_id_;
  }
  if (sid.empty()) {
    // 还没连上：等 hello 回来再真正开麦。窗口参数已废弃（见下）。
    pending_listen_ = true;
    set_state(State::kConnecting);
    return;
  }
  if (clear_ring) ring_.clear();
  hp_.reset();
  uploading_ = true;
  // mode=auto：由服务端 VAD 判定说完并收尾（stt/tts 自动到来）。
  // manual 模式下服务端只等客户端显式 listen stop，实测会一直等到本地超时，
  // 表现为「说完话 10 多秒才有反应」。
  // mode=realtime（全双工）：对齐官方 kAecOnDeviceSide 的行为
  // （xiaozhi-esp32 application.cc:1294-1296 → GetDefaultListeningMode 返回 Realtime，
  //   protocol.cc:94-101 → listen 消息带 "mode":"realtime"）。
  // 但 realtime 下**整个会话只发一次**：官方 application.cc:1068-1076 里，
  // 进入 Listening 只在 (play_popup || 语音处理未运行) 时才 SendStartListening，
  // tts stop 那条路径两个条件都不成立 → 不重发。
  // 我们原来每轮都重发，等于让服务端重置 ASR，把打断前那句话丢掉（吞字根因）。
  // 半双工：**每轮续听都必须重发** listen start。
  // 服务端一轮结束后不再接收音频，不发就等于"设备在自言自语"——
  // 实测（16:37 那轮）：上传 30 秒 84 帧/5s、服务端零回应，最后 30 秒硬顶收尾。
  // 半双工下重发是安全的：stt 之后我们就停止上传了，不存在"重置 ASR 丢字"。
  // 全双工：整个会话只发一次（重发会让服务端重置 ASR，把打断前那句话丢掉）。
  const bool force_send = (cfg_.full_duplex == 0);
  if (force_send || !cfg_.session_single_listen_start || !listen_started_.load()) {
    send_text(codec_.listen(sid, "start", cfg_.full_duplex != 0 ? "realtime" : "auto"));
    listen_started_ = true;
  } else {
    xz_log::info("listen start 已在本会话发过，跳过（避免服务端重置 ASR）");
  }
  set_state(State::kListening);
  // 本轮窗口的三个锚点。旧实现这里的绝对截止时间会掐断长句，已废弃：
  //   listen_start_ 起 nospeech 时间无人开口 → A 收尾
  //   listen_cap_   到点 → B 收尾（兜底防噪音）
  //   检测到语音后 spoken_=true，A 失效，说完由服务端 stt 决定
  const long long now = now_ms();
  listen_start_ = now;
  listen_cap_ = now + (cfg_.listen_max_ms > 0 ? cfg_.listen_max_ms : 30000);
  spoken_ = false;
  reply_deadline_ = 0;
}

void Session::stop_listening() {
  uploading_ = false;
  std::string sid;
  {
    std::lock_guard<std::mutex> lk(sid_mu_);
    sid = session_id_;
  }
  if (!sid.empty()) send_text(codec_.listen(sid, "stop", "manual"));
  set_state(State::kIdle);
  // 聆听窗口结束 = 本轮会话结束：按官方语义主动收尾，不再常驻连接。
  // 否则服务端静默超时后会播告别语再断开，我们又重连，形成循环。
  end_session("聆听窗口结束");
}

// 静音键：立即停止本轮对话。
// 由 main 的按键线程调用，所以只置标志 + 清队列；socket 仍由 net_loop 关闭。
void Session::end_for_mute() {
  // ESPHome 后端由 run 线程 tick 实际发 audio_end/stop 并丢弃迟到 TTS；此处只投递取消。
  esphome::request_cancel();
  audio_bus::clear(audio_bus::Src::Voice);
  if (state_ == State::kIdle && !want_connection_.load()) {
    // 本来就没在会话里：不必走 goodbye，灯由 led_policy 处理
    return;
  }
  xz_log::info("session: 静音键，立即结束当前会话");
  end_session("静音");
}

void Session::end_session(const char *reason) {
  uploading_ = false;
  want_connection_ = false;
  audio_active_ = false;   // 音频链路停止：AEC 随之停（下次 start_listening 再开）
  audio_preheat_at_ = 0;   // 预热计时清零（否则下一轮唤醒会被上一轮的时间戳干扰）
  listen_started_ = false; // 下次会话需要重新发 listen start
  ended_ = true;
  listen_start_ = 0;
  listen_cap_ = 0;
  reply_deadline_ = 0;
  spoken_ = false;
  speak_deadline_ = 0;
  // 会话结束：清掉时间戳队列与 pre-roll 补发起点，
  // 避免下一轮拿上一轮的旧 ts / 旧音频当开头
  preroll_from_.store(-1);
  near_start_ms_ = 0;
  vad_edge_ms_ = 0;
  prev_vad_state_ = -1;
  // probe 降噪的"上次状态"也复位，下次唤醒第一帧必定打一行
  last_probe_near_ = -1;
  {
    std::lock_guard<std::mutex> lk(ts_mu_);
    ts_q_.clear();
    ts_hits_ = 0;
    ts_miss_ = 0;
  }
  // socket 只由网络线程操作：这里只置标志，由 net_loop 发 goodbye 并关闭。
  pending_goodbye_ = true;
  set_state(State::kIdle);
  // DLNA：会话结束 → 音乐恢复原音量（若唤醒时压过）。幂等。
  // 放在 set_state 之后：状态先落定，恢复音量不会与状态机抢跑。
  xz_dlna::on_idle();
  xz_sendspin::set_duck(false);   // Sendspin 路同语义恢复（幂等）
  xz_airplay::set_duck(false);
  xz_bt_audio::set_duck(false);
  xz_log::info("session: 会话结束（%s），等待唤醒", reason);
}

void Session::on_wake(const wake::WakeEvent &ev) {
  // 静音期间不响应唤醒（用户 Q:"唤醒了也不响应"）。
  // 采集线程照常跑（否则解除静音后引擎要重启），这里只丢弃事件。
  if (cfg_.xiaozhi == 0) {
    static long long last_xz_off_log = 0;
    const long long t = now_ms();
    if (t - last_xz_off_log > 5000) {
      last_xz_off_log = t;
      xz_log::info("wake: 小智助手已禁用，忽略事件（%s %.2f）", ev.words.c_str(), ev.score);
    }
    return;
  }
  if (xz_volume::muted()) {
    static long long last_log = 0;
    const long long t = now_ms();
    if (t - last_log > 5000) {
      last_log = t;
      xz_log::info("wake: 已静音，忽略唤醒（%s %.2f）", ev.words.c_str(), ev.score);
    }
    return;
  }
  float wake_doa = 0.f;
  if (ev.doa_valid && dsp::normalize_doa(ev.doa, &wake_doa)) {
    last_doa_ = static_cast<int>(std::lround(wake_doa));
  } else {
    const int prev = last_doa_.load();
    xz_log::warn("wake: DOA缺失或非法(raw=%.1f)，上行波束%s", ev.doa,
                 prev == kNoDoa ? "退化为6麦全向平均" : "沿用上次有效DOA");
  }
  xz_log::info("wake: word=%s score=%.2f doa=%.1f valid=%d beam=%d", ev.words.c_str(), ev.score,
               ev.doa, ev.doa_valid ? 1 : 0, last_doa_.load());
  // DLNA：正在放音乐时唤醒 → 把 Media 路压到 dlna_duck（默认 20%），**不暂停**。
  // 必须在下面的 play_wake / start_listening 之前：音乐要先变小声，
  // 后续开麦与 AEC 才能在一个"已经压下去"的环境里工作。
  // 幂等：已经在 duck 就直接返回 true，不会重复压。
  xz_dlna::on_wake();
  xz_sendspin::set_duck(true);   // Sendspin 路同语义（与 run() 的每轮收敛一致）
  xz_airplay::set_duck(true);
  xz_bt_audio::set_duck(true);
  // 唤醒 = 用户主动发起，重新允许建连（上一轮会话可能已经结束并断开）。
  // ★ want_connection_ 放到各分支里置：kIdle/kConnecting 要等守卫的
  //   continuous_at_/pending_continuous_ 写好再建连 —— 否则 hello 理论上
  //   能在守卫标志落定前回来，同样会被当作"会话中途重连"提前开麦。
  ended_ = false;

  if (state_ == State::kSpeaking) {
    want_connection_ = true;
    std::string sid;
    {
      std::lock_guard<std::mutex> lk(sid_mu_);
      sid = session_id_;
    }
    if (!sid.empty()) send_text(codec_.abort(sid, "wake_word_detected"));
    audio_bus::clear(audio_bus::Src::Voice);
    start_listening();
    return;
  }

  if (state_ == State::kListening) {
    want_connection_ = true;
    if (uploading_.load()) {
      // 已经在收音：只把硬顶往后推，不改其它锚点
      listen_cap_ = now_ms() + (cfg_.listen_max_ms > 0 ? cfg_.listen_max_ms : 30000);
      return;
    }
    // 已收到 stt、正在等回复时又喊唤醒词 = 用户要打断，重新开麦。
    std::string sid;
    {
      std::lock_guard<std::mutex> lk(sid_mu_);
      sid = session_id_;
    }
    if (!sid.empty()) send_text(codec_.abort(sid, "wake_word_detected"));
    audio_bus::clear(audio_bus::Src::Voice);
    start_listening();
    return;
  }

  if (state_ == State::kIdle || state_ == State::kConnecting) {
    // ---- AEC 预热（只在"音乐正在放"时做）----
    // 为什么必须有：idle 期 AEC 从来不运行（12-04 定案），滤波器是冷的。
    // 而 DLNA 音乐不停时 duck 只把音量压到 20%，麦克风照样收到音乐；
    // 如果等 start_listening 才点火，前几百毫秒的 AEC 输出基本就是原始音乐。
    // 这里提前点火，用下面"在呢"提示音 + guard 的 ~1 秒让 NLMS 先跟着音乐收敛。
    // 没有音乐时不预热：那属于"改了所有唤醒路径"，不该在这个改动里顺手做。
    if ((xz_dlna::media_playing() || xz_sendspin::playing()) && aec::ready() &&
        !audio_active_.load()) {
      audio_preheat_at_ = now_ms();
      audio_active_ = true;
      xz_log::info("aec: 预热（音乐播放中唤醒，先跟 duck 后的音乐收敛）");
    }
    // 提示音守卫：等"在呢"播完 + 混响衰减再开麦，避免提示音被 STT 收进去。
    // 与 x1va 的时序排除策略一致（prompt::play_wake 返回标称时长）。
    const int ms = prompt::play_wake(cfg_.spk_dev.c_str());
    const int guard = (ms > 0 ? ms : 800) + prompt::guard_ms();
    // 不在这里点灯：提示音守卫期间还没真正开麦，点蓝会被 run() 立刻改回灭。
    // 真正的蓝灯由 state=kListening 驱动。
    // 先写到达时刻、再置 pending：run() 读到 pending 为真时 continuous_at_ 必已是新值
    // （反序的话它会拿上一轮的旧时刻立刻判"到期"，守卫等于没等）。
    continuous_at_ = now_ms() + guard;
    pending_continuous_ = true;
    // 守卫标志落定后才允许建连（见函数开头注释）。
    want_connection_ = true;
    // 窗口参数已并入 start_listening（无人开口 / 硬顶 / 等回复），这里不再传值。
  }
}

void Session::run() {
  bool esp_held_prev = false;
  bool vp_held_prev = false;
  bool vp_collect_prev = false;
  bool last_was_esp = false;
  // HA唤醒先播本地提示音；等提示音+衰减余量后再发VoiceAssistantRequest，避免被STT收录。
  bool esp_route_pending = false;
  long long esp_route_at = 0;
  std::string esp_route_why;
  uint32_t esp_round_seen_seq = esphome::last_round_result().seq;
  bool esp_round_wait = false;
  uint32_t xz_fail_seen = cloud_failures();
  bool xz_offline_armed = false;
  // 与待机路径一致：提醒音播完后保留声学拖尾保护，避免设备自己的提醒音再次触发唤醒。
  constexpr long long kOfflineTailMs = 2200;
  auto duck_for_offline_prompt = [&]() {
    xz_dlna::on_wake();
    xz_sendspin::set_duck(true);
    xz_airplay::set_duck(true);
    xz_bt_audio::set_duck(true);
  };
  auto play_esp_offline = [&](const char *why) {
    if (xz_volume::muted()) return;
    if (now_ms() < prompt_duck_until_ms_.load()) {
      xz_log::info("route: %s，离线提示保护中，忽略重复提醒", why);
      return;
    }
    const int off_ms = prompt::offline_ms();
    if (off_ms > 0) prompt::play_offline(cfg_.spk_dev.c_str());
    prompt_duck_until_ms_.store(now_ms() + off_ms + kOfflineTailMs);
    duck_for_offline_prompt();
    xz_log::warn("route: %s -> HA提示音后补本地离线提醒（offline.wav %dms）", why, off_ms);
  };
  auto play_xz_offline = [&](const char *why) {
    if (xz_volume::muted()) return;
    if (now_ms() < prompt_duck_until_ms_.load()) {
      xz_log::info("route: %s，离线提示保护中，忽略重复小智唤醒", why);
      return;
    }
    const int ack_ms = prompt::play_wake(cfg_.spk_dev.c_str());
    const int off_ms = prompt::offline_ms();
    if (off_ms > 0) prompt::play_offline(cfg_.spk_dev.c_str());
    prompt_duck_until_ms_.store(now_ms() + ack_ms + off_ms + kOfflineTailMs);
    duck_for_offline_prompt();
    xz_log::warn("route: %s -> 小智本地离线提醒（回应%dms + offline.wav %dms）", why, ack_ms,
                 off_ms);
  };
  auto play_xz_after_ack_offline = [&](const char *why) {
    if (xz_volume::muted()) return;
    const int off_ms = prompt::offline_ms();
    if (off_ms > 0) prompt::play_offline(cfg_.spk_dev.c_str());
    prompt_duck_until_ms_.store(now_ms() + off_ms + kOfflineTailMs);
    duck_for_offline_prompt();
    xz_log::warn("route: %s -> 小智唤醒音后补本地离线提醒（offline.wav %dms）", why, off_ms);
  };
  auto try_start_calibration = [&]() {
    if (state_ != State::kIdle || uploading_.load() || audio_active_.load()) {
      acoustic_calib::reject("当前正在会话/处理音频，请等回到待机");
      return;
    }
    if (xz_volume::muted()) {
      acoustic_calib::reject("设备已静音，请先解除静音");
      return;
    }
    if (esphome::voice_active() || esphome::phase() != esphome::Phase::kIdle) {
      acoustic_calib::reject("ESPHome语音正在使用");
      return;
    }
    if (xz_dlna::media_playing() || xz_sendspin::playing() || xz_airplay::status().playing ||
        xz_bt_audio::playing() || audio_out::busy(audio_out::Src::Voice)) {
      acoustic_calib::reject("正在播放媒体/提示音，请先停止");
      return;
    }
    if (voiceprint::busy()) {
      acoustic_calib::reject("声纹录入/试识别进行中");
      return;
    }
    if (acoustic_calib::busy()) {
      acoustic_calib::reject("校准正在进行");
      return;
    }
    std::vector<int16_t> sweep;
    if (!acoustic_calib::begin(&sweep)) {
      acoustic_calib::reject("校准正在进行");
      return;
    }
    if (!audio_out::push_s16_mono_16k(audio_out::Src::Voice, sweep.data(), sweep.size())) {
      acoustic_calib::abort("扫频播放入队失败");
      return;
    }
    xz_log::info("calib: 声学校准开始：播放 2 秒扫频（%zu 帧）并采集原始 8ch；请保持安静",
                 sweep.size());
  };
  while (running_) {
    // 融合后端 ESPHome：非阻塞 poll(0)+限频 mDNS；与音频同线程，不能阻塞20ms节拍。
    esphome::tick();
    {
      const esphome::RoundResult rr = esphome::last_round_result();
      if (esp_round_wait) {
        if (rr.seq != esp_round_seen_seq) {
          esp_round_seen_seq = rr.seq;
          esp_round_wait = false;
          if (rr.fallback_offline) play_esp_offline("HA语音轮次中断或无响应");
        } else if (!esphome::voice_active()) {
          esp_round_wait = false;  // 静音/切换取消，不补播
        }
      } else {
        esp_round_seen_seq = rr.seq;
      }
    }
    if (xz_offline_armed) {
      const State st = state_.load();
      const uint32_t fs = cloud_failures();
      if (!xz_net::online() && st != State::kIdle) {
        xz_offline_armed = false;
        play_xz_after_ack_offline("小智会话中本地网络已断开");
      } else if (fs != xz_fail_seen) {
        xz_fail_seen = fs;
        xz_offline_armed = false;
        play_xz_after_ack_offline("小智云端连接失败");
      }
    }
    if (esp_route_pending && now_ms() >= esp_route_at) {
      esp_route_pending = false;
      if (!xz_volume::muted() && xz_net::online() && esphome::voice_ready() &&
          esphome::begin_voice(cfg_.esphome_wake_word)) {
        audio_active_ = true;
        esp_round_seen_seq = esphome::last_round_result().seq;
        esp_round_wait = true;
        xz_log::info("route: ESPHome提示音结束 -> 已请求HA pipeline（%s）", esp_route_why.c_str());
      } else if (!xz_volume::muted()) {
        const char *why = !xz_net::online() ? "本地网络已断开"
                                            : (!esphome::voice_ready()
                                                   ? "HA连接不新鲜/未订阅API audio"
                                                   : "VoiceAssistantRequest发送失败");
        xz_log::warn("route: ESPHome提示音后HA不可用（%s）", why);
        play_esp_offline(why);
      }
    }
    if (acoustic_calib::enabled()) {
      acoustic_calib::tick();
      if (acoustic_calib::take_request()) try_start_calibration();
    }
    const bool calib_busy = acoustic_calib::enabled() && acoustic_calib::busy();
    if (acoustic_calib::enabled() && acoustic_calib::collecting()) {
      if (xz_volume::muted()) {
        acoustic_calib::abort("采集期间设备被静音");
      } else if (esphome::voice_active() || xz_dlna::media_playing() ||
                 xz_sendspin::playing() || xz_airplay::status().playing || xz_bt_audio::playing()) {
        acoustic_calib::abort("采集期间外部会话或播放介入");
      }
    }
    // 声纹只在用户上行阶段收集（ESPHome=Streaming，小智=uploading_），不把回复期 TTS 当作用户。
    {
      const bool vp_now = voiceprint::enabled() && !xz_volume::muted() && !calib_busy &&
                          (uploading_.load() ||
                           esphome::phase() == esphome::Phase::kStreaming);
      if (vp_now != vp_collect_prev) {
        voiceprint::set_collect(vp_now);
        vp_collect_prev = vp_now;
      }
    }
    // 本地闹钟独立于 HA/语音后端；到期铃声只进统一 Voice 混音队列。
    xz_alarm::tick();
    // LED 的唯一绘制点：单线程按 state_ 刷，避免多线程写硬件造成
    // "还在收音对话但灯是灭的"（模式不变时 set_mode 直接返回，不产生 IO）。
    // tick() 负责音量条的 2 秒到期恢复，平时只是判断。
    led_policy::tick();
    led_policy::set_mode(led_mode_for(state_.load()));
    // ESPHome 租约的 LED/采集活性。静音优先由 led_policy 自己覆盖；离开租约后只清
    // ESPHome 自己点亮的 audio_active_，不干扰可能并行存在的小智状态。
    {
      const esphome::Phase ep = esphome::phase();
      if (ep == esphome::Phase::kWaitingResponse) led_policy::set_mode(led_policy::Mode::Connecting);
      else if (ep == esphome::Phase::kStreaming) led_policy::set_mode(led_policy::Mode::Listening);
      else if (ep == esphome::Phase::kSpeaking || ep == esphome::Phase::kWaitTts)
        led_policy::set_mode(led_policy::Mode::Speaking);
      else if (ep == esphome::Phase::kError) led_policy::set_mode(led_policy::Mode::Error);
      const bool held = esphome::holds_audio();
      const bool vp_held = voiceprint::wants_audio();
      if (held || vp_held) audio_active_ = true;
      else if ((esp_held_prev || vp_held_prev) && state_.load() == State::kIdle) audio_active_ = false;
      esp_held_prev = held;
      vp_held_prev = vp_held;
    }

    // 不变量：idle 状态绝不允许上行（半双工下成立）。
    // full_duplex 例外：播放期本来就在上传，服务端打断后状态可能短暂经过 idle，
    // 此时掐断上传就会丢掉用户正在说的那句话（实测 10:16:56 的"哪个小区"）。
    if (!cfg_.full_duplex && state_ == State::kIdle && uploading_.load()) {
      uploading_ = false;
      xz_log::warn("session: idle 下检测到上行，已强制停止");
    }

    // AEC 预热回收：预热后 8 秒仍未进入聆听/说话，说明这次唤醒没成
    // （连接失败、连上就被拒等）。熄掉 AEC，否则它会一直空转烧 CPU。
    {
      const long long pre = audio_preheat_at_.load();
      if (pre > 0 && audio_active_.load() && state_ != State::kListening &&
          state_ != State::kSpeaking && state_ != State::kConnecting &&
          now_ms() - pre > 8000) {
        audio_preheat_at_ = 0;
        audio_active_ = false;
        xz_log::warn("aec: 预热 8s 内未进入聆听，已回收");
      } else if (pre > 0 &&
                 (state_ == State::kListening || state_ == State::kSpeaking)) {
        // 已经走到正常聆听/说话：预热使命完成，交给 end_session 正常回收
        audio_preheat_at_ = 0;
      }
    }

    // 静音期间不许有会话：若还停在 listening（例如静音发生在续听轮），立即收尾。
    if (xz_volume::muted() && state_ == State::kListening) {
      end_for_mute();
    }
    // 共享静音位也覆盖 ESPHome 租约：Web/HA 设静音或物理249都在 run 线程收尾，
    // tick 会向 HA 发 audio_end/stop + finished(false) 并丢弃迟到 TTS。
    if (xz_volume::muted() && esphome::voice_active()) {
      esphome::request_cancel();
    }

    // 从当前唤醒事件启动一轮 ESPHome：先释放可能的小智会话，再请求唯一 HA pipeline。
    auto start_esp_route = [&](const wake::WakeEvent &e, const char *why) {
      if (xz_volume::muted()) {
        xz_log::info("route: 已静音，忽略 ESPHome 唤醒（%s）", why);
        return;
      }
      if (now_ms() < prompt_duck_until_ms_.load()) {
        xz_log::info("route: 离线提示/尾音保护中，忽略重复 ESPHome 唤醒（%s）", why);
        return;
      }
      if (esp_route_pending) {
        xz_log::info("route: ESPHome提示音/守卫进行中，忽略重复唤醒（%s）", why);
        return;
      }
      // 正常已激活模式的HA路由此前也完全无本地唤醒反馈。使用HA专用提示音（默认短“叮”，
      // 可独立配置）；它与小智“在呢”不同，不改变小智路径的提示音/守卫时序。
      audio_out::clear(audio_out::Src::Voice);
      const int esp_ack_ms = prompt::play_wake_esphome(cfg_.spk_dev.c_str());
      last_was_esp = true;
      float route_doa = 0.f;
      if (e.doa_valid && dsp::normalize_doa(e.doa, &route_doa)) {
        last_doa_ = static_cast<int>(std::lround(route_doa));
      } else {
        const int prev = last_doa_.load();
        xz_log::warn("route: DOA缺失或非法(raw=%.1f)，上行波束%s", e.doa,
                     prev == kNoDoa ? "退化为6麦全向平均" : "沿用上次有效DOA");
      }
      if (state_ == State::kListening || state_ == State::kSpeaking) {
        xz_log::info("route: 小智活跃中命中 ESPHome 词，先结束小智本轮");
        end_session("路由切换到 ESPHome");
      }
      pending_continuous_ = false;
      continuous_at_ = 0;
      ended_ = true;
      const int wait_ms = esp_ack_ms + std::max(180, prompt::guard_ms()) + 120;
      esp_route_pending = true;
      esp_route_at = now_ms() + wait_ms;
      esp_route_why = why;
      std::string w = why ? why : "";
      xz_log::info("route: word=%s score=%.2f doa=%.1f valid=%d beam=%d -> esphome提示音%dms，%dms后请求HA（%s）",
                   e.words.c_str(), e.score, e.doa, e.doa_valid ? 1 : 0, last_doa_.load(),
                   esp_ack_ms, wait_ms, w.c_str());
    };
    wake::WakeEvent ev = wake_.take_event();
    if (ev.valid) {
      if (calib_busy) {
        xz_log::info("calib: 采集/分析期间忽略唤醒事件 %s", ev.words.c_str());
      } else if (!esphome::snapshot().configured) {
        // 兼容基线：esphome=0 时维持原小智行为（所有模型词均唤醒小智）。
        last_was_esp = false;
        on_wake(ev);
      } else if (esphome::matches_esphome_wake(ev.words)) {
        start_esp_route(ev, "wake_word");
      } else if (esphome::matches_xiaozhi_wake(ev.words)) {
        last_was_esp = false;
        esp_route_pending = false;
        if (esphome::voice_active()) {
          esphome::request_cancel();
          esphome::tick();
        }
        if (!xz_net::online()) {
          play_xz_offline("小智小智唤醒但本地网络已断开");
        } else {
          const State before = state_.load();
          xz_fail_seen = cloud_failures();
          xz_log::info("route: word=%s -> xiaozhi", ev.words.c_str());
          on_wake(ev);
          if (!xz_volume::muted() && cfg_.xiaozhi != 0 &&
              (before == State::kIdle || before == State::kConnecting)) {
            xz_offline_armed = true;
          }
        }
      } else {
        xz_log::info("wake: word=%s 未配置路由（默认只启用小智小智/天猫精灵），忽略", ev.words.c_str());
      }
    }
    // 叮咚物理唤醒键与语音唤醒共用 on_wake 的全部语义（提示音、守卫、建连、
    // 打断/续听、DLNA duck、静音忽略）。按键线程只置位，状态切换仍在本线程。
    const bool key_wake = key_wake_req_.exchange(false);
    if (key_wake && calib_busy) {
      xz_log::info("calib: 采集/分析期间忽略物理唤醒键");
    } else if (key_wake) {
      wake::WakeEvent kev;
      kev.valid = true;
      kev.words = "wake_key";
      kev.score = 1.0f;
      kev.doa_valid = dsp::normalize_doa(cfg_.doa_fallback, &kev.doa);
      kev.wku_index = -1;
      kev.is_wakeup = 1;
      const bool key_to_esp =
          esphome::snapshot().configured &&
          (cfg_.wake_key_backend == "esphome" ||
           (cfg_.wake_key_backend == "last" && last_was_esp));
      if (key_to_esp) {
        start_esp_route(kev, "wake_key");
      } else {
        last_was_esp = false;
        esp_route_pending = false;
        on_wake(kev);
      }
    }
    // Web 控制台后端请求（由上报线程置原子，run 线程与按键同路径处理）。
    const bool web_voice = esphome::take_voice_start_request();
    if (web_voice && calib_busy) {
      xz_log::info("calib: 采集/分析期间忽略 Web 发起后端会话请求");
    } else if (web_voice) {
      wake::WakeEvent wev;
      wev.valid = true;
      wev.words = "web_console";
      wev.score = 1.0f;
      wev.doa_valid = dsp::normalize_doa(cfg_.doa_fallback, &wev.doa);
      wev.wku_index = -1;
      wev.is_wakeup = 1;
      xz_log::info("route: Web 控制台请求 -> esphome");
      start_esp_route(wev, "web_backend");
    }

    // DLNA duck 跟随"会话是否活跃"持续收敛（双向幂等，每轮 20ms）。
    // 2026-12-15 真机：对话进行中才恢复播放/投放的音乐不会 duck —— 原来唯一
    // 压音量的地方是 on_wake()，只在"唤醒那一瞬"设一次；先唤醒、之后才开播时
    // media_playing() 还是假（不压），此后没人再压（实测 00:33:48/00:33:52 在
    // state=speaking 期间「播放 [匆匆那年]」，全程无 duck 行、音乐 100%）。
    // 活跃（连接中/聆听/说话，含两轮之间的续听守卫）→ on_wake()（内部判
    // media_playing()，已 duck 直接返回）；不活跃 → on_idle()（已不在 duck 直接
    // 返回）。双向都要，是为了兜住竞态：end_session() 在 net 线程 set_state+on_idle
    // 的同时，这里可能刚读到旧 state_ 又压回去 —— 下一轮走到 else 就自愈恢复。
    // 两者只做原子读/写，正常轮次零日志；首次压下/恢复的日志仍在 xz_dlna 里打。
    {
      const State st = state_.load();
      const bool active = st == State::kConnecting || st == State::kListening ||
                          st == State::kSpeaking || pending_continuous_.load();
      const bool prompt_duck = now_ms() < prompt_duck_until_ms_.load();
      if (active || esphome::voice_active() || prompt_duck) {
        xz_dlna::on_wake();
      } else {
        xz_dlna::on_idle();
      }
      // Sendspin 路的 duck 与上面同源收敛（内部幂等、每轮零日志）：活跃 → 压到
      // dlna_duck，不活跃 → 恢复 1.0；无匹配流时只是改增益状态，不产生副作用。
      // ★ 不能直接用 active：xiaozhi 启动时会先连一次服务器（state=connecting→idle，
      //   无唤醒），这一秒里 MA 往往已开始推流（2026-12-20 实测：重启后 MA 立即续播）。
      //   若把启动预连接当"对话"，音乐会先被压到 20% 再恢复（可听的一下音量塌陷）。
      //   判别：连接中只有"会话已开"（audio_active_）才算；聆听/说话/续听守卫照常。
      const bool ss_active = st == State::kListening || st == State::kSpeaking ||
                             pending_continuous_.load() ||
                             (st == State::kConnecting && audio_active_.load());
      const bool duck_media = ss_active || esphome::voice_active() || prompt_duck;
      xz_sendspin::set_duck(duck_media);
      xz_airplay::set_duck(duck_media);
      xz_bt_audio::set_duck(duck_media);
    }

    // 本地人声打断（模式 3）：判据在编码线程算，这里统一执行状态切换，
    // 与 on_wake 的打断走同一条路，避免和 stop_listening/tts 事件并发改 state_。
    if (interrupt_req_.exchange(false)) {
      if (state_ == State::kSpeaking) {
        interrupt_speaking("voice_detected");
      } else {
        // 请求到达时已经不在播放（TTS 刚好播完）：丢弃，同时清掉补发起点，
        // 否则下一轮正常聆听会把上一轮的旧音频当成本轮开头补发。
        preroll_from_.store(-1);
      }
    }

    const long long now = now_ms();
    if (state_ == State::kListening) {
      // A：从开麦起一直没人开口 → 收尾。一旦 spoken_ 为真，本计时器永久失效。
      if (!spoken_.load() && listen_start_.load() > 0 &&
          now - listen_start_.load() > cfg_.listen_nospeech_ms) {
        xz_log::info("session: %d ms 无人开口，收尾", cfg_.listen_nospeech_ms);
        stop_listening();
      } else if (listen_cap_.load() > 0 && now > listen_cap_.load()) {
        // B：硬顶。防环境噪音/服务端不响应时把会话永久挂在聆听态。
        xz_log::info("session: 聆听硬顶 %d ms，收尾", cfg_.listen_max_ms);
        stop_listening();
      } else if (reply_deadline_.load() > 0 && now > reply_deadline_.load()) {
        // C：已收到 stt（服务端判定说完），但 tts 一直不来。
        xz_log::warn("session: 等回复超时 %d ms", cfg_.reply_wait_ms);
        end_session("等回复超时");
      }
    }
    if (state_ == State::kSpeaking && speak_deadline_.load() > 0 &&
        now > speak_deadline_.load()) {
      xz_log::warn("session: 播放超时，回 idle");
      set_state(State::kIdle);
    }
    if (pending_continuous_.load() && !ended_.load() && continuous_at_.load() > 0 &&
        now >= continuous_at_.load()) {
      // 光等 guard（默认 180ms）不够：喇叭真正静音要 260ms（最后一块 23ms +
      // ALSA 缓冲 139ms + 声学余量 98ms，见 audio_out::busy 的注释），余量为负,
      // 而 guard 只有 180ms。实测 008（2019 固件）有 2/3 的尾音案例在 busy() 已
      // 变假之后仍被收录 —— 就是漏了"声学余量"这一段。
      // 改为等 audio_out::busy() 变假（= 喇叭连混响都散完了）再开麦。
      // 600ms 是**上限**不是固定等待：正常情况下 busy() 在 ~260ms 就变假，
      // 开麦时刻约 260ms；只有真积压（008 下行是突发式到达）时才多等，最多 600ms。
      // 为什么 600：008 实测积压可达 580ms（180 guard + 400 旧上限被撞满），
      // 且下行单窗口最多收到 6.1 秒音频（比实时快 22%），留出余量。
      // 为什么是 busy(Voice) 而不是 busy()：音乐不停时 busy() 恒为真（Media 路
      // 一直有数据），会撞满 600ms 上限再带着音乐开麦，识别必然失败。
      // 开麦真正要等的是 Voice 路（提示音/TTS）自己散完；Media 由 DLNA 的 duck
      // 压低、并由 AEC 当回声消掉（2026-12-13，见 docs/DLNA-方案.md §7.3）。
      const bool still_playing = audio_out::busy(audio_out::Src::Voice);
      const bool wait_timeout = (now - continuous_at_.load()) > 600;
      if (still_playing && !wait_timeout) {
        // 喇叭还在响：保持 pending，下一轮（20ms 后）再看
      } else {
        if (still_playing) {
          xz_log::warn("continuous: 等喇叭静音超时 600ms，强制开麦");
        }
        pending_continuous_ = false;
        if (state_ == State::kIdle || state_ == State::kConnecting) {
          // 窗口由 start_listening 统一设置，这里不再传值。
          // 默认 clear_ring=true：已等到静音，ring 里没有尾音，清掉更干净。
          start_listening();
        }
      }
    }

    usleep(20000);
  }
}

void Session::stop() {
  running_ = false;
  ring_.stop();
  // 无论 running_ 是否已被 request_stop 置 false，都要 join：
  // join 对已退出的线程是安全的；漏 join 会在 audio_out::stop() 时与采集线程竞争。
  if (cap_th_.joinable()) cap_th_.join();
  if (enc_th_.joinable()) enc_th_.join();
  if (net_th_.joinable()) net_th_.join();
  wake_.shutdown();
  // keys 由 main 统一 start/stop（覆盖激活阶段）；这里不碰，
  // 否则会话重连会把还在用的按键线程停掉。
  audio_out::stop();
  led::off();
  xz_log::info("session: stopped");
}

Session::~Session() { stop(); }

}  // namespace xz_session
