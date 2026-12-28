// ss_player.cpp —— Sendspin 播放线程实现
#include "ss_player.h"
#include "xz_log.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "audio_bus.h"
#include "ss_json.h"
#include "ss_discover.h"
#include "ss_pair.h"
#include "ss_proto.h"

namespace ss_player {
namespace {

// ---- 只在本线程访问的状态 ----
Config g_cfg;
std::thread g_thread;
std::atomic<bool> g_run{false};
std::atomic<bool> g_connected{false};
std::atomic<bool> g_playing{false};   // stream/start ~ stream/end
std::atomic<long long> g_frames{0};
std::atomic<int> g_streams{0};
std::atomic<int> g_gaps{0};
std::atomic<unsigned> g_pushes{0};

// 快照字段（跨线程读，用锁保护）
std::mutex g_mu;
std::string g_last_error;
std::string g_server_name;

// ---- MA 侧音量/静音（server/command 的 player 对象）----
// 与设备静音键、HA 的 output_mute 都独立：
//   设备静音键 → 仲裁层增益（set_gain）      ← 本机策略
//   MA 音量/静音 → 用户层增益（set_base_gain）← 外部命令
// 最终输出 = 样本 × 仲裁 × 用户，互不覆盖（调 MA 音量不会把静音/duck 弄乱）。
std::atomic<int> g_volume{100};        // 0..100（MA 播放器音量滑块）
std::atomic<bool> g_soft_muted{false};  // MA 的静音（player command mute）
// ---- 同步播放状态（对齐 sendspin-cpp 的 sync_task 模型）----
// playtime = "已送进总线的最后一帧，什么时候播完"（本地时钟）。每推一帧就加上该帧时长。
// 这是官方实现的唯一基准：不猜水位、不设目标缓冲深度。
//
// 为什么不能用水位（ring 深度）：ring 深度只是"还没被 ALSA 取走的量"，
// 一旦限速的 sleep 把读取循环堵住，深度和真实播放位置就会脱节
// （实测三台各自的"提前量"差到 5 倍，其实是我们自己的测量被 sleep 污染）。
long long g_playtime_us = 0;      // 0 = 本次 stream 还没初始化
unsigned g_sched_stream = 0;      // 已初始化的 stream 编号（区分每次开播）
int g_skip_streak = 0;            // 连续迟到丢块；换连接/重建后必须清零
long long g_silence_frames = 0;   // 累计补的静音帧（诊断）
std::atomic<long long> g_skipped_chunks{0};   // 累计因"已经太晚"丢弃的块（诊断，stats跨线程读）

// 补静音：把 us 微秒的静音真的推进总线（不是"延迟输出"）。
// ★ 参考实现的做法：静音是普通数据，照样占队列、照样被声卡按实时消费，
//   所以 playtime 才跟着往前走。我们最初用 set_start_delay_ms 让 mix() 吐静音，
//   ring 里不落数据，ALSA 一拉就把深度归零，等于白垫。
void push_silence_us(long long us) {
  if (us <= 0) return;
  const long long frames = us * g_cfg.sample_rate / 1000000;
  if (frames <= 0) return;
  static std::vector<int32_t> zeros;
  const size_t kChunk = 4096;
  if (zeros.size() < kChunk * 2) zeros.assign(kChunk * 2, 0);
  long long left = frames;
  while (left > 0) {
    size_t n = static_cast<size_t>(left > static_cast<long long>(kChunk) ? kChunk : left);
    audio_bus::push(audio_bus::Src::Sendspin, zeros.data(), n);
    left -= static_cast<long long>(n);
  }
  g_silence_frames += frames;
}

// 缓冲上限：ring 是 8.0s（audio_bus 默认），上限 7s（正常永远碰不到，只在
// MA 异常突发时兜底）。超过就小步等待（5ms 一轮），绝不长时间 sleep ——
// 那会把 server/time 的应答也一起堵住。
constexpr long long kQueueCapUs = 7000000;  // ring 8.0s 减 1s 余量（正常永远碰不到）

void apply_volume(int ramp_ms) {
  float v = g_soft_muted.load() ? 0.0f : static_cast<float>(g_volume.load()) / 100.0f;
  audio_bus::set_base_gain(audio_bus::Src::Sendspin, v, ramp_ms);
}

// ---- 时钟同步（第 1 步：只测量）----
// 为什么设备必须参与：音频帧头 timestamp_us 是"该在 MA 的什么时刻出声"，
// 而每台设备的晶振快慢不同（±50~100ppm），要把服务器时间换算成本地时间，
// 只能由设备自己做 NTP 式往返测量。MA 的延迟设置只解决"整体延后"，
// 解决不了多台之间的对齐（详见 docs/20 §10.5）。
long long g_clock_offset_us = 0;  // server - local（当前估计）
long long g_clock_delay_us = 0;   // 单向延迟估计（RTT/2 扣掉服务端处理）
int g_clock_samples = 0;          // 已处理的样本数
long long ts_last_send_us = 0;    // 上次发 client/time 的本地时刻（0 = 立刻发）

// ★ 样本处理策略（2026-11-01 实测得出）：
//   MA 2.10.9 回 server/time 有约 1.3 秒的**固定**延迟（播放中也一样，不是省电、
//   不是我们读得晚）。RTT 1.3s 的样本若直接取绝对值，offset 会偏几百 ms；
//   但延迟固定 ⇒ **相邻样本做差时延迟相互抵消**，差分正好等于真实漂移。
//   所以：
//     · 首次或 RTT 更小的样本 → 用它做绝对基准（最准的一次）
//     · 其余样本 → 只取差分累加，跟随晶振漂移（约 300ppm，10 秒 3ms）
//     · 单次跳变 > 500ms 视为异常（延迟突变），不采纳差分
std::atomic<long long> g_clock_best_rtt{0};   // 0 = 还没有基准；serve写、stats跨线程读
long long g_clock_prev_sample = 0;
long long g_clock_last_baseline_us = 0;  // 上次用绝对样本刷新 offset 的时刻（0=从未）

long long mono_us() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<long long>(ts.tv_sec) * 1000000LL + ts.tv_nsec / 1000;
}

// 上报 client/state（player 对象）。
// ★ supported_commands 必须在这里声明（新版规范把命令声明从 client/hello 挪到了
//   client/state 的 player 对象里，aiosendspin player.py："Required in every player
//   object"）。不声明的话 MA 不会给音量控件、也不会发 volume/mute 命令。
// min_buffer_ms 故意设大（400ms）：我们实测播放中 ring depth 经常是 0
// （MA 按实时推流），断流靠它让 MA 多提前推一点。
bool send_client_state(ss_proto::Session *sess) {
  // ★ available 必须恒报 true（v0.5.11 回退，v0.5.10 的"如实上报"是错的）：
  //   规范语义是"时钟已同步"，但 MA 2.10.9 的 provider 把 client/state 的
  //   available 直接映射成**播放器可用性** —— 连接建立时我们还没时钟基准，
  //   报 false → MA 把播放器标记为不可用 → 用户点播放 MA 不下发 stream/start，
  //   而我们此后只有音量/静音变化才重发 client/state → 永远卡死不可用
  //   （2026-11-01 19:30 三台实测：部署后全部无法播放）。
  //   将来若要恢复"同步前报 false"，必须同时满足：握手期间就完成时钟基准
  //   （连接内密集采样）+ 基准建立后立即重发 client/state=true。
  char buf[512];
  snprintf(buf, sizeof(buf),
           "{\"type\":\"client/state\",\"payload\":{"
           "\"available\":true,"
           "\"player\":{"
           "\"supported_commands\":[\"volume\",\"mute\"],"
           "\"volume\":%d,"
           "\"muted\":%s,"
           "\"output_delay_ms\":0,"
           "\"required_lead_time_ms\":150,"
           "\"min_buffer_ms\":400}}}",
           g_volume.load(), g_soft_muted.load() ? "true" : "false");
  return sess->send_json(buf);
}

void set_error(const std::string &e) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_last_error = e;
}
void set_server(const std::string &n) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_server_name = n;
}

