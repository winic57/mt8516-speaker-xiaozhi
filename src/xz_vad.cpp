#include "xz_vad.h"

#include "xz_log.h"

#include <atomic>
#include <dlfcn.h>
#include <mutex>

namespace xz_vad {
namespace {

typedef void *(*fn_new)(const char *);
typedef int (*fn_start)(void *, void *, void *);
typedef int (*fn_setting)(void *, const char *);
typedef int (*fn_feed)(void *, const void *, int);
typedef int (*fn_reset)(void *);
typedef void (*fn_void)(void *);

void *g_lib = nullptr;
void *g_handle = nullptr;
fn_feed g_feed = nullptr;
fn_reset g_reset = nullptr;
fn_void g_stop = nullptr;
fn_void g_del = nullptr;
std::atomic<int> g_state{-1};
std::atomic<bool> g_ready{false};
// feed 在编码线程、reset 在会话/网络线程，库本身不保证线程安全 —— 必须串行化
std::mutex g_mu;

// 库的回调签名：void(void *user, int state)
void trampoline(void * /*user*/, int state) { g_state.store(state); }

void reset_all() {
  g_state.store(-1);
  g_ready.store(false);
  g_handle = nullptr;
  g_feed = nullptr;
  g_reset = nullptr;
  g_stop = nullptr;
  g_del = nullptr;
}

}  // namespace

bool init(const std::string &lib_path, const std::string &model_path) {
  if (g_ready.load()) return true;
  if (lib_path.empty() || model_path.empty()) {
    xz_log::warn("vad: 未配置库或模型路径，厂家 VAD 关闭");
    return false;
  }

  g_lib = ::dlopen(lib_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
  if (g_lib == nullptr) {
    xz_log::warn("vad: dlopen %s 失败: %s", lib_path.c_str(), ::dlerror());
    reset_all();
    return false;
  }

  auto p_new = reinterpret_cast<fn_new>(::dlsym(g_lib, "vad_new"));
  auto p_start = reinterpret_cast<fn_start>(::dlsym(g_lib, "vad_start"));
  auto p_set = reinterpret_cast<fn_setting>(::dlsym(g_lib, "vad_setting"));
  g_feed = reinterpret_cast<fn_feed>(::dlsym(g_lib, "vad_feed"));
  g_reset = reinterpret_cast<fn_reset>(::dlsym(g_lib, "vad_reset"));
  g_stop = reinterpret_cast<fn_void>(::dlsym(g_lib, "vad_stop"));
  g_del = reinterpret_cast<fn_void>(::dlsym(g_lib, "vad_delete"));

  if (p_new == nullptr || p_start == nullptr || p_set == nullptr || g_feed == nullptr ||
      g_stop == nullptr || g_del == nullptr) {
    xz_log::warn("vad: dlsym 缺符号（库版本不匹配？）");
    ::dlclose(g_lib);
    g_lib = nullptr;
    reset_all();
    return false;
  }

  g_handle = p_new(model_path.c_str());
  if (g_handle == nullptr) {
    xz_log::warn("vad: vad_new(%s) 失败（模型与库不配套？）", model_path.c_str());
    ::dlclose(g_lib);
    g_lib = nullptr;
    reset_all();
    return false;
  }

  // ★ 必须传 3 个参数：少传会把垃圾当回调，feed 时跳野地址
  if (p_start(g_handle, nullptr, reinterpret_cast<void *>(trampoline)) != 0) {
    xz_log::warn("vad: vad_start 失败");
    g_del(g_handle);
    ::dlclose(g_lib);
    g_lib = nullptr;
    reset_all();
    return false;
  }

  // 与厂商一致；返回值非 0 不致命
  p_set(g_handle, "{\"AdditionalPauseTime\":0,\"RightMargin\":200}");

  g_ready.store(true);
  xz_log::info("vad: 已启用（%s）", model_path.c_str());
  return true;
}

bool ready() { return g_ready.load(); }

void feed(const int16_t *pcm, int samples) {
  if (!g_ready.load() || pcm == nullptr || samples <= 0) return;
  // ★ 长度是字节数，不是样本数
  std::lock_guard<std::mutex> lk(g_mu);
  g_feed(g_handle, pcm, samples * 2);
}

void reset() {
  if (!g_ready.load() || g_reset == nullptr) return;
  std::lock_guard<std::mutex> lk(g_mu);
  g_state.store(-1);
  g_reset(g_handle);
}

int state() { return g_state.load(); }

void close() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_handle != nullptr) {
    if (g_stop != nullptr) g_stop(g_handle);
    if (g_del != nullptr) g_del(g_handle);
  }
  if (g_lib != nullptr) ::dlclose(g_lib);
  g_lib = nullptr;
  reset_all();
}

}  // namespace xz_vad
