// wake_vendor.cpp —— 厂商唤醒引擎封装（dlopen，不链接）
#include "wake_vendor.h"

#include <dlfcn.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "dsp.h"

namespace wake {

namespace {

// 引擎回调是 C 函数指针，用全局实例指针把结果带回对象（单实例，够用）
VendorWake *g_self = nullptr;

void wake_cb(void *ctx, const char *data, int len) {
  (void)ctx;
  if (g_self && data) g_self->on_wake_json(data, len);
}

// SGP（中间结果）回调：引擎每 10ms 就会调一次，必须给一个真实函数，
// 传 (void*)1 这种假指针会在回调时 SIGSEGV（踩过）。
void sgp_cb(void *ctx, const char *data, int len) {
  (void)ctx;
  (void)data;
  (void)len;
}

void log_cb(void *ctx, const char *data, int len) {
  (void)ctx;
  (void)len;
  // 引擎日志默认不打印（很吵）；需要时用 --wake-log 打开
  if (g_self && data && getenv("X1VA_WAKE_LOG")) {
    printf("[wku] %s\n", data);
  }
}

// 从引擎回调的 JSON 里取一个字符串字段： "key" : "value"
bool json_str(const char *json, const char *key, std::string *out) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char *p = strstr(json, pat);
  if (!p) return false;
  p = strchr(p + strlen(pat), ':');
  if (!p) return false;
  p++;
  while (*p == ' ' || *p == '\t') p++;
  if (*p != '"') return false;
  p++;
  const char *q = strchr(p, '"');
  if (!q) return false;
  out->assign(p, static_cast<size_t>(q - p));
  return true;
}

// 取数值字段（引擎把数字也写成字符串，两种都支持）
bool json_num(const char *json, const char *key, float *out) {
  char pat[64];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char *p = strstr(json, pat);
  if (!p) return false;
  p = strchr(p + strlen(pat), ':');
  if (!p) return false;
  p++;
  while (*p == ' ' || *p == '\t' || *p == '"') p++;
  char *end = nullptr;
  double v = strtod(p, &end);
  if (end == p) return false;
  *out = static_cast<float>(v);
  return true;
}

}  // namespace

VendorWake::~VendorWake() { shutdown(); }

bool VendorWake::init(const std::string &lib_path, const std::string &model_path,
                      const std::vector<std::string> &words,
                      const std::vector<float> &thresholds) {
  shutdown();
  g_self = this;
  printf("[wake] step1 dlopen\n");

  lib_ = dlopen(lib_path.c_str(), RTLD_NOW | RTLD_GLOBAL);
  if (!lib_) {
    err_ = std::string("dlopen: ") + dlerror();
    return false;
  }

  auto fn_new = reinterpret_cast<void *(*)(const char *)>(dlsym(lib_, "wku_new"));
  auto fn_reg_log = reinterpret_cast<void *(*)(void *, void *)>(dlsym(lib_, "wku_register_log"));
  auto fn_reg_low =
      reinterpret_cast<void *(*)(void *, void *, void *)>(dlsym(lib_, "wku_regist_lowwku"));
  auto fn_reg_sgp =
      reinterpret_cast<void *(*)(void *, void *, void *)>(dlsym(lib_, "wku_register_json_sgp"));
  auto fn_start = reinterpret_cast<void *(*)(void *, void *, void *, void *, void *, void *, void *)>(
      dlsym(lib_, "wku_start"));
  auto fn_feed = reinterpret_cast<FeedFn>(dlsym(lib_, "wku_feed"));
  auto fn_stop = reinterpret_cast<GenFn>(dlsym(lib_, "wku_stop"));
  auto fn_del = reinterpret_cast<GenFn>(dlsym(lib_, "wku_delete"));
  auto fn_ver = reinterpret_cast<const char *(*)(void)>(dlsym(lib_, "wku_version"));

  if (!fn_new || !fn_start || !fn_feed || !fn_stop || !fn_del) {
    err_ = "missing wku_* symbols";
    dlclose(lib_);
    lib_ = nullptr;
    return false;
  }
  printf("[wake] step2 dlsym ok, version=%s\n", fn_ver ? fn_ver() : "?");
  if (fn_ver) {
    const char *v = fn_ver();
    version_ = v ? v : "";
  }

  // 1) register_log 必须在 new 之前（实测漏掉它引擎不工作）
  printf("[wake] step3 register_log\n");
  if (fn_reg_log) fn_reg_log(nullptr, reinterpret_cast<void *>(log_cb));

  // 2) new
  printf("[wake] step4 new(%s)\n", model_path.c_str());
  engine_ = fn_new(model_path.c_str());
  if (!engine_) {
    err_ = "wku_new failed (model path?)";
    dlclose(lib_);
    lib_ = nullptr;
    return false;
  }

  // 3) 两个回调注册
  printf("[wake] step5 regist_lowwku/sgp\n");
  if (fn_reg_low) fn_reg_low(engine_, reinterpret_cast<void *>(1), reinterpret_cast<void *>(wake_cb));
  if (fn_reg_sgp) fn_reg_sgp(engine_, reinterpret_cast<void *>(1), reinterpret_cast<void *>(sgp_cb));

  // 4) start 两次：先空词表（用模型内置 14 词），再 10 词自定义
  printf("[wake] step6 start(empty)\n");
  const char *env0 = "{\"wakeup_words_arr\":[],\"thresh_arr\":[]}";
  fn_start(engine_, const_cast<void *>(static_cast<const void *>(env0)),
           reinterpret_cast<void *>(static_cast<long>(strlen(env0))), reinterpret_cast<void *>(1),
           reinterpret_cast<void *>(wake_cb), reinterpret_cast<void *>(1),
           reinterpret_cast<void *>(sgp_cb));

  std::string env1 = "{\"wakeup_words_arr\":[";
  for (size_t i = 0; i < words.size(); i++) {
    if (i) env1 += ",";
    env1 += "\"" + words[i] + "\"";
  }
  env1 += "],\"thresh_arr\":[";
  for (size_t i = 0; i < thresholds.size(); i++) {
    if (i) env1 += ",";
    char b[16];
    snprintf(b, sizeof(b), "%.6f", thresholds[i]);
    env1 += b;
  }
  env1 += "]}";
  printf("[wake] step7 start(words)\n");
  void *rc = fn_start(engine_, const_cast<void *>(static_cast<const void *>(env1.c_str())),
                      reinterpret_cast<void *>(static_cast<long>(env1.size())),
                      reinterpret_cast<void *>(1), reinterpret_cast<void *>(wake_cb),
                      reinterpret_cast<void *>(1), reinterpret_cast<void *>(sgp_cb));

  feed_ = fn_feed;
  stop_ = fn_stop;
  del_ = fn_del;
  printf("[wake] engine ready: %s (%zu words, start rc=%p)\n", version_.c_str(), words.size(), rc);
  return true;
}