// 可被 stop() 打断的睡眠
void sleep_ms_int(int ms) {
  while (ms > 0 && g_run.load()) {
    int slice = ms > 20 ? 20 : ms;
    std::this_thread::sleep_for(std::chrono::milliseconds(slice));
    ms -= slice;
  }
}

bool read_file32(const std::string &path, uint8_t out[32]) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return false;
  size_t n = fread(out, 1, 32, f);
  fclose(f);
  return n == 32;
}

// 未配对时用的公开常量：SHA256("sendspin-sentinel-psk-v1")
// 用它只能"连上"，MA 不会给 player@v1（需要操作员批准或配对）。
const uint8_t kSentinelPsk[32] = {0x1b, 0x5e, 0x24, 0xdb, 0xc1, 0xae, 0xd9, 0x5f,
                                  0xc2, 0xa5, 0xa3, 0x38, 0xa9, 0x0c, 0x05, 0xdf,
                                  0x44, 0xbd, 0x10, 0xf5, 0xec, 0x1f, 0x4c, 0xd6,
                                  0x6c, 0xbf, 0x86, 0x27, 0x27, 0x67, 0xb9, 0xd3};

// ws://host:port/path
bool parse_url(const std::string &url, std::string *host, int *port, std::string *path) {
  const std::string p = "ws://";
  if (url.compare(0, p.size(), p) != 0) return false;
  std::string rest = url.substr(p.size());
  size_t slash = rest.find('/');
  std::string hostport = slash == std::string::npos ? rest : rest.substr(0, slash);
  *path = slash == std::string::npos ? "/sendspin" : rest.substr(slash);
  size_t colon = hostport.find(':');
  if (colon == std::string::npos) {
    *host = hostport;
    *port = 8927;
  } else {
    *host = hostport.substr(0, colon);
    *port = atoi(hostport.c_str() + colon + 1);
  }
  return !host->empty() && *port > 0;
}

// ---------------------------------------------------------------------------
// 线程主体：connect 模式（设备主动连 MA）
// ---------------------------------------------------------------------------
void serve(ss_proto::Session *sess);

// 等一条指定 type 的 JSON 消息（期间其它消息直接丢弃）。
// 配对交换只有两步，用不到通用事件循环。
bool wait_json_type(ss_proto::Session *sess, const char *want, int timeout_ms) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (g_run.load() && std::chrono::steady_clock::now() < deadline) {
    std::vector<uint8_t> plain;
    if (!sess->recv_raw(&plain, 500)) {
      if (sess->idle()) continue;
      return false;
    }
    if (plain.empty() || plain[0] != 0) continue;  // 只要 JSON
    std::string json(reinterpret_cast<char *>(plain.data() + 1), plain.size() - 1);
    ss_json::ValuePtr doc;
    if (!ss_json::parse(json, &doc)) continue;
    auto t = doc->get("type");
    std::string tname = (t && t->is_string()) ? t->str : "";
    if (tname == want) return true;
    xz_log::info("[sendspin] 配对期间收到 %s（忽略）", tname.c_str());
  }
  return false;
}

// 配对报文交换（Pairing PSK 流程）：
//   client/pair-init{pairing_index} → client/pair-finalize{long_term_psk}
//   → server/pair-finalize
//
// ★ 这里**没有** server/pair-init：新版规范（aiosendspin noise/pairing.py 的
//   run_pairing_psk_client）是 pair-init 之后立刻发 pair-finalize，server 只在
//   最后回一条 server/pair-finalize。v0.5.0 按旧版流程在中间傻等 server/pair-init，
//   20 秒超时 → 配对必然失败（2026-11-01 008 真机实测暴露）。
//
// 配对成功后 MA 会在同一连接内发起 Noise 重握手（noise/handshake，换到新 PSK）；
// 我们不等它 —— 直接保存并断开，MA 随后会用长期 PSK 重新反连（listen 模式下
// 反连本来就由 MA 发起，不需要保持这条连接）。
bool do_pairing(ss_proto::Session *sess) {
  xz_log::info("[sendspin] MA 要求配对，开始交换");
  // pairing_index = 自上一条 server/activate 起的计数。我们刚握手完、只收到过一条
  // activate（就是要求配对这条），所以从 1 开始。
  if (!sess->send_json("{\"type\":\"client/pair-init\",\"payload\":{\"pairing_index\":1}}")) {
    xz_log::info("[sendspin] 发 client/pair-init 失败");
    return false;
  }
  uint8_t lt[32];
  if (!ss_pair::random32(lt)) {
    xz_log::info("[sendspin] 生成长期 PSK 失败");
    return false;
  }
  std::string lt_b64 = ss_pair::base64url(lt, 32);  // 43 字符
  std::string msg =
      "{\"type\":\"client/pair-finalize\",\"payload\":{\"long_term_psk\":\"" + lt_b64 + "\"}}";
  if (!sess->send_json(msg)) {
    xz_log::info("[sendspin] 发 client/pair-finalize 失败");
    return false;
  }
  if (!wait_json_type(sess, "server/pair-finalize", 20000)) {
    xz_log::info("[sendspin] 等 server/pair-finalize 超时");
    return false;
  }
  if (!ss_pair::save(g_cfg.psk, lt)) {
    xz_log::info("[sendspin] 长期 PSK 写盘失败: %s", g_cfg.psk.c_str());
    return false;
  }
  xz_log::info("[sendspin] ✅ 配对成功，长期 PSK 已保存到 %s", g_cfg.psk.c_str());
  return true;
}

