// xz_sendspin.cpp —— Sendspin 门面实现（见头文件注释）
#include "xz_sendspin.h"

#include "audio_bus.h"
#include "ss_pair.h"
#include "ss_player.h"
#include "xz_log.h"
#include "xz_volume.h"

#include <atomic>
#include <mutex>
#include <string>

namespace xz_sendspin {
namespace {

// 凭据文件（持久化在 /data/xiaozhi）：身份/长期 PSK/配对 PSK。
// 文件不存在 = 首次启动自动生成；丢了长期 PSK 需在 MA 里重新配对。
// 想复用同一台设备在 MA 里的旧身份时，把 x1va 的同名文件拷到这三个路径即可。
constexpr const char *kIdentityPath = "/data/xiaozhi/sendspin_identity.bin";
constexpr const char *kPskPath = "/data/xiaozhi/sendspin_psk.bin";
constexpr const char *kPairingPskPath = "/data/xiaozhi/sendspin_pairing_psk.bin";

std::atomic<bool> g_enabled{false};   // 配置开且 start 成功
std::atomic<bool> g_running{false};
std::atomic<bool> g_muted{false};
std::atomic<bool> g_ducking{false};
std::atomic<float> g_duck{0.2f};
// 串行化“改静音/duck状态 + 目标计算 + set_gain”。g_last_target用整数比较避免
// 浮点误差导致重复set_gain（重置ramp）；-1=须重新下发。
std::mutex g_gain_mu;
int g_last_target = -1;

std::mutex g_name_mu;
std::string g_name;

std::mutex g_tok_mu;
std::string g_token;
bool g_token_ready = false;

// 目标 = 静音 > duck > 正常。只有目标变化才下发，避免反复重置渐变。
void apply_gain(int ramp_ms) {
  float target;
  if (g_muted.load()) {
    target = 0.0f;
  } else if (g_ducking.load()) {
    target = g_duck.load();
  } else {
    target = 1.0f;
  }
  const int code = static_cast<int>(target * 1000.0f + 0.5f);
  if (code == g_last_target) return;
  g_last_target = code;
  audio_bus::set_gain(audio_bus::Src::Sendspin, target, ramp_ms);
}

}  // namespace

bool start(const xz_config::Config &cfg, const char *version) {
  if (!cfg.sendspin) {
    xz_log::info("sendspin: 未启用（sendspin=0）");
    return true;
  }
  if (g_running.load()) return true;

  // duck 与 DLNA 共用 dlna_duck（用户 2026-12-20 定）。
  {
    std::lock_guard<std::mutex> lk(g_gain_mu);
    g_duck.store(cfg.dlna_duck);
  }

  // 先确保凭据文件存在并拿到配对码：pairing_token() 会生成 identity 与 pairing_psk；
  // ss_player 的 run_listen 启动时直接读 identity 文件，缺了会报"读不到身份文件"退出。
  const std::string tok = pairing_token();

  ss_player::Config sc;
  sc.identity = kIdentityPath;
  sc.psk = kPskPath;
  sc.pairing_psk = kPairingPskPath;
  sc.listen = true;  // 只做 listen 模式：设备广播、MA 反连（不写死 MA 地址）
  sc.listen_port = cfg.sendspin_port;
  sc.gain_db = cfg.sendspin_gain_db;
  sc.sync = cfg.sendspin_sync != 0;
  sc.version = version != nullptr ? version : "";
  // 名字由xz_config finalize补全：自动/基础名派生为<基础名>-MA。
  const std::string nm = cfg.sendspin_name;
  sc.name = nm;
  {
    std::lock_guard<std::mutex> lk(g_name_mu);
    g_name = nm;
  }

  // 启动前把增益状态同步一次：初始按当前是否静音（xz_volume）给目标。
  // 注意必须在 start 之前 audio_bus 已可用（audio_out::start 已做过 init_default）。
  {
    std::lock_guard<std::mutex> lk(g_gain_mu);
    g_muted.store(xz_volume::muted());
    g_ducking.store(false);
    g_last_target = -1;
    apply_gain(0);
  }

  if (!ss_player::start(sc)) {
    xz_log::error("sendspin: 启动失败（ss_player::start 返回 false：identity 路径不可用？）");
    return false;
  }
  g_enabled.store(true);
  g_running.store(true);
  xz_log::info("sendspin: 已启用 [%s]（listen %d，sync=%d，gain=%.1fdB，duck=%.2f）",
               nm.c_str(), cfg.sendspin_port, sc.sync ? 1 : 0,
               static_cast<double>(sc.gain_db), static_cast<double>(cfg.dlna_duck));
  if (!tok.empty()) {
    xz_log::info("sendspin: 配对码（在 MA 播放器设置里粘贴）: %s", tok.c_str());
  } else {
    xz_log::warn("sendspin: 配对码生成失败（凭据文件不可写？）");
  }
  return true;
}

void stop() {
  if (!g_running.exchange(false)) return;
  g_enabled.store(false);
  ss_player::stop();
  {
    std::lock_guard<std::mutex> lk(g_gain_mu);
    g_ducking.store(false);
    g_last_target = -1;
  }
  xz_log::info("sendspin: 已停止");
}

bool running() { return g_running.load(); }

bool playing() { return ss_player::playing(); }

void set_duck(bool on) {
  std::lock_guard<std::mutex> lk(g_gain_mu);
  const bool prev = g_ducking.exchange(on);
  if (prev == on) return;
  // 未启动（sendspin=0 或还没 start）：只记状态，绝不碰 audio_bus 增益 ——
  // 关闭这个功能时行为必须和没有它一模一样。start() 里会按当前状态重新同步。
  if (!g_running.load()) return;
  // 只在有音乐在播时打日志（没播时设增益无听感，但状态要跟着设，供"对话中开播"用）。
  if (ss_player::playing()) {
    if (on) {
      xz_log::info("sendspin: 会话中 → 音乐压到 %.0f%%（不暂停，AEC 照常工作）",
                   static_cast<double>(g_duck.load()) * 100.0);
    } else {
      xz_log::info("sendspin: 会话结束 → 音乐恢复 100%%");
    }
  }
  apply_gain(on ? 150 : 300);
}

void set_muted(bool m) {
  std::lock_guard<std::mutex> lk(g_gain_mu);
  const bool prev = g_muted.exchange(m);
  if (prev == m) return;
  if (!g_running.load()) return;  // 未启动：只记状态，不碰增益（start() 时按 xz_volume 同步）
  apply_gain(m ? 5 : 300);  // 静音 5ms 快速降（不爆音）；解除 300ms 淡入
  xz_log::info("sendspin: %s（增益 %s）", m ? "本地静音" : "解除静音",
               m ? "→0 (5ms)" : "→1 (300ms 淡入)");
}

void reapply_gain() {
  std::lock_guard<std::mutex> lk(g_gain_mu);
  if (!g_running.load()) return;
  // audio_out重启把仲裁层/用户层都复位为1：强制重发两层，不能因旧目标相同而跳过。
  g_last_target = -1;
  apply_gain(0);
  ss_player::reapply_base_gain();
}

Status status() {
  Status st;
  st.enabled = g_enabled.load();
  st.running = g_running.load();
  {
    std::lock_guard<std::mutex> lk(g_name_mu);
    st.name = g_name;
  }
  if (!st.enabled && !st.running) return st;
  const ss_player::Stats ps = ss_player::stats();
  st.connected = ps.connected;
  st.playing = ps.playing;
  st.server = ps.server_name;
  st.buffer_ms = ps.buffer_ms;
  st.frames = ps.frames;
  st.streams = ps.streams;
  st.gaps = ps.gaps;
  st.clock_rtt_ms = ps.clock_rtt_ms;
  st.last_error = ps.last_error;
  return st;
}

std::string pairing_token() {
  std::lock_guard<std::mutex> lk(g_tok_mu);
  if (g_token_ready) return g_token;
  g_token = ss_pair::pairing_token(kIdentityPath, kPairingPskPath);
  g_token_ready = !g_token.empty();
  return g_token;
}

}  // namespace xz_sendspin
