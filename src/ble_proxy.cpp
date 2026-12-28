// ble_proxy.cpp —— 叮咚基础蓝牙代理：只被动扫描并转发原始广播给 HA
//
// 移植自只读 X1 x1-voice-assistant 的 ble_proxy.cpp；叮咚 2019 固件由
// bt_stack_rpc.cpp 通过原厂 btservice RPC 提供广播回调。本文件只做：
// 订阅/开关、环形缓冲、批量上报。不包含 GATT 连接/读写/通知能力。
//
// 设计要点（保持不变）：
//  1. MTK 回调线程只做 memcpy 进无锁环形缓冲，编码/发送都在 x1va 主循环。
//  2. A1 阶段支持 fake_source：不碰 MTK，用内置真实格式广播联调协议层。
#include "ble_proxy.h"

#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>

#include "bt_stack.h"

namespace ble_proxy {
namespace {

constexpr int kRingSize = 1024;  // 2 的幂
constexpr size_t kAdvBytes = 62;  // BluetoothLERawAdvertisement.data 固定 62

Config g_cfg;
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_subscribed{false};
std::atomic<uint32_t> g_state{api::BLE_SCANNER_IDLE};
std::atomic<uint64_t> g_dropped{0};
// 诊断计数：收到多少条广播（回调线程）、交给 HA 多少条（主循环），每 30s 打一行
std::atomic<unsigned long> g_adv_in{0};
std::atomic<unsigned long> g_adv_out{0};
unsigned long g_cnt_in = 0, g_cnt_out = 0;  // 只给 tick 的日志用（主线程）
std::atomic<bool> g_agent_ready{false};
std::string g_mac;

// ---- 有界环形缓冲 ----
// MTK回调线程与fake_source主线程都可能生产；满时丢新样本，绝不推进消费者的tail。
api::BleRawAdv g_ring[kRingSize];
std::mutex g_ring_mu;
uint32_t g_head = 0;
uint32_t g_tail = 0;

// ---- 开机竞态重试（2026-11-08）----
// 只有 register_app 失败才重试：那是栈已在、GAP 层还没就绪的开机竞态。
// dlopen / base_init 失败重试也没用，只会白卡主循环。
std::atomic<int> g_retry_left{0};
std::atomic<long long> g_retry_next_ms{0};
constexpr int kRetryMax = 6;
constexpr int kRetryIntervalMs = 5000;

long long now_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

// A1 假数据：真实格式的广播（取自 007 实测抓包），便于 HA 侧验证解析
struct FakeAdv { const char *mac; int rssi; const char *hex; };
const FakeAdv kFakes[] = {
    {"24:27:30:23:9B:59", -67,
     "02010606096D6964656112FFA80601323230343030353541433031393806096D69646561050390FF80FF"},
    {"AC:B7:22:B6:89:27", -60,
     "0201060A09552D47574838393236101601FF552B0515000511011A0510A305111602FF05413931616B81"},
    {"7C:CA:8D:2B:D7:B2", -72,
     "02010217FF8F032D1134347675103041A2011526290D46570103020303AAFD1E16AAFD830CF3E9AB98E5"},
};

bool parse_mac(const char *s, uint8_t out[6]) {
  unsigned v[6];
  if (!s || sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
    return false;
  for (int i = 0; i < 6; i++) out[i] = static_cast<uint8_t>(v[i]);
  return true;
}

size_t hex2bin(const char *hex, uint8_t *out, size_t cap) {
  size_t n = 0;
  int hi = -1;
  for (const char *p = hex; *p && n < cap; p++) {
    int c = -1;
    if (*p >= '0' && *p <= '9') c = *p - '0';
    else if (*p >= 'A' && *p <= 'F') c = *p - 'A' + 10;
    else if (*p >= 'a' && *p <= 'f') c = *p - 'a' + 10;
    if (c < 0) continue;  // 跳过空格/冒号
    if (hi < 0) { hi = c; }
    else { out[n++] = static_cast<uint8_t>((hi << 4) | c); hi = -1; }
  }
  return n;
}

int start_scan_impl() {
  if (g_cfg.fake_source) return 0;  // 假数据模式无需真扫描
  // 先设占空比再开扫（必须在 scan 之前，部分栈实现只在启动时读一次）
  if (g_cfg.scan_interval_ms > 0 && g_cfg.scan_window_ms > 0) {
    bt_stack::scan_set_params(g_cfg.scan_interval_ms, g_cfg.scan_window_ms);
  }
  return bt_stack::scan_start();
}

int stop_scan_impl() {
  if (g_cfg.fake_source) return 0;
  return bt_stack::scan_stop();
}

}  // namespace

void set_config(const Config &c) {
  g_cfg = c;
  // 广播回调在这里挂一次：bt_stack 的回调表在 ensure_ready 时才交给驱动，
  // 而 set_config 一定早于任何订阅（main 启动阶段调用）。
  bt_stack::set_adv_sink(&on_adv);
}

const Config &config() { return g_cfg; }

void set_enabled(bool on) {
  bool was = g_enabled.exchange(on);
  if (was == on) return;
  if (!on) {
    if (g_agent_ready.load()) stop_scan_impl();
    g_retry_left.store(0);
    clear_pending();
    g_state.store(api::BLE_SCANNER_STOPPED);
    printf("[ble] 代理关闭（停扫描，不断电）\n");
  } else {
    printf("[ble] 代理打开\n");
    // HA 通常一直连着，只是开关被关过 —— 此时订阅标记还是 true，不会再来一次订阅，
    // 所以必须在这里自己把扫描拉起来。否则开关"打开"只初始化了栈，扫描永远不启动
    // （2026-11-14 真机实测：日志只有"代理打开"和"saved"，没有 scan ret）。
    if (g_agent_ready.load() && g_subscribed.load()) {
      int r = start_scan_impl();
      printf("[ble] 开关打开 → 恢复扫描 ret=%d\n", r);
      g_state.store(r == 0 ? api::BLE_SCANNER_RUNNING : api::BLE_SCANNER_FAILED);
    }
  }
  fflush(stdout);
}
bool enabled() { return g_enabled.load(); }

void set_subscribed(bool on) {
  bool was = g_subscribed.exchange(on);
  if (was == on) return;
  if (on) {
    // ★ 开关关着就别开扫：HA 每次重连/重启/重载集成都会重发订阅，
    //   若不拦住，等于把"关"这个动作在当前连接之外全部作废（2026-11-14 定位）。
    if (!g_enabled.load()) {
      g_state.store(api::BLE_SCANNER_STOPPED);
      printf("[ble] 订阅到达但代理开关为关 → 不开扫\n");
      fflush(stdout);
      return;
    }
    if (!g_agent_ready.load() && !start_agent()) {
      g_state.store(api::BLE_SCANNER_FAILED);
      if (bt_stack::fail_stage() == bt_stack::kFailRegisterApp) {
        g_retry_left.store(kRetryMax);
        g_retry_next_ms.store(now_ms() + kRetryIntervalMs);
        printf("[ble] agent 未就绪（register_app 失败），%d 秒后重试，最多 %d 次\n",
               kRetryIntervalMs / 1000, kRetryMax);
      } else {
        printf("[ble] 订阅到达但栈未就绪（%s）\n", bt_stack::fail_reason());
      }
      fflush(stdout);
      return;
    }
    int r = start_scan_impl();
    printf("[ble] HA 订阅 → scan ret=%d\n", r);
    g_state.store(r == 0 ? api::BLE_SCANNER_RUNNING : api::BLE_SCANNER_FAILED);
  } else {
    stop_scan_impl();
    g_retry_left.store(0);
    clear_pending();
    g_state.store(api::BLE_SCANNER_STOPPED);
    printf("[ble] HA 取消订阅 → stop_scan\n");
  }
  fflush(stdout);
}
bool subscribed() { return g_subscribed.load(); }

bool start_agent() {
  if (g_agent_ready.load()) return true;
  if (g_cfg.fake_source) {
    g_agent_ready.store(true);
    return true;
  }
  if (!bt_stack::ensure_ready()) {
    printf("[ble] 栈就绪失败：%s\n", bt_stack::fail_reason());
    fflush(stdout);
    return false;
  }
  g_agent_ready.store(true);
  return true;
}

void stop_agent() {
  stop_scan_impl();
  g_retry_left.store(0);
  clear_pending();
  g_agent_ready.store(false);
  g_state.store(api::BLE_SCANNER_STOPPED);
}

void on_adv(const uint8_t mac[6], int32_t rssi, uint8_t addr_type, const uint8_t *data,
            size_t len) {
  g_adv_in.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lk(g_ring_mu);
  const uint32_t h = g_head;
  if (h - g_tail >= kRingSize) {  // 满：保留读者尚未取走的数据，丢本条新样本
    g_dropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  api::BleRawAdv &s = g_ring[h & (kRingSize - 1)];
  memcpy(s.mac, mac, 6);
  s.rssi = rssi;
  s.addr_type = addr_type;
  memset(s.data, 0, kAdvBytes);
  size_t n = len > kAdvBytes ? kAdvBytes : len;
  if (data && n) memcpy(s.data, data, n);
  s.data_len = static_cast<uint8_t>(n);
  g_head = h + 1;
}

bool poll(std::vector<api::BleRawAdv> *out) {
  out->clear();
  std::lock_guard<std::mutex> lk(g_ring_mu);
  uint32_t t = g_tail;
  const uint32_t h = g_head;
  int max = g_cfg.max_batch > 0 ? g_cfg.max_batch : 10;
  while (t != h && static_cast<int>(out->size()) < max) {
    out->push_back(g_ring[t & (kRingSize - 1)]);
    t++;
  }
  g_tail = t;
  g_adv_out.fetch_add(out->size(), std::memory_order_relaxed);
  return !out->empty();
}

void clear_pending() {
  std::lock_guard<std::mutex> lk(g_ring_mu);
  g_head = 0;
  g_tail = 0;
}

void tick_fake() {
  if (!g_cfg.fake_source || !g_enabled.load() || !g_subscribed.load()) return;
  static long long last = 0;
  long long now = now_ms();
  if (now - last < (g_cfg.batch_ms > 0 ? g_cfg.batch_ms : 200)) return;
  last = now;
  for (const auto &f : kFakes) {
    uint8_t mac[6];
    if (!parse_mac(f.mac, mac)) continue;
    uint8_t buf[kAdvBytes];
    memset(buf, 0, sizeof(buf));
    size_t n = hex2bin(f.hex, buf, sizeof(buf));
    on_adv(mac, f.rssi, 0, buf, n);
  }
}

// 主循环调用：开机竞态重试（仅 register_app 失败时启用，5 秒一次、最多 6 次）。
// 退订 / 关代理 / stop_agent 都会清零，稳态下第一行就返回，零开销。
void tick_retry() {
  // 诊断：每 30 秒报一次广播收发计数（判断"代理到底在不在工作"的唯一可靠依据 ——
  // 2019 的栈不像 2022 那样每条广播都打日志，看日志行数会误判）
  {
    static unsigned long last = 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned long now = static_cast<unsigned long>(ts.tv_sec);
    if (last == 0) last = now;
    if (now - last >= 30) {
      unsigned long in = g_adv_in.load(std::memory_order_relaxed);
      unsigned long out = g_adv_out.load(std::memory_order_relaxed);
      printf("[ble] 30s 广播：收到 %lu 条，交给 HA %lu 条（累计 %lu/%lu）\n", in - g_cnt_in,
             out - g_cnt_out, in, out);
      fflush(stdout);
      g_cnt_in = in;
      g_cnt_out = out;
      last = now;
    }
  }
  int left = g_retry_left.load(std::memory_order_relaxed);
  if (left <= 0) return;
  if (!g_subscribed.load(std::memory_order_relaxed)) {
    g_retry_left.store(0);
    return;
  }
  if (now_ms() < g_retry_next_ms.load(std::memory_order_relaxed)) return;

  if (start_agent()) {
    int r = start_scan_impl();
    printf("[ble] 重试成功 → scan ret=%d（第 %d 次重试）\n", r, kRetryMax - left + 1);
    g_state.store(r == 0 ? api::BLE_SCANNER_RUNNING : api::BLE_SCANNER_FAILED);
    g_retry_left.store(0);
  } else {
    int nl = left - 1;
    g_retry_left.store(nl);
    g_retry_next_ms.store(now_ms() + kRetryIntervalMs);
    printf("[ble] 重试失败（剩 %d 次）：%s\n", nl, bt_stack::fail_reason());
  }
  fflush(stdout);
}

uint32_t scanner_state() { return g_state.load(); }

uint32_t feature_flags() {
  if (!g_enabled.load()) return 0;
  // 叮咚本期只实现被动扫描和原始广播转发；绝不宣告主动连接/远端缓存，
  // 避免 ESPHome/HA 发起本实现不能处理的 GATT V3 CONNECT。
  return api::BLE_FEATURE_PASSIVE_SCAN | api::BLE_FEATURE_RAW_ADVERTISEMENTS;
}

std::string mac_string() { return g_mac; }
uint64_t dropped() { return g_dropped.load(); }

}  // namespace ble_proxy