void run_connect() {
  // url 为 "auto"（或空）= 用 mDNS 自己找 MA。
  // 规范里没有"填 IP"这回事：客户端发起模式下服务器广播 _sendspin-server._tcp，
  // 客户端查 mDNS 拿地址。写死 IP 换网络就失效，所以默认走自动发现。
  // 发现策略：sendspin_url=auto → 只靠 mDNS；否则 mDNS 先试、失败用配置的 URL。
  // ★ 实测：MA 不广播 _sendspin-server._tcp，所以"只靠 mDNS"在 MA 上必然失败；
  //   保留它给符合规范的服务器用。有 URL 兜底才不会把设备变砖。
  const bool only_discover = (g_cfg.url.empty() || g_cfg.url == "auto");
  std::string cfg_host, cfg_path;
  int cfg_port = 8927;
  if (!only_discover && !parse_url(g_cfg.url, &cfg_host, &cfg_port, &cfg_path)) {
    set_error("sendspin_url 格式不对（要 auto 或 ws://IP:端口/路径）");
    return;
  }
  std::string host, path;
  int port = 8927;
  bool resolved = false;

  uint8_t priv[32] = {0};
  if (!read_file32(g_cfg.identity, priv)) {
    set_error("读不到身份文件: " + g_cfg.identity);
    return;
  }

  uint8_t lt_psk[32];
  bool paired = read_file32(g_cfg.psk, lt_psk);
  uint8_t pair_psk[32] = {0};
  bool have_pair = read_file32(g_cfg.pairing_psk, pair_psk);
  xz_log::info("[sendspin] 凭据: 长期PSK=%s 配对PSK=%s", paired ? "有" : "无",
         have_pair ? "有" : "无");

  // ---- 握手 PSK 候选表（按顺序轮换）----
  // 为什么必须轮换：MA 那边一旦删掉这台播放器（或恢复出厂/换服务器），
  // 我们自己手里的长期 PSK 就作废了。如果只试 LT，就会永远连不上、无限重试。
  // 顺序：长期 PSK → 配对 PSK → Sentinel。任何一次连接成功就把指针归零。
  // ★ 必须可重建（复核确认）：v0.5.x 只在启动时建一次 —— 首次配对成功后表里
  //   没有新长期 PSK，MA 切到长期 PSK 握手就连不上，只能永远轮换配对/Sentinel。
  //   listen 模式一直有 rebuild_entries，connect 模式漏了，这里补齐。
  struct Cand {
    uint8_t key[32];
    const char *label;
  };
  Cand cands[3];
  int ncand = 0;
  auto rebuild_cands = [&]() {
    ncand = 0;
    if (paired) {
      memcpy(cands[ncand].key, lt_psk, 32);
      cands[ncand++].label = "长期PSK";
    }
    if (have_pair) {
      memcpy(cands[ncand].key, pair_psk, 32);
      cands[ncand++].label = "配对PSK";
    }
    memcpy(cands[ncand].key, kSentinelPsk, 32);
    cands[ncand++].label = "Sentinel";
  };
  rebuild_cands();
  int ci = 0;

  // 未配对时的握手候选顺序：配对 PSK → Sentinel。
  // 依据：操作员在 MA 里提交配对码后，MA 按 client_id 记住这台的配对 PSK，
  // 新连接会用它握手。没提交之前用配对 PSK 会被拒，所以两个都试（每轮切换）。
  // 每轮失败会断开重连，顺带把"等操作员提交"变成轮询（见下面 not paired 的 sleep）。
  int attempt = 0;

  int backoff_ms = 2000;
  while (g_run.load()) {
    if (g_cfg.discover && !resolved) {
      ss_discover::Server srv;
      xz_log::info("[sendspin] mDNS 查找 _sendspin-server._tcp ...");
      if (ss_discover::find_server(&srv, 2500)) {
        host = srv.ip;
        port = srv.port;
        path = srv.path;
        resolved = true;
        xz_log::info("[sendspin] 发现服务器: %s:%d%s%s%s", host.c_str(), port, path.c_str(),
               srv.name.empty() ? "" : " 名字=", srv.name.c_str());
      } else if (only_discover) {
        xz_log::info("[sendspin] mDNS 没找到服务器（%d ms 后重试）", backoff_ms);
        set_error("mDNS 没找到 Sendspin 服务器");
        sleep_ms_int(backoff_ms);
        backoff_ms = backoff_ms < 30000 ? backoff_ms * 2 : 30000;
        continue;
      } else {
        xz_log::info("[sendspin] mDNS 没找到，回退到配置的地址 %s", g_cfg.url.c_str());
        host = cfg_host;
        port = cfg_port;
        path = cfg_path;
        resolved = true;
      }
    } else if (!resolved) {
      host = cfg_host;
      port = cfg_port;
      path = cfg_path;
      resolved = true;
    }

    ss_proto::Session sess;
    ss_proto::Config sc;
    sc.host = host.c_str();
    sc.port = port;
    sc.path = path;
    memcpy(sc.client_priv, priv, 32);
    const Cand &cand = cands[ci];
    memcpy(sc.psk, cand.key, 32);
    sc.client_name = g_cfg.name.empty() ? "X1 Voice Assistant" : g_cfg.name;
    sc.product_name = "X1";
    sc.manufacturer = "DIY";
    sc.software_version = g_cfg.version;

    xz_log::info("[sendspin] 连接 %s:%d%s （用 %s）...", host.c_str(), port, path.c_str(),
           cand.label);
    if (!sess.connect(sc)) {
      std::string e = sess.last_error();
      xz_log::info("[sendspin] 用 %s 连接失败: %s", cand.label, e.c_str());
      set_error(e);
      ci = (ci + 1) % ncand;  // 换下一个候选，全部试完再退避
      if (ci == 0) {
        sleep_ms_int(backoff_ms);
        backoff_ms = backoff_ms < 30000 ? backoff_ms * 2 : 30000;
      } else {
        sleep_ms_int(500);
      }
      continue;
    }

    bool has_player = false;
    for (auto &r : sess.active_roles()) {
      if (r == "player@v1") has_player = true;
    }
    xz_log::info("[sendspin] 已连上 %s，角色 %zu 个%s", sess.server().name.c_str(),
           sess.active_roles().size(), has_player ? "（含 player@v1）" : "（无播放权）");
    set_server(sess.server().name);
    set_error("");
    g_connected.store(has_player);
    send_client_state(&sess);  // 声明 volume/mute 支持 + 当前音量（MA 才会给控件）
    backoff_ms = 2000;
    if (strcmp(cand.label, "长期PSK") != 0 && paired) {
      // 长期 PSK 没被接受、却用别的 PSK 连上了 ⇒ MA 已经把我们忘了，
      // 手里的 LT 是作废的。改名保留（不删），下次直接用配对/Sentinel。
      std::string stale = g_cfg.psk + ".stale";
      if (rename(g_cfg.psk.c_str(), stale.c_str()) == 0) {
        xz_log::info("[sendspin] 长期 PSK 已失效，改名为 %s（保留备查）", stale.c_str());
        paired = false;
        rebuild_cands();  // 把失效的长期 PSK 从候选表里去掉
      }
    }
    ci = 0;

    // MA 要求配对 → 走配对报文交换（成功会落盘长期 PSK）
    bool want_pair = false;
    for (auto &a : sess.activities()) {
      if (a == "pairing") want_pair = true;
    }
    if (want_pair) {
      if (do_pairing(&sess)) {
        xz_log::info("[sendspin] 配对完成，断开重连以使用长期 PSK");
        sess.close();
        g_connected.store(false);
        // 重新读长期 PSK 并重建候选表（否则表里没有新长期 PSK，下一轮连不上）
        paired = read_file32(g_cfg.psk, lt_psk);
        rebuild_cands();
        sleep_ms_int(1000);
        continue;
      }
      xz_log::info("[sendspin] 配对失败");
      sess.close();
      g_connected.store(false);
      sleep_ms_int(5000);
      continue;
    }

    // ★ 连上就保持住，不要周期断开。
    //   原因：MA 的配对界面要求播放器**在线**才显示安全状态和 Setup；
    //   每 8 秒断一次会让它看起来时有时无，操作员根本点不到。
    //   操作员提交配对码后，MA 会在**这条连接内**发起重握手（见 serve 里的日志）。
    if (!has_player) {
      xz_log::info("[sendspin] 已连上但无播放权（未配对）。保持连接，等操作员在 MA 里提交配对码");
    }
    serve(&sess);

    g_connected.store(false);
    g_playing.store(false);
    audio_bus::clear(audio_bus::Src::Sendspin);
    sess.close();
    if (!g_run.load()) break;
    xz_log::info("[sendspin] 连接断开，2 秒后重连");
    sleep_ms_int(2000);
  }
  xz_log::info("[sendspin] 线程退出");
}

