// xz_dlna.cpp —— DMR 门面：启停、唤醒仲裁、状态快照
#include "xz_dlna.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

#include "audio_bus.h"
#include "audio_out.h"
#include "dlna_gena.h"
#include "dlna_http.h"
#include "dlna_player.h"
#include "dlna_ssdp.h"
#include "dlna_state.h"
#include "dlna_net.h"
#include "dlna_util.h"
#include "xz_log.h"

namespace xz_dlna {
namespace {

std::atomic<bool> g_running{false};
std::atomic<bool> g_ducking{false};
std::string g_name;
std::string g_host;
std::string g_uuid;
int g_port = 0;
float g_duck = 0.2f;

// UDN 必须稳定：同一台设备每次重启得到同一个 UDN，否则控制点会当成"新设备"，
// 表现为手机列表里出现两条、分组/收藏丢失。
// 用 FNV-1a 把"名字+端口"散列成 16 字节，再拼成 UUID 样子（不要求真随机）。
std::string make_uuid(const std::string &seed) {
  uint64_t h = 1469598103934665603ULL;
  for (char c : seed) {
    h ^= static_cast<unsigned char>(c);
    h *= 1099511628211ULL;
  }
  // 再混一轮，让高低位都有熵
  uint64_t h2 = h ^ 0x9E3779B97F4A7C15ULL;
  h2 *= 1099511628211ULL;

  char buf[64];
  std::snprintf(buf, sizeof(buf),
                "%08x-%04x-4%03x-8%03x-%04x%08x",
                static_cast<unsigned>(h & 0xFFFFFFFFu),
                static_cast<unsigned>((h >> 32) & 0xFFFFu),
                static_cast<unsigned>((h >> 48) & 0x0FFFu),
                static_cast<unsigned>((h2 >> 8) & 0x0FFFu),
                static_cast<unsigned>(h2 & 0xFFFFu),
                static_cast<unsigned>((h2 >> 16) & 0xFFFFFFFFu));
  return buf;
}

}  // namespace

bool start(const xz_config::Config &cfg) {
  if (!cfg.dlna) {
    xz_log::info("dlna: 未启用（dlna=0）");
    return true;
  }
  if (cfg.dlna_log) {
    // ★ dlna_log=1 必须同时把全局级别降到 debug：verbose 的请求行与 SOAP 动作名
    //   都走 xz_log::debug，而 g_level 默认 1(info)、set_level 从没被调用过 ——
    //   这个键从上线起就"看着有用、实际一行不打"（2026-12-14 排查单曲循环时发现）。
    xz_log::set_level(0);
    xz_log::info("dlna: 报文级日志已开（全局级别=debug，日志量很大，排障完记得关）");
  }
  if (g_running.load()) return true;

  // finalize已给自动名加-DLNA；手工名原样保留。
  g_name = cfg.dlna_name;
  g_port = cfg.dlna_port;
  g_duck = cfg.dlna_duck;
  g_host = dlna_util::local_ip();
  if (g_host.empty()) {
    xz_log::error("dlna: 取不到本机 IP，无法生成 LOCATION（网络还没起来？）");
    return false;
  }
  // UUID 的种子用 MAC，不用显示名：名字现在可以在网页上改（默认还带 MAC 后六位），
  // 拿名字当种子会出现"改个名就变成另一台设备"——手机列表里留一条旧记录、控制也会断。
  // 取不到 MAC 时退回名字（旧行为），至少不会起不来。
  const std::string mac = xz_config::read_wlan_mac();
  g_uuid = make_uuid((mac.empty() ? g_name : mac) + ":" + std::to_string(g_port));
  const std::string location =
      "http://" + g_host + ":" + std::to_string(g_port) + "/rootDesc.xml";

  // ★ 投放端音量独立于设备硬件音量（用户 2026-12-13 定案）：默认满格、不落盘。
  //   绝不能镜像 xz_volume::get() —— 那是"两套音量共用一个旋钮"的旧设计，
  //   会让手机拉音乐音量时把 TTS/提示音一起压小，拉到 0 设备就整个哑了。
  set_client_volume(100);
  dlna_state::set_mute(false);
  dlna_state::set_transport(dlna_state::Transport::kNoMedia);

  dlna_gena::start();
  dlna_player::start();

  dlna_http::Ctx hc;
  hc.uuid = g_uuid;
  hc.friendly_name = g_name;
  hc.host = g_host;
  hc.port = g_port;
  hc.verbose = cfg.dlna_log != 0;
  if (!dlna_http::start(hc)) {
    // HTTP 起不来 = 控制点拿不到描述 = 整个功能不可用，必须回滚已启动的部分
    dlna_gena::stop();
    dlna_player::stop_all();
    xz_log::error("dlna: HTTP 启动失败，DLNA 功能放弃");
    return false;
  }

  dlna_ssdp::Ctx sc;
  sc.uuid = g_uuid;
  sc.location = location;
  sc.verbose = cfg.dlna_log != 0;
  if (!dlna_ssdp::start(sc)) {
    // SSDP 起不来仍可能是"能应答单播 M-SEARCH"，所以只警告不整体失败
    xz_log::warn("dlna: SSDP 启动失败，设备可能搜不到（HTTP 仍可用）");
  }

  g_running.store(true);
  xz_log::info("dlna: 已启用 [%s] %s（端口 %d，duck=%.2f，日志=%s）",
               g_name.c_str(), location.c_str(), g_port,
               static_cast<double>(g_duck),
               cfg.dlna_log ? "详细" : "普通");
  return true;
}

void stop() {
  if (!g_running.exchange(false)) return;
  // 若正在 duck（音乐被压到 20%），先把增益恢复再拆线程：
  // 否则进程退出前这段 audio_bus 一直停在低增益，如果之后还有别的出口用它
  // （例如 announce）就会莫名其妙小一半音量。
  if (g_ducking.exchange(false)) {
    audio_bus::set_gain(audio_bus::Src::Media, 1.0f, 0);
  }
  // 投放端音量的软件增益也一并还原：否则停用 DLNA 后 Media 路会停在低增益，
  // 之后别的出口（announce / Sendspin）用它就会莫名其妙小一半。
  audio_bus::set_base_gain(audio_bus::Src::Media, 1.0f, 0);
  dlna_ssdp::stop();       // 先 byebye，让手机列表立刻移除
  dlna_http::stop();
  dlna_gena::stop();
  dlna_player::stop_all();
  dlna_state::set_transport(dlna_state::Transport::kNoMedia);
  xz_log::info("dlna: 已停止");
}

bool running() { return g_running.load(); }

bool media_playing() {
  if (!g_running.load()) return false;
  // ★ 只有真正在播（PLAYING）才算"在放音乐"；**暂停（PAUSED_PLAYBACK）不算**。
  //   暂停时喇叭没有声音：既没有要压的音量（duck），也没有回声给 AEC 预热。
  //   更重要的是预热会把 audio_active_ 提前置真 —— 唤醒后 hello 到达时，hello
  //   分支（xz_session.cpp “重连成功，恢复聆听”）会误判成"会话中途断线重连"，
  //   绕过提示音守卫直接开麦，"在呢"被收进 STT（2026-12-15 暂停态实测：
  //   `stt: 在明天天气怎么样？`）。原实现把 kPaused/kTransitioning 也算进来，
  //   正是那次事故的放大器。（kTransitioning 全仓目前没人设置，同样不算。）
  return dlna_state::transport() == dlna_state::Transport::kPlaying;
}

bool ducking() { return g_ducking.load(); }

void set_client_volume(int v) {
  if (v < 0) v = 0;
  if (v > 100) v = 100;
  dlna_state::set_volume(v);
  // 只动 Media 这一路的软件增益：设备硬件音量（xz_volume）和 Voice 路都不碰。
  // 200ms 渐变，避免手机拖滑块时一格一格地"咔"。
  audio_bus::set_base_gain(audio_bus::Src::Media, static_cast<float>(v) / 100.0f, 200);
}

int client_volume() { return dlna_state::volume(); }

namespace {

// SOAP Play 与 MCP resume 共用的"进入播放态"核心。
// allow_from_stopped：true = SOAP Play 语义（停止/曲终也能重放）；
//                     false = MCP resume 语义（只从暂停点续播）。
bool start_playing(const char *source, bool allow_from_stopped) {
  if (!g_running.load()) return false;
  const dlna_state::Transport cur = dlna_state::transport();
  if (cur == dlna_state::Transport::kNoMedia) return false;
  if (!allow_from_stopped && cur == dlna_state::Transport::kStopped) return false;
  // 新的播放请求：清掉上一次的“音源中断”等错误
  dlna_state::set_error("");
  // ★ 不能只看状态就早返回。真机踩到过（2026-12-13 01:15）：曲终后播放线程
  //   已正常退出（`到末尾，播放结束` → STOPPED），手机再按播放，我们只把状态
  //   改回 PLAYING、一个字节都没送进声卡 —— 表现就是"手机上在播放，完全没声音"。
  //   更糟的是状态可能停在 PLAYING 而线程早没了，早返回会让之后所有 Play/Seek
  //   全部空转（02:11 的位置还在走，因为位置是时钟推的）。
  //   DMR 语义：Play = "播放当前 URI"，线程不在就重新拉起来。
  if (cur == dlna_state::Transport::kPlaying && dlna_player::active()) {
    return true;
  }
  if (!dlna_player::active()) {
    const std::string u = dlna_state::uri();
    if (u.empty()) return false;
    int64_t from = dlna_state::position_ms();
    // ★ 自然播完后位置停在末尾（见 dlna_player::finish 的 EndPos::kAtEnd）：
    //   那是为了让控制器看到 RelTime == TrackDuration 才知道"播完了"。此时按
    //   Play 必须从头，否则一起流就到末尾、瞬间又结束（听起来还是"没声音"）。
    const int64_t dur = dlna_state::duration_ms();
    if (dur > 0 && from >= dur - 1000) {
      from = 0;
      dlna_state::seek_ms(0);
    } else if (dur <= 0 && from > 0 && dlna_state::last_error().empty()) {
      // 无Xing/Info的MP3总长未知，自然播完后dur=0但位置仍停在末尾；Play应从头。
      // 手工Stop已将位置归零；错误中断会带last_error并保留中断点供重试。
      from = 0;
      dlna_state::seek_ms(0);
    }
    // open 返回 false 只可能是"已经有一个 worker"（竞态），那就按恢复处理
    if (dlna_player::open(u, dlna_state::snapshot().protocol_info, from)) {
      xz_log::info("dlna: 播放 → 重新起流（播放线程已退出，从 %s 开始）",
                   dlna_util::fmt_hms(from > 0 ? from : 0).c_str());
    }
  }
  dlna_state::set_transport(dlna_state::Transport::kPlaying);
  dlna_state::set_playing(true);
  dlna_player::play();
  xz_log::info("dlna: 播放（%s）[%s]", source ? source : "?",
               dlna_state::title().c_str());
  dlna_gena::notify_transport();
  return true;
}

}  // namespace

bool pause_music(const char *source) {
  if (!g_running.load()) return false;
  const dlna_state::Transport cur = dlna_state::transport();
  if (cur == dlna_state::Transport::kNoMedia || cur == dlna_state::Transport::kStopped) {
    return false;
  }
  if (cur == dlna_state::Transport::kPaused) return true;   // 幂等
  dlna_state::set_playing(false);
  dlna_state::set_transport(dlna_state::Transport::kPaused);
  dlna_player::pause();
  xz_log::info("dlna: 暂停（%s）", source ? source : "?");
  dlna_gena::notify_transport();
  return true;
}

bool resume_music(const char *source) {
  if (!g_running.load()) return false;
  const dlna_state::Transport cur = dlna_state::transport();
  if (cur == dlna_state::Transport::kPlaying) return true;   // 已在播：幂等
  if (cur != dlna_state::Transport::kPaused) return false;   // STOPPED/NO_MEDIA 不自动重播
  return start_playing(source, false);
}

bool play_music(const char *source) {
  return start_playing(source, true);
}

bool play_url(const std::string &uri, const std::string &title) {
  if (!g_running.load()) return false;
  // 拉流层只实现明文http；旧代码接受https后由解码层异步失败，调用方却收到成功。
  if (uri.rfind("http://", 0) != 0) return false;
  const dlna_state::Transport cur = dlna_state::transport();
  if (cur == dlna_state::Transport::kPlaying || cur == dlna_state::Transport::kPaused ||
      dlna_player::active()) {
    dlna_player::stop();
  }
  dlna_state::set_error("");
  dlna_state::set_media(uri, "", title.empty() ? "网络媒体" : title, "");
  dlna_state::set_transport(dlna_state::Transport::kStopped);
  // 空 protocolInfo 让拉流层按 HTTP Content-Type + 魔数嗅探，支持 wav/mp3/flac/aac 容器。
  if (!dlna_player::open(uri, "") && !dlna_player::active()) {
    xz_log::warn("dlna: 宿主 URL 点播启动失败 %s", uri.substr(0, 96).c_str());
    return false;
  }
  const bool ok = start_playing("HA/Web", true);
  if (ok) {
    xz_log::info("dlna: 宿主 URL 点播 [%s] %s", title.empty() ? "网络媒体" : title.c_str(),
                 uri.substr(0, 120).c_str());
  }
  return ok;
}

bool stop_music(const char *source) {
  if (!g_running.load()) return false;
  const dlna_state::Transport cur = dlna_state::transport();
  if (cur == dlna_state::Transport::kNoMedia) return false;
  dlna_state::set_error("");
  dlna_player::stop();
  dlna_state::set_playing(false);
  dlna_state::seek_ms(0);
  dlna_state::set_transport(dlna_state::Transport::kStopped);
  audio_out::clear(audio_out::Src::Media);
  xz_log::info("dlna: 停止（%s）", source ? source : "?");
  dlna_gena::notify_transport();
  return true;
}

// 幂等。两个调用点：① 唤醒瞬间（Session::on_wake）；② 会话活跃期间每轮
// （Session::run 主循环）—— 后者补上"对话中才开播/恢复播放"的音乐（2026-12-15）。
bool on_wake() {
  // 只在"真的在播"时 duck：暂停时没有声音要压（也不该打"音乐压到 20%"误导日志）
  if (!media_playing()) return false;
  if (g_ducking.exchange(true)) return true;    // 已经在 duck，不重复压
  // 只压 Media 路：TTS 走 Voice 路，不会被这条影响
  audio_bus::set_gain(audio_bus::Src::Media, g_duck, 150);
  // 文案不说"唤醒"：也可能是对话进行中才开播（如从暂停点恢复）
  xz_log::info("dlna: 会话中 → 音乐压到 %.0f%%（不暂停，AEC 照常工作）",
               static_cast<double>(g_duck) * 100.0);
  return true;
}

void on_idle() {
  if (!g_running.load()) return;
  if (!g_ducking.exchange(false)) return;
  // 恢复原增益。用 ramp 避免音量突变产生咔哒声。
  audio_bus::set_gain(audio_bus::Src::Media, 1.0f, 300);
  xz_log::info("dlna: 会话结束 → 音乐恢复 100%%");
}

Status status() {
  Status s;
  s.running = g_running.load();
  s.ducking = g_ducking.load();
  s.port = g_port;
  s.friendly_name = g_name;
  if (!s.running) return s;
  const dlna_state::Snapshot snap = dlna_state::snapshot();
  s.playing = (snap.transport == dlna_state::Transport::kPlaying);
  s.transport_state = dlna_state::transport_name(snap.transport);
  s.title = snap.title;
  s.codec = snap.codec;
  s.position_ms = static_cast<int>(snap.position_ms);
  s.duration_ms = static_cast<int>(snap.duration_ms);
  // P3 才会有真实的断音/丢帧计数；现在恒 0，别让 webui 以为是"完美运行"
  s.underruns = 0;
  s.drops = 0;
  s.last_error = snap.last_error;
  return s;
}

}  // namespace xz_dlna
