// bt_stack_rpc.cpp —— 叮咚原厂 btservice 的只读 RPC 广播客户端
//
// 真机证据（2026-12-26，MT8167 / 2019 固件）：
//   · libmtk_bt_service_client.so 的 service_init / gattc_base_init / register_app / scan
//     返回0；btservice 不停、不重启，Wi-Fi/音频/HA/Sendspin均不受影响。
//   · 原厂客户端内部把经典蓝牙 GAP inquiry-response 回调包装器（库偏移0xc254）的
//     第三个参数误当函数指针调用（0x44f6cc 未映射）；该事件与 BLE 被动扫描无关。
//   · 仅跳过这一个已定位的调用点（LR 低12位0x274 且 PC 为低地址），其他 SIGSEGV 不拦截。
#include "bt_stack.h"

#include <dlfcn.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>

namespace bt_stack {
namespace {

constexpr const char *kLibRpcStruct = "/usr/lib64/libmtk_bt_ipcrpc_struct.so";
constexpr const char *kLibRpc = "/usr/lib64/libipcrpc.so";
constexpr const char *kLibRpcClient = "/usr/lib64/libmtk_bt_service_client.so";
constexpr const char *kUuid = "12345678-1234-5678-9abc-1234567890ab";
constexpr int kClientIf = 4;

using Cb = void (*)(void *, void *, void *, void *);
Cb g_rpc_table[128];
AdvSink g_adv_sink = nullptr;
void *g_rpc = nullptr;
bool g_ready = false;
FailStage g_fail = kFailNone;
std::string g_reason;
std::atomic<uint32_t> g_skipped_gap{0};

int (*p_scan)() = nullptr;
int (*p_stop_scan)() = nullptr;
int (*p_set_scan_params)(int, int, int) = nullptr;

void cb_nop(void *, void *, void *, void *) {}

// RPC 槽2=扫描结果（无AD）、槽15=带AD的原始广播。只采用带有效TLV的原始广播。
void on_adv_raw(void *p, void *, void *, void *) {
  if (reinterpret_cast<uintptr_t>(p) < 0x10000 || !g_adv_sink) return;
  const auto *b = static_cast<const unsigned char *>(p);
  char addr[19]{};
  std::memcpy(addr, b + 4, 18);
  unsigned v[6];
  if (std::sscanf(addr, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
    return;
  uint8_t mac[6];
  for (int i = 0; i < 6; ++i) mac[i] = static_cast<uint8_t>(v[i]);
  const int32_t rssi = *reinterpret_cast<const int32_t *>(b);
  const uint8_t *ad = b + 0x16;
  size_t n = 0;
  while (n < 62) {
    const uint8_t l = ad[n];
    if (l == 0 || n + 1 + l > 62) break;
    n += 1 + static_cast<size_t>(l);
  }
  if (n) g_adv_sink(mac, rssi, 0, ad, n);
}

void on_vendor_segv(int, siginfo_t *, void *vp) {
  auto *uc = static_cast<ucontext_t *>(vp);
  const uintptr_t pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
  const uintptr_t lr = static_cast<uintptr_t>(uc->uc_mcontext.regs[30]);
  if ((lr & 0xfff) == 0x274 && pc < 0x10000000ULL) {
    // 模拟该可选经典蓝牙回调返回 -3；不触碰 BLE 广播路径。
    uc->uc_mcontext.pc = lr;
    uc->uc_mcontext.regs[0] = static_cast<uint64_t>(-3);
    const uint32_t n = g_skipped_gap.fetch_add(1) + 1;
    if (n == 1 || n % 50 == 0) {
      static const char msg[] = "[bt] skipped vendor GAP inquiry callback\n";
      (void)!write(2, msg, sizeof(msg) - 1);
    }
    return;
  }
  signal(SIGSEGV, SIG_DFL);
  raise(SIGSEGV);
}

void set_fail(FailStage s, const char *why) {
  g_fail = s;
  g_reason = why ? why : "";
  std::fprintf(stderr, "[bt] RPC失败(%d): %s\n", static_cast<int>(s), g_reason.c_str());
  std::fflush(stderr);
}

}  // namespace

void set_adv_sink(AdvSink fn) { g_adv_sink = fn; }
FailStage fail_stage() { return g_fail; }
const char *fail_reason() { return g_reason.empty() ? "ok" : g_reason.c_str(); }
uint32_t skipped_vendor_gap_callbacks() { return g_skipped_gap.load(); }

bool ensure_ready() {
  if (g_ready) return true;
  if (g_fail != kFailNone) return false;
  struct sigaction sa {};
  sa.sa_sigaction = &on_vendor_segv;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGSEGV, &sa, nullptr);

  void *st = dlopen(kLibRpcStruct, RTLD_NOW | RTLD_GLOBAL);
  void *rpc = dlopen(kLibRpc, RTLD_NOW | RTLD_GLOBAL);
  g_rpc = dlopen(kLibRpcClient, RTLD_NOW | RTLD_GLOBAL);
  if (!st || !rpc || !g_rpc) {
    set_fail(kFailDlopen, dlerror());
    return false;
  }
  auto svc_init = reinterpret_cast<int (*)()>(dlsym(g_rpc, "a_mtk_bt_service_init"));
  auto base_init = reinterpret_cast<int (*)(void *, void *)>(
      dlsym(g_rpc, "a_mtkapi_bt_gattc_base_init"));
  auto reg_app = reinterpret_cast<int (*)(const char *, int)>(
      dlsym(g_rpc, "a_mtkapi_bt_gattc_register_app"));
  p_scan = reinterpret_cast<int (*)()>(dlsym(g_rpc, "a_mtkapi_bt_gattc_scan"));
  p_stop_scan = reinterpret_cast<int (*)()>(dlsym(g_rpc, "a_mtkapi_bt_gattc_stop_scan"));
  p_set_scan_params = reinterpret_cast<int (*)(int, int, int)>(
      dlsym(g_rpc, "a_mtkapi_bt_gattc_set_scan_parameters"));
  if (!svc_init || !base_init || !reg_app || !p_scan || !p_stop_scan) {
    set_fail(kFailDlopen, "原厂RPC客户端关键符号缺失");
    return false;
  }
  int r = svc_init();
  std::fprintf(stderr, "[bt] rpc service_init ret=%d\n", r);
  if (r != 0) {
    set_fail(kFailServiceInit, "a_mtk_bt_service_init返回非0");
    return false;
  }
  usleep(300 * 1000);
  for (auto &fn : g_rpc_table) fn = cb_nop;
  g_rpc_table[2] = on_adv_raw;
  g_rpc_table[15] = on_adv_raw;
  unsigned char aux[64]{};
  r = base_init(g_rpc_table, aux);
  std::fprintf(stderr, "[bt] rpc gattc_base_init ret=%d\n", r);
  if (r != 0) {
    set_fail(kFailGattcInit, "a_mtkapi_bt_gattc_base_init返回非0");
    return false;
  }
  r = reg_app(kUuid, 0);
  std::fprintf(stderr, "[bt] rpc register_app ret=%d client_if=%d\n", r, kClientIf);
  if (r != 0) {
    set_fail(kFailRegisterApp, "a_mtkapi_bt_gattc_register_app返回非0");
    return false;
  }
  g_ready = true;
  return true;
}

int scan_start() {
  if (!g_ready || !p_scan) return -1;
  const int r = p_scan();
  std::fprintf(stderr, "[bt] rpc scan ret=%d\n", r);
  return r;
}

int scan_stop() {
  if (!g_ready || !p_stop_scan) return -1;
  const int r = p_stop_scan();
  std::fprintf(stderr, "[bt] rpc stop_scan ret=%d\n", r);
  return r;
}

int scan_set_params(int interval_ms, int window_ms) {
  if (!g_ready || !p_set_scan_params) return -1;
  if (interval_ms <= 0 || window_ms <= 0) return 0;
  if (window_ms > interval_ms) window_ms = interval_ms;
  int interval = interval_ms * 8 / 5;
  int window = window_ms * 8 / 5;
  if (interval < 4) interval = 4;
  if (window < 4) window = 4;
  return p_set_scan_params(kClientIf, interval, window);
}

}  // namespace bt_stack