// ---------------------------------------------------------------------------
// listen 模式（服务端发起，规范推荐）：广播 _sendspin._tcp → MA 反连我们
//
// 与 connect 模式的分工（aiosendspin 源码确认的三个事实）：
// 1. MA browse 到广播后**自动反连**，无需配置 —— 设备从此不用知道 MA 的地址；
// 2. WS 方向反了（设备是 WS 服务端），但协议消息顺序完全不变：
//    设备仍先发 client/init、仍是 Noise responder（Session::connect_accepted 已封装）；
// 3. MA 用哪把 PSK 由它发的 msg1 里的 psk_id 决定，设备按 id 匹配本地候选，
//    不再需要 connect 模式那套"逐个候选试"的轮换。
// 合规约束：广播期间绝不能主动连 MA（协议会标记 noncompliance），两模式互斥。
// ---------------------------------------------------------------------------
void run_listen() {
  uint8_t priv[32] = {0};
  if (!read_file32(g_cfg.identity, priv)) {
    set_error("读不到身份文件: " + g_cfg.identity);
    return;
  }
  std::string client_id = ss_pair::client_id_from_private(priv);
  if (client_id.empty()) {
    set_error("推导 client_id 失败");
    return;
  }

  // ---- 凭据与 PSK 候选 ----
  uint8_t lt_psk[32];
  bool paired = read_file32(g_cfg.psk, lt_psk);
  uint8_t pair_psk[32] = {0};
  bool have_pair = read_file32(g_cfg.pairing_psk, pair_psk);
  xz_log::info("[sendspin] 凭据: 长期PSK=%s 配对PSK=%s", paired ? "有" : "无",
         have_pair ? "有" : "无");

  // 从磁盘状态重建 PSK 候选表。启动时、配对成功后、PSK 失效后都调它 ——
  // 文件是唯一真相，不靠内存里的局部状态推，避免"漏了某条路径"。
  // 顺序：长期 → 配对 → Sentinel。
  // ★ v0.5.0 曾把"配对后补长期 PSK"写成 `if (paired && entries.empty())`：
  //   首次配对时 entries 里还有【配对PSK, Sentinel】两项、不空 → 长期 PSK
  //   永远进不了候选表 → MA 用长期 PSK 反连时 psk_id 匹配不上 → 死循环到重启。
  //   2026-11-01 复核发现，改为无条件重建。
  std::vector<ss_proto::Config::PskEntry> entries;
  auto rebuild_entries = [&]() {
    entries.clear();
    if (paired) {
      ss_proto::Config::PskEntry e;
      memcpy(e.key, lt_psk, 32);
      e.label = "长期PSK";
      entries.push_back(e);
    }
    if (have_pair) {
      ss_proto::Config::PskEntry e;
      memcpy(e.key, pair_psk, 32);
      e.label = "配对PSK";
      entries.push_back(e);
    }
    ss_proto::Config::PskEntry s;
    memcpy(s.key, kSentinelPsk, 32);
    s.label = "Sentinel";
    entries.push_back(s);
  };
  rebuild_entries();

  // ---- WS 监听 + mDNS 广播 ----
  // 顺序：先 bind 成功，再广播。反过来的话，端口被占时我们会广播一个连不上的
  // 服务，MA 只会反复徒劳反连。
  // ★ 失败必须重试，不能放弃：v0.5.13 及以前 bind 失败直接 return，Sendspin 线程
  //   从此永久死亡（HA 里只留一句"bind 失败"，永不自愈）。实测 2026-11-02 002：
  //   新旧实例交替时端口被占（errno=98），新实例的 Sendspin 就再也没起来。
  ss_discover::AdvertiseCfg ac;
  ac.instance = client_id;  // listener.py：实例名与主机名都取 client_id
  ac.friendly = g_cfg.name;
  ac.port = g_cfg.listen_port;

  int lfd = -1;
  int attempts = 0;
  while (g_run.load()) {
    lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
      set_error("listen socket 创建失败（重试中）");
      xz_log::info("[sendspin] socket 创建失败（errno=%d），3 秒后重试", errno);
    } else {
      int one = 1;
      setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_ANY);
      addr.sin_port = htons(static_cast<uint16_t>(g_cfg.listen_port));
      if (bind(lfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0 &&
          listen(lfd, 2) == 0) {
        break;  // 端口拿到了
      }
      // 端口被占（多半是上一实例还没退干净）或 listen 失败：关掉重来。
      // 日志每 30 秒才打一条，避免长期被占时刷屏。
      if (attempts % 10 == 0) {
        xz_log::info("[sendspin] bind/listen %d 失败（errno=%d），每 3 秒重试",
               g_cfg.listen_port, errno);
      }
      set_error("WS 监听端口被占用（重试中）");
      close(lfd);
      lfd = -1;
    }
    attempts++;
    // 3 秒等待，但按 100ms 切片：stop() 会 join 本线程，不能让它在长睡眠里挂着
    for (int i = 0; i < 30 && g_run.load(); i++) sleep_ms_int(100);
  }
  if (lfd < 0 || !g_run.load()) {
    if (lfd >= 0) close(lfd);
    xz_log::info("[sendspin] 未拿到监听端口，线程退出");
    return;
  }

  if (!ss_discover::advertise_start(ac)) {
    set_error("mDNS 广播启动失败（5353 被占用？）");
    close(lfd);
    return;
  }
  int fl = fcntl(lfd, F_GETFL, 0);
  fcntl(lfd, F_SETFL, fl | O_NONBLOCK);
  set_error("");  // 端口与广播都就绪，清掉重试期间留下的错误文本
  xz_log::info("[sendspin] listen 模式：广播 _sendspin._tcp，监听 %d，等 MA 反连",
         g_cfg.listen_port);

  // ---- accept / 会话循环 ----
  // 串行处理：一次只服务一条 MA 连接（serve 阻塞到连接断开才 accept 下一条）。
  // 期间进来的新连接留在 listen 的 backlog 里排队（listen(lfd, 2)），不是被直接关掉
  // —— MA 侧超时后会自行重试。
  while (g_run.load()) {
    struct pollfd pfd{lfd, POLLIN, 0};
    int rc = poll(&pfd, 1, 300);
    if (rc <= 0) continue;
    if (!(pfd.revents & POLLIN)) continue;

    sockaddr_in peer{};
    socklen_t plen = sizeof(peer);
    int cfd = accept(lfd, reinterpret_cast<sockaddr *>(&peer), &plen);
    if (cfd < 0) continue;
    char ipbuf[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, &peer.sin_addr, ipbuf, sizeof(ipbuf));
    xz_log::info("[sendspin] MA 反连进来: %s:%d", ipbuf, ntohs(peer.sin_port));

    ss_proto::Session sess;
    ss_proto::Config sc;
    sc.path = "/sendspin";
    memcpy(sc.client_priv, priv, 32);
    sc.psk_entries = entries;
    sc.client_name = g_cfg.name.empty() ? "X1 Voice Assistant" : g_cfg.name;
    sc.product_name = "X1";
    sc.manufacturer = "DIY";
    sc.software_version = g_cfg.version;

    if (!sess.connect_accepted(cfd, sc)) {
      std::string e = sess.last_error();
      xz_log::info("[sendspin] 握手失败: %s", e.c_str());
      set_error(e);
      // cfd 的所有权在 connect_accepted 里；失败时 Session::close 会关掉它。
      sleep_ms_int(500);
      continue;
    }

    bool has_player = false;
    for (auto &r : sess.active_roles()) {
      if (r == "player@v1") has_player = true;
    }
    xz_log::info("[sendspin] 已连上 %s（%s 握手），角色 %zu 个%s", sess.server().name.c_str(),
           sess.used_psk_label(), sess.active_roles().size(),
           has_player ? "（含 player@v1）" : "（无播放权）");
    set_server(sess.server().name);
    set_error("");
    g_connected.store(has_player);
    send_client_state(&sess);  // 同 connect 模式：声明 volume/mute + 当前音量

    // MA 改用 Sentinel 握手 = 它把我们的长期 PSK 忘了（删了播放器）。
    // 未配对设备用 Sentinel 是正常的，不算失效。
    if (paired && strcmp(sess.used_psk_label(), "Sentinel") == 0) {
      std::string stale = g_cfg.psk + ".stale";
      if (rename(g_cfg.psk.c_str(), stale.c_str()) == 0) {
        xz_log::info("[sendspin] MA 已遗忘长期 PSK，改名为 %s（保留备查）", stale.c_str());
        paired = false;
        rebuild_entries();  // 长期那条随文件一起失效（不手工删，避免索引错位）
      }
    }

    // MA 要求配对 → 走配对报文交换（与 connect 模式同一套）
    bool want_pair = false;
    for (auto &a : sess.activities()) {
      if (a == "pairing") want_pair = true;
    }
    if (want_pair) {
      if (do_pairing(&sess)) {
        xz_log::info("[sendspin] 配对完成，继续使用当前连接（不断开）");
        // ★ 配对成功后必须留在连接里，不能 close。
        //   MA 服务端在收到 client/pair-finalize 之后还要跑 _resume_service()
        //   （发 server/activate 回到播放、让新记录生效）。我们提前断开会让它
        //   认为本次配对未完成 → 下次重连仍用配对 PSK → 无限配对循环
        //   （2026-11-01 008 真机实测：连续三轮"配对成功"但 MA 始终用配对 PSK）。
        //   若 MA 随后要求重握手换到长期 PSK，serve() 会断开，MA 用长期 PSK
        //   重新反连 —— 那也是我们要的结果。
        paired = read_file32(g_cfg.psk, lt_psk);
        rebuild_entries();
        g_connected.store(true);  // 配对已被 MA 接受，后续 stream/start 正常
        // 不 continue：落到下面的 serve()，在同一条连接里继续收流
      } else {
        xz_log::info("[sendspin] 配对失败");
        sess.close();
        g_connected.store(false);
        sleep_ms_int(5000);
        continue;
      }
    } else if (!has_player) {
      xz_log::info("[sendspin] 已连上但无播放权（未配对）。保持连接，等操作员在 MA 里提交配对码");
    }
    serve(&sess);

    g_connected.store(false);
    g_playing.store(false);
    audio_bus::clear(audio_bus::Src::Sendspin);
    sess.close();
    if (!g_run.load()) break;
    xz_log::info("[sendspin] 连接断开，等 MA 重连");
    sleep_ms_int(1000);
  }

  close(lfd);
  ss_discover::advertise_stop();
  xz_log::info("[sendspin] 线程退出");
}

