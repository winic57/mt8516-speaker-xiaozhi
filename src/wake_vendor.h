// wake_vendor.h —— 厂商唤醒引擎（思必驰 libwakeup_sync_api.so）后端
//
// 依据：docs/07 §10（2019/2022 两版固件实测通过）
//   - wku_new(model_path)              参数是模型文件，不是配置
//   - wku_register_log 必须在 new 之前
//   - wku_start 要调两次：先空词表，再 10 个词 + 10 个阈值
//   - 字段名是 wakeup_words_arr（不是 wku_words_arr）
//   - wku_feed 第 4 个参数不能是 NULL
//   - 输入：S16_LE 交织 8ch / 16kHz
//
// 引擎内部完成 AGC→NS→DOA→波束成形→ACE→TDNN，所以我们只喂裸 8ch，
// 不需要自己实现波束（这也是"收音接近原厂"的前提）。
#ifndef X1VA_WAKE_VENDOR_H
#define X1VA_WAKE_VENDOR_H

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace wake {

struct WakeEvent {
  bool valid = false;
  std::string words;   // 如 "tian mao jing ling"
  float score = 0;
  float doa = 0;       // 声源方位角
  bool doa_valid = false;  // 引擎JSON含合法DOA；缺失/NaN/越界时false，不能默认当0°
  int wku_index = -1;
  bool rechecked = false;  // 是否经过 ACE 复检
  int is_wakeup = -1;      // -1=未复检 0=拒绝 1=接受
};

// 引擎的通用签名（7 个 void* 参数）；实际用到的参数各不相同
using GenFn = void *(*)(void *, void *, void *, void *, void *, void *, void *);
using FeedFn = long (*)(void *, const void *, long, void *);

class VendorWake {
 public:
  ~VendorWake();

  // model_path: wakeup.v5.0.5.0715.bin.x1 的路径
  // lib_path:   libwakeup_sync_api.so 的路径
  bool init(const std::string &lib_path, const std::string &model_path,
            const std::vector<std::string> &words, const std::vector<float> &thresholds);
  // 喂一块 S16 交织 8ch（frames 帧 = 16*ms）
  bool feed(const int16_t *pcm, size_t frames);
  void shutdown();

  bool running() const { return engine_ != nullptr; }
  // 取走最近一次唤醒（取走即清空）
  WakeEvent take_event();
  const char *last_error() const { return err_.c_str(); }
  const std::string &version() const { return version_; }
  // 唤醒回调触发次数（用于统计）。回调线程累加、任意线程读，用 atomic。
  unsigned wake_count() const { return wake_count_.load(); }

  // 由 C 回调转发进来（实现内部使用）
  void on_wake_json(const char *json, int len);

 private:
  void *lib_ = nullptr;
  void *engine_ = nullptr;
  FeedFn feed_ = nullptr;
  GenFn stop_ = nullptr;
  GenFn del_ = nullptr;
  std::string err_;
  std::string version_;
  // pending_ 跨线程：写入在唤醒引擎回调（跑在 capture 线程，可能 SCHED_FIFO），
  // 读取在 run 线程。WakeEvent 含 std::string，不是 trivially copyable，
  // 不能用 atomic —— 必须用互斥量。持锁只做一次结构体拷贝，微秒级。
  WakeEvent pending_;
  std::mutex ev_mu_;
  std::atomic<unsigned> wake_count_{0};
  bool log_enabled_ = false;
};

}  // namespace wake

#endif  // X1VA_WAKE_VENDOR_H