bool VendorWake::feed(const int16_t *pcm, size_t frames) {
  if (!engine_ || !feed_) return false;
  // 8ch 交织 S16；第 4 个参数不能是 NULL，传 engine 本身（实测可行）
  long len = static_cast<long>(frames * 8 * sizeof(int16_t));
  long rc = feed_(engine_, pcm, len, engine_);
  return rc == 0;
}

void VendorWake::on_wake_json(const char *json, int len) {
  (void)len;
  WakeEvent ev;
  ev.valid = true;
  json_str(json, "wakeup_words", &ev.words);
  json_num(json, "score", &ev.score);
  float raw_doa = 0.f;
  if (json_num(json, "DOA", &raw_doa) && dsp::normalize_doa(raw_doa, &ev.doa)) {
    ev.doa_valid = true;
  } else {
    ev.doa = raw_doa;
    ev.doa_valid = false;
  }
  float idx = 0;
  if (json_num(json, "wku_index", &idx)) ev.wku_index = static_cast<int>(idx);
  float isw = -1;
  if (json_num(json, "is_wakeup", &isw)) {
    ev.rechecked = true;
    ev.is_wakeup = static_cast<int>(isw);
  }
  // 临界区只做结构体拷贝与计数。
  // printf 必须留在锁外：日志可能几十微秒，别占着锁拖住采集线程。
  {
    std::lock_guard<std::mutex> lk(ev_mu_);
    pending_ = ev;
  }
  wake_count_.fetch_add(1, std::memory_order_relaxed);
  printf("[wake] *** %s  score=%.3f DOA=%.1f%s idx=%d recheck=%d\n", ev.words.c_str(), ev.score,
         ev.doa, ev.doa_valid ? "" : "(invalid)", ev.wku_index, ev.is_wakeup);
}

WakeEvent VendorWake::take_event() {
  std::lock_guard<std::mutex> lk(ev_mu_);
  WakeEvent e = pending_;
  pending_ = WakeEvent{};
  return e;
}

void VendorWake::shutdown() {
  if (engine_ && stop_) stop_(engine_, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
  if (engine_ && del_) del_(engine_, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
  engine_ = nullptr;
  feed_ = nullptr;
  stop_ = nullptr;
  del_ = nullptr;
  if (lib_) {
    dlclose(lib_);
    lib_ = nullptr;
  }
  if (g_self == this) g_self = nullptr;
}

}  // namespace wake