// 模式分发器
void run() {
  if (g_cfg.listen) {
    run_listen();
  } else {
    run_connect();
  }
}

// run_connect/run_listen在身份文件不可读、URL非法等致命错误会提前返回。
// 监督线程保留g_run表示服务仍在运行，复位连接/播放态并定期重建，而不是留下
// “running=true但线程早已退出”的僵尸状态；stop清g_run后不再重启。
void supervised_run() {
  while (g_run.load()) {
    run();
    if (!g_run.load()) break;
    g_connected.store(false);
    g_playing.store(false);
    audio_bus::clear(audio_bus::Src::Sendspin);
    {
      std::lock_guard<std::mutex> lk(g_mu);
      if (g_last_error.empty()) g_last_error = "Sendspin工作线程提前退出，准备重启";
    }
    xz_log::warn("[sendspin] 工作线程提前退出，2秒后由监督线程重启");
    for (int i = 0; i < 20 && g_run.load(); ++i) sleep_ms_int(100);
  }
  g_connected.store(false);
  g_playing.store(false);
  audio_bus::clear(audio_bus::Src::Sendspin);
}

// 处理一条音频帧（明文首字节已确认是 4）
// 帧头 13 字节：[0]=type(4) [1..8]=timestamp_us(BE) [9..12]=send_ahead_us(BE)
//
// 第 2 步（观测模式）：解析帧头，用时钟 offset 把 server 时间戳换算成本地目标时刻，
// 与"现在"比较得出提前量。先只打日志验证计算正确（提前量应稳定在 send_ahead 附近），
// 确认无误后再改成真正的排期播放（第 3 步）。
void handle_audio(const std::vector<uint8_t> &plain, long long *stream_frames,
                  std::vector<int32_t> *buf) {
  if (plain.size() < 14) return;  // 13 字节头 + 至少 1 个样本
  const uint8_t *pcm = plain.data() + 13;
  size_t samples = (plain.size() - 13) / 2;
  size_t frames = samples / 2;
  if (!frames) return;

  // ★ 静音不在这里丢帧：xiaozhi 的静音（xz_volume / WebUI / MCP）由 xz_sendspin
  //   把 Sendspin 路增益拉到 0，帧照常进总线、照常按实时消费（"静默消费"）。
  //   丢帧会让 MA 侧 TCP 积压，解除静音瞬间积压突涌 → 抖动（x1va 2026-11-01 实测）。
  //   （x1va 原版这里的 audio_out::output_muted() 是 HA 的"播放禁用"开关；xiaozhi
  //    没有这一层，对应的 audio_out::set_muted 已由 xz_volume 静音接管。）

  // ---- 按服务器时间戳排期（对齐 sendspin-cpp 的 sync_task）----
  // 唯一基准是 playtime（"已送进总线的最后一帧什么时候播完"），逐帧修正：
  //   error = (帧时间戳 - 时钟偏移) - playtime
  //     > +5ms → 未来还有空档，补等长静音（静音也是数据，会占队列、按实时被消费）
  //     < -5ms → 这帧已经太晚，整块丢弃（官方 decode_chunk 里的 SKIPPED）
  //     |error| ≤ 5ms → 直接播（官方还有插/丢 1 帧的软校正，5ms 以内听不出来，先不做）
  // ★ 官方阈值：HARD_SYNC 5ms / 软校正 100µs / 初始静音 25ms + 启动余量 50ms。
  bool sched = g_cfg.sync && g_clock_best_rtt > 0;
  long long chunk_us =
      static_cast<long long>(frames) * 1000000LL / static_cast<long long>(g_cfg.sample_rate);
  long long now_us = mono_us();

  // 缓冲达到上限就小步等待（5ms 一轮）。绝不长时间 sleep ——
  // 那会把同一循环里的 server/time 应答一起堵住（实测 RTT 被拖到 3.7 秒，offset 全废）。
  // 上限：同步模式 7s（ring 8s 减余量，正常永远碰不到）；
  //       关闭同步时 300ms，维持原来的低延迟行为。
  const long long qcap = sched ? kQueueCapUs : 300000;
  auto wait_room = [qcap](long long need_us) {
    if (need_us > qcap) need_us = qcap;  // 单次不可能超过容量，否则会死等
    while (g_run.load()) {
      long long queued_us =
          static_cast<long long>(audio_bus::queued_ms(audio_bus::Src::Sendspin)) * 1000;
      if (queued_us + need_us <= qcap) break;
      sleep_ms_int(5);
    }
  };

  if (sched) {
    static long long last_drift_log_ms = 0;
    uint64_t ts = 0;
    for (int i = 1; i <= 8; i++) ts = (ts << 8) | plain[i];
    // 帧头 9..12 = send_ahead_us（MA 告诉客户端"这块应该在多少毫秒后播"）。
    // 目前只记录不参与换算：先对照现场日志确认它的真实量级（预期 ≈440ms），
    // 再决定是否用它修正 skip 之后的 playtime（docs/27 §9）。
    uint32_t send_ahead_us = 0;
    for (int i = 9; i <= 12; i++) send_ahead_us = (send_ahead_us << 8) | plain[i];
    long long target_local = static_cast<long long>(ts) - g_clock_offset_us;

    // 新流：playtime 从"现在"起，先推 75ms 初始静音（官方 25ms 预置 + 50ms 启动余量）。
    // 之后第一块的 error 自然等于"服务器给的提前量"，补静音补到对齐。
    if (g_sched_stream != static_cast<unsigned>(g_streams.load())) {
      g_sched_stream = static_cast<unsigned>(g_streams.load());
      // playtime 必须从"队列里实际还剩多少"起算 —— 它表示已推入音频的播完时刻。
      // 假装队列为空（只用 now）会把残留音频当成"未来的空档"，然后一路补静音，
      // 把延迟越垫越大（实测垫到 1.9 秒，启动/暂停都慢 2 秒）。
      long long queued_us =
          static_cast<long long>(audio_bus::queued_ms(audio_bus::Src::Sendspin)) * 1000;
      g_playtime_us = now_us + queued_us;
      wait_room(75000);
      push_silence_us(75000);
      g_playtime_us += 75000;
      xz_log::info("[sendspin] 排期: 新流初始化（残留=%lldms + 初始静音 75ms）", queued_us / 1000);
    }

    // 欠载恢复：playtime 落在过去超过 5ms = 中间断过（官方 starved_playtime_floor）
    if (g_playtime_us < now_us - 5000) g_playtime_us = now_us;

    long long error = target_local - g_playtime_us;
    if (error < -5000) {
      g_skipped_chunks++;
      g_skip_streak++;
      // 连续丢太多 = 我们的时间基准可能已经错了（比如 offset 被污染）。
      // 宁可重建立 playtime 也不要一直静音（那样用户会以为设备坏了）。
      if (g_skip_streak > 20) {
        // 当前基准持续把目标算到过去：按实测error修正server-local偏移，
        // 再清空测量状态让下一次server/time重新建立基准（期间短暂改为直通）。
        // 旧实现只重置playtime，错误offset没变，下一块继续迟到→无限丢块。
        g_clock_offset_us -= error;
        g_playtime_us = now_us;
        g_clock_best_rtt = 0;
        g_clock_prev_sample = 0;
        g_clock_last_baseline_us = 0;
        g_clock_samples = 0;
        g_skip_streak = 0;
        error = 0;  // 当前块已按now重锚，不再丢弃，继续走正常增益/入队路径
        xz_log::info("[sendspin] 排期: 连续丢块，重锚offset=%+lldus 并重新测时", g_clock_offset_us);
      } else if (g_skipped_chunks % 20 == 1) {
        xz_log::info("[sendspin] 丢块: 晚了 %lldms（累计 %lld 块）", -error / 1000,
                     g_skipped_chunks.load(std::memory_order_relaxed));
        return;  // 整块丢弃，不推进 playtime（它本来就没播出去）
      } else {
        return;
      }
    }
    g_skip_streak = 0;
    if (error > 5000) {
      // 单次补的静音不超过缓冲上限，剩下的下一块继续补（避免溢出丢数据）
      long long add = error > kQueueCapUs ? kQueueCapUs : error;
      wait_room(add);
      push_silence_us(add);
      g_playtime_us += add;
    }

    long long now_ms = now_us / 1000;
    if (now_ms - last_drift_log_ms >= 5000) {  // 每 5 秒记一次
      last_drift_log_ms = now_ms;
      xz_log::info("[sendspin] 同步: error=%+lldms playtime提前=%lldms 静音=%lld帧 丢块=%lld "
             "ahead=%ums",
             error / 1000, (g_playtime_us - now_us) / 1000, g_silence_frames,
             g_skipped_chunks.load(std::memory_order_relaxed),
             send_ahead_us / 1000);
    }
  }

  // ---- 进总线前的增益（默认 -6 dB，留 headroom）----
  buf->resize(samples);
  const int16_t *s16 = reinterpret_cast<const int16_t *>(pcm);
  float g = powf(10.0f, g_cfg.gain_db / 20.0f);
  if (!std::isfinite(g)) g = 1.0f;  // 非有限增益不能进入浮点→整数转换
  if (fabsf(g - 1.0f) < 1e-6f) {
    for (size_t i = 0; i < samples; i++) (*buf)[i] = static_cast<int32_t>(s16[i]) << 16;
  } else {
    for (size_t i = 0; i < samples; i++) {
      int32_t v = static_cast<int32_t>(lroundf(s16[i] * g));
      if (v > 32767) v = 32767;
      if (v < -32768) v = -32768;
      (*buf)[i] = v << 16;
    }
  }

  // ---- 断流检测：本流已经推进过、但队列空了 = 中间有可听的空隙 ----
  size_t q_before = audio_bus::queued_ms(audio_bus::Src::Sendspin);
  if (*stream_frames > 0 && q_before == 0) {
    g_gaps.fetch_add(1);
    xz_log::info("[sendspin] 缓冲见底（断流），累计 %d 次", g_gaps.load());
  }

  // 先确保队列装得下这一块（Ring 满了会静默丢最旧数据 → 声音断+对时不符）
  wait_room(chunk_us);
  audio_bus::push(audio_bus::Src::Sendspin, buf->data(), frames);
  g_frames.fetch_add(static_cast<long long>(frames));
  *stream_frames += static_cast<long long>(frames);
  g_pushes.fetch_add(1);

  // 这一块已经交给声卡，playtime 往后推它的时长（官方 track_sent_audio 同义）
  if (sched) g_playtime_us += chunk_us;
}

void serve(ss_proto::Session *sess) {
  std::vector<uint8_t> plain;
  std::vector<int32_t> buf;
  long long stream_frames = 0;  // 本 stream 已推入的帧数（用于断流判定）

  // ---- 时钟同步（第 1 步：只测量，不改播放逻辑）----
  // 目的：算出 server 时钟与本机单调时钟的偏移，为多房间同步打地基。
  // 协议（aiosendspin models/core.py）：
  //   client/time{client_transmitted:T1} →
  //   server/time{client_transmitted:T1, server_received:T2, server_transmitted:T3}
  //   offset = ((T2-T1)+(T3-T4))/2   （T4 = 收到的本地时刻；offset = server - local）
  // 每 10 秒一次；RTT 越小越可信，日志里两个都打出来便于判断质量。
  ts_last_send_us = 0;  // 每条新连接立刻打一次
  // 时钟/排期状态属于当前MA连接：旧连接的offset和best RTT不能遗传给新服务器。
  // 新连接先直通，取得首个可信server/time后再恢复同步。
  g_clock_offset_us = 0;
  g_clock_delay_us = 0;
  g_clock_samples = 0;
  g_clock_best_rtt = 0;
  g_clock_prev_sample = 0;
  g_clock_last_baseline_us = 0;
  g_playtime_us = 0;
  g_sched_stream = ~0u;
  g_skip_streak = 0;
  // 发出 client/time 后进入"短超时等应答"模式：否则 recv 的 1000ms 超时会让
  // T4 整整晚一个周期（实测 RTT 恒定 1.27s，offset 偏 500ms → 样本全废）。
  bool wait_time_resp = false;
  long long wait_deadline_us = 0;
  // 空闲时 MA/无线侧的下行延迟可达 1.3s（RTT 样本全被过滤），但播放中只要几 ms。
  // 所以在 stream/start 后密集测 5 次（300ms 间隔），用播放期间的样本校准。
  int dense_left = 0;
  long long next_send_us = 0;
  while (g_run.load()) {
    {
      long long now_us = mono_us();
      if (now_us >= next_send_us) {
        wait_time_resp = true;
        wait_deadline_us = now_us + 100000;  // 最多等 100ms
        if (dense_left > 0) {
          dense_left--;
          next_send_us = now_us + 300000;  // 密集期：300ms
        } else if (g_playing.load() && g_clock_best_rtt == 0) {
          // 正在播放却还没有可信基准：说明之前的样本都被积压污染了。
          // 播放中链路最活跃、RTT 最小，300ms 一轮快速重测，拿到好样本为止
          // （002 实测：拿不到基准就一直按"收到就播"，多房间必然不同步）。
          next_send_us = now_us + 300000;
        } else {
          next_send_us = now_us + 10000000;  // 常规：10 秒
        }
        char buf2[128];
        snprintf(buf2, sizeof(buf2),
                 "{\"type\":\"client/time\",\"payload\":{\"client_transmitted\":%lld}}", now_us);
        sess->send_json(buf2);
      }
    }
    if (!sess->recv_raw(&plain, wait_time_resp ? 5 : 1000)) {
      if (sess->idle()) {  // 只是没数据，连接还在
        if (wait_time_resp && mono_us() > wait_deadline_us) wait_time_resp = false;
        continue;
      }
      set_error(sess->last_error());
      xz_log::info("[sendspin] 收流出错: %s", sess->last_error());
      return;
    }
    if (plain.empty()) continue;

    uint8_t type = plain[0];
    if (type == 0) {  // JSON 消息
      std::string json(reinterpret_cast<char *>(plain.data() + 1), plain.size() - 1);
      ss_json::ValuePtr doc;
      if (!ss_json::parse(json, &doc)) continue;
      auto t = doc->get("type");
      std::string tname = (t && t->is_string()) ? t->str : "?";
      if (tname == "stream/start") {
        auto payload = doc->get("payload");
        auto player = payload ? payload->get("player") : nullptr;
        auto codec = player ? player->get("codec") : nullptr;
        auto sr = player ? player->get("sample_rate") : nullptr;
        auto ch = player ? player->get("channels") : nullptr;
        auto bd = player ? player->get("bit_depth") : nullptr;
        std::string codec_name = (codec && codec->is_string()) ? codec->str : "";
        for (char &c : codec_name)
          c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        // 本地解码路径只消费16bit/2ch/配置采样率的S16 PCM；握手已如此声明。
        // 未校验前会把FLAC/Opus或升/降采样PCM当S16噪声播放，且无效start仍置playing。
        const bool fmt_ok = codec_name == "pcm" && sr && sr->type == ss_json::Value::kNumber &&
                            std::isfinite(sr->num) && sr->num == g_cfg.sample_rate &&
                            ch && ch->type == ss_json::Value::kNumber && ch->num == 2 &&
                            bd && bd->type == ss_json::Value::kNumber && bd->num == 16;
        if (!fmt_ok) {
          char ebuf[256];
          std::snprintf(ebuf, sizeof(ebuf),
                        "不支持的音频格式: codec=%s rate=%.0f channels=%.0f bit_depth=%.0f（仅支持pcm/%dHz/2ch/16bit）",
                        codec && codec->is_string() ? codec->str.c_str() : "(缺失)",
                        sr && sr->type == ss_json::Value::kNumber ? sr->num : 0,
                        ch && ch->type == ss_json::Value::kNumber ? ch->num : 0,
                        bd && bd->type == ss_json::Value::kNumber ? bd->num : 0,
                        g_cfg.sample_rate);
          set_error(ebuf);
          xz_log::error("[sendspin] %s，断开等待重新协商", ebuf);
          audio_bus::clear(audio_bus::Src::Sendspin);
          g_playing.store(false);
          stream_frames = 0;
          g_playtime_us = 0;
          return;
        }
        stream_frames = 0;
        // ★ 新 stream 清掉上一首残留的缓冲：否则 ring 里压着上一首的音频，
        //   而 playtime 是按"队列剩多少"初始化的，残留会让新歌一上来就落后。
        audio_bus::clear(audio_bus::Src::Sendspin);
        g_playtime_us = 0;  // 强制在下一帧重新初始化 playtime
        g_playing.store(true);
        g_streams.fetch_add(1);
        dense_left = 5;      // 开播瞬间 WiFi/MA 活跃，RTT 最小 → 密集采样校准时钟
        next_send_us = 0;
        xz_log::info("[sendspin] 开播: codec=%s %0.f Hz %0.f ch %0.f bit", codec->str.c_str(),
                     sr->num, ch->num, bd->num);
      } else if (tname == "noise/handshake") {
        // MA 在**已加密的连接内**要求重新握手（换 PSK）。
        // 这发生在操作员提交配对码之后 —— 我们还没实现，先明确记录便于验证。
        xz_log::info("[sendspin] ★ 收到重握手请求（noise/handshake）—— 尚未实现，连接会失败");
        set_error("收到重握手请求，未实现");
        return;
      } else if (tname == "stream/end") {
        xz_log::info("[sendspin] 停播（本段 %lld 帧 / %.1f 秒）", stream_frames,
               stream_frames / 44100.0);
        stream_frames = 0;
        g_playing.store(false);
        audio_bus::clear(audio_bus::Src::Sendspin);
        g_playtime_us = 0;  // 下一段重新建立 playtime（官方 stream/end 也重置）
      } else if (tname == "stream/clear") {
        // 服务器要求清空缓冲（切歌/跳转时用），**不结束流**：之后继续收新流播放。
        // roles 省略 = 全部清；我们只有 player，命中 "player" 就清 Sendspin 那一路。
        auto payload = doc->get("payload");
        bool clear_player = true;
        if (payload) {
          auto roles = payload->get("roles");
          if (roles && roles->is_array()) {
            clear_player = false;
            for (auto &r : roles->arr) {
              if (r && r->is_string() && r->str == "player") clear_player = true;
            }
          }
        }
        if (clear_player) {
          audio_bus::clear(audio_bus::Src::Sendspin);
          stream_frames = 0;  // 避免恢复后把“队列空”误判成断流
          // 缓冲被清空 = 播放位置归零。playtime 置 0，下一块会按"欠载恢复"从当下重建，
          // 再按 error 补静音重新对齐（官方 apply_stream_clear 保留 playtime 但强制 hard sync，
          // 我们直接归零更简单，效果相同：跳转后重新对齐一次）。
          g_playtime_us = 0;
          xz_log::info("[sendspin] stream/clear：已清空播放缓冲（流继续）");
        }
      } else if (tname == "server/time") {
        // 时钟同步应答。offset = server - local（第 3 步做排期播放时用它换算目标时刻）。
        wait_time_resp = false;  // 收到应答，退出短超时等待
        auto payload = doc->get("payload");
        if (payload) {
          auto ct = payload->get("client_transmitted");
          auto sr = payload->get("server_received");
          auto st = payload->get("server_transmitted");
          if (ct && sr && st && ct->type == ss_json::Value::kNumber &&
              sr->type == ss_json::Value::kNumber && st->type == ss_json::Value::kNumber) {
            long long T1 = static_cast<long long>(ct->num);
            long long T2 = static_cast<long long>(sr->num);
            long long T3 = static_cast<long long>(st->num);
            long long T4 = mono_us();
            long long rtt = T4 - T1;
            long long offset = ((T2 - T1) + (T3 - T4)) / 2;
            long long delay = ((T4 - T1) - (T3 - T2)) / 2;
            g_clock_delay_us = delay;
            const char *how = "";
            bool used = true;
            // ---- 样本质量门槛（2026-11-08，现场日志分析后加）----
            // 证据：一次断流重连把 RTT 从 3ms 推到 0.4~6.8 秒，14 个坏样本经"差分"
            // 累加，offset 被拖低 936ms；而 bestRTT 已收敛到 2987us，之后 4~15ms 的
            // 好样本都进不了"新基准"（必须 < bestRTT），错误永远修不回来
            // → 目标时刻整体偏晚 0.94 秒 → 一直补静音 → 该设备比同组慢近 1 秒。
            // 规则：
            //   1) 只有 RTT 与 bestRTT 同量级的样本才可信（bestRTT*2 + 20ms）；
            //   2) 每 30 秒允许一次绝对重基准，专治"bestRTT 太小、差分永远修不回来"；
            //   3) 差分跳变阈值 500ms → 50ms（晶振 300ppm 时 10 秒才漂 3ms）。
            const long long kBaselineIntervalUs = 30LL * 1000000LL;
            const long long rtt_limit =
                g_clock_best_rtt > 0 ? g_clock_best_rtt * 2 + 20000 : 100000;
            const bool rtt_ok = (rtt <= rtt_limit);
            const bool baseline_due =
                (g_clock_last_baseline_us == 0) ||
                (mono_us() - g_clock_last_baseline_us > kBaselineIntervalUs);
            if (g_clock_best_rtt == 0) {
              // 还没有基准。★ 首个样本必须是"好样本"（RTT 小）才能当基准 ——
              //   实测空闲/刚连接时 RTT 可达 1.3s，用它当基准会让 offset 偏几百 ms
              //   （007 首帧算出 ahead=-274ms 就是这么来的）。宁可不排期也不要错基准。
              if (rtt < 100000) {
                g_clock_best_rtt = rtt;
                g_clock_offset_us = offset;
                g_clock_last_baseline_us = mono_us();
                how = "基准";
              } else {
                used = false;
                how = "等可信基准";
              }
            } else if (rtt < g_clock_best_rtt) {
              // 更好的样本：用绝对样本刷新基准
              g_clock_best_rtt = rtt;
              g_clock_offset_us = offset;
              g_clock_last_baseline_us = mono_us();
              how = "新基准";
            } else if (rtt_ok && baseline_due) {
              // 周期绝对重基准：把差分积累的漂移一次性拉回真值。
              // 正常网络下真值只差几 ms，最多引起一次 <5ms 的补静音/丢块。
              g_clock_offset_us = offset;
              g_clock_last_baseline_us = mono_us();
              how = "周期基准";
            } else if (rtt_ok) {
              // 一般样本：只取差分（固定延迟相互抵消），跟随漂移
              long long delta = offset - g_clock_prev_sample;
              if (delta > -50000 && delta < 50000) {
                g_clock_offset_us += delta;
                how = "差分";
              } else {
                used = false;
                how = "跳变丢弃";
              }
            } else {
              // RTT 与 bestRTT 不同量级：这份样本的"延迟变化"会被差分当成漂移，
              // 绝不能采纳。宁可 offset 冻结（晶振漂移 ~18ms/分钟），也不要攒出秒级错误。
              used = false;
              how = "RTT 太差丢弃";
            }
            // ★ 只用"质量合格"的样本更新差分参考点：否则一个坏样本会把下一个好样本
            //   的 delta 撑大（被误判成跳变），白白丢掉一次校正机会。
            if (rtt_ok) g_clock_prev_sample = offset;
            if (!used) {
              // 低频记录被丢弃的样本，现场排查用（最多 30 秒一条）
              static long long last_reject_us = 0;
              long long now_us_l = mono_us();
              if (now_us_l - last_reject_us > kBaselineIntervalUs) {
                last_reject_us = now_us_l;
                xz_log::info("[sendspin] 时钟同步: 丢弃样本（%s）RTT=%lldus 门槛=%lldus", how,
                       rtt, rtt_limit);
              }
            }
            if (used) {
              g_clock_samples++;
              // 同时打印服务端处理耗时 (T3-T2) 与网络往返 (RTT - 服务端)：
              // 两者能区分"MA 回得慢"和"我们读得晚"，是调 offset 的关键证据。
              xz_log::info("[sendspin] 时钟同步 #%d(%s): offset=%+lldus RTT=%lldus 服务端=%lldus "
                     "网络=%lldus bestRTT=%lldus",
                     g_clock_samples, how, g_clock_offset_us, rtt, T3 - T2, rtt - (T3 - T2),
                     g_clock_best_rtt.load(std::memory_order_relaxed));
            }
          }
        }
      } else if (tname == "server/activate") {
        // MA 在连接内重发 activate 授予/收回播放权（握手时那一条已在 ss_proto 里消费）。
        // 原来直接忽略：MA "信任未配对设备"放行后 connected 永远显示 false（x1va 遗留）。
        // 这里只同步 g_connected（状态显示用），不影响收流/排期。
        auto payload = doc->get("payload");
        if (payload) {
          auto roles = payload->get("active_roles");
          if (roles && roles->is_array()) {
            bool has_player = false;
            for (auto &r : roles->arr) {
              if (r && r->is_string() && r->str == "player@v1") has_player = true;
            }
            if (g_connected.exchange(has_player) != has_player) {
              xz_log::info("[sendspin] server/activate：%s",
                           has_player ? "已获得 player@v1（可播放）"
                                      : "未获得播放权（等 MA 放行/配对）");
            }
          }
        }
      } else if (tname == "server/command") {
        // player 命令：volume / mute / set_output_delay（MediaCommand 属于 media 角色，
        // 我们没声明，所以 MA 的播放/暂停是通过停止推流实现的）。
        auto payload = doc->get("payload");
        auto player = payload ? payload->get("player") : nullptr;
        if (player) {
          auto c = player->get("command");
          std::string cmd = (c && c->is_string()) ? c->str : "";
          if (cmd == "volume") {
            auto v = player->get("volume");
            if (v && v->type == ss_json::Value::kNumber) {
              int nv = static_cast<int>(v->num + 0.5);
              if (nv < 0) nv = 0;
              if (nv > 100) nv = 100;
              g_volume.store(nv);
              apply_volume(50);  // 50ms 渐变，拖动滑块不咔哒
              xz_log::info("[sendspin] MA 音量 → %d%%（仅影响音乐，不动全局音量）", nv);
              send_client_state(sess);  // 回执当前状态，MA 界面同步
            }
          } else if (cmd == "mute") {
            auto m = player->get("mute");
            bool nm = m && m->type == ss_json::Value::kBool && m->b;
            g_soft_muted.store(nm);
            apply_volume(50);
            xz_log::info("[sendspin] MA 静音 → %s（与设备静音键独立）", nm ? "开" : "关");
            send_client_state(sess);
          } else if (cmd == "set_output_delay") {
            // 输出延迟属于时间对齐能力，我们没做（见 docs/20 §10.5），明确忽略
            xz_log::info("[sendspin] 忽略 set_output_delay（未做时间对齐）");
          } else {
            xz_log::info("[sendspin] 未处理的 player 命令: %s", cmd.c_str());
          }
        }
      }
      // 其它 JSON（group/update、server/activate…）与播放无关，忽略。
      // 但把**没见过的类型**打一次，否则出问题时完全瞎（重握手就是靠这个发现的）。
      static std::vector<std::string> seen;
      bool known = (tname == "group/update" || tname == "server/activate" ||
                    tname == "stream/start" || tname == "stream/end" ||
                    tname == "stream/clear" || tname == "server/command" ||
                    tname == "server/time");
      if (!known) {
        bool dup = false;
        for (auto &v : seen) {
          if (v == tname) dup = true;
        }
        if (!dup && seen.size() < 30) {
          seen.push_back(tname);
          xz_log::info("[sendspin] 未知 JSON 类型: %s", tname.c_str());
        }
      }
      continue;
    }
    if (type == 4) {  // player 通道音频：只有通过校验的stream/start后才消费
      if (!g_playing.load()) continue;
      handle_audio(plain, &stream_frames, &buf);
      continue;
    }
    // type 1 = 分片，5~7 = 其它角色数据：本阶段不处理
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------
bool start(const Config &cfg) {
  if (g_run.load()) return true;  // 已在跑
  if (cfg.identity.empty()) return false;
  if (!cfg.listen && cfg.url.empty()) return false;  // connect 模式必须给 url
  g_cfg = cfg;
  g_run.store(true);
  g_thread = std::thread(supervised_run);
  return true;
}

void stop() {
  if (!g_run.exchange(false)) return;
  if (g_thread.joinable()) g_thread.join();
  audio_bus::clear(audio_bus::Src::Sendspin);
}

bool running() { return g_run.load(); }

bool playing() { return g_playing.load(); }

void reapply_base_gain() { apply_volume(0); }

void set_mic_muted(bool m) {
  // 静音 5ms 快速降到 0（够快，避免"按了还响一下"；5ms 也够平滑，不会爆音）；
  // 解除 300ms 淡入（听感自然，且给队列留出稳定时间）。
  audio_bus::set_gain(audio_bus::Src::Sendspin, m ? 0.0f : 1.0f, m ? 5 : 300);
  xz_log::info("[sendspin] %s（增益 %s）", m ? "本地静音" : "解除静音",
         m ? "→0 (5ms)" : "→1 (300ms 淡入)");
}

Stats stats() {
  Stats s;
  s.connected = g_connected.load();
  s.playing = g_playing.load();
  s.frames = g_frames.load();
  s.streams = g_streams.load();
  s.gaps = g_gaps.load();
  s.pushes = g_pushes.load();
  s.buffer_ms = static_cast<int>(audio_bus::queued_ms(audio_bus::Src::Sendspin));
  s.skips = g_skipped_chunks.load();
  s.clock_rtt_ms = static_cast<int>(g_clock_best_rtt.load() / 1000);
  std::lock_guard<std::mutex> lk(g_mu);
  s.last_error = g_last_error;
  s.server_name = g_server_name;
  return s;
}

}  // namespace ss_player
