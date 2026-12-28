// ring.h —— 采集线程与主循环之间的定长块环形缓冲
//
// 为什么需要它：
//   之前是"读 20ms → 同步 feed 引擎 → 同步发网络"串在一个线程里，
//   任何一环超过 20ms，整体就落后于实时（实测会话期只有 ~0.5x 实时）。
//   拆开后：采集线程只管把 ALSA 数据搬进环形缓冲，主循环按自己的节奏消费，
//   ALSA 侧永远有人及时读，不会因为下游慢而 overrun。
//
// 策略：缓冲满时**丢最旧的块**（音频实时性优先，宁可丢老数据也不要越积越多）。
#ifndef X1VA_RING_H
#define X1VA_RING_H

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

namespace audio {

class BlockRing {
 public:
  BlockRing(size_t capacity_blocks, size_t block_samples)
      : capacity_(capacity_blocks), samples_(block_samples) {}

  // 拷入一块；缓冲满则丢最旧的。返回 false 表示发生了丢弃。
  bool push(const int16_t *data, size_t samples) {
    bool dropped = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (buf_.size() >= capacity_) {
        buf_.pop_front();
        drops_++;
        dropped = true;
      }
      std::vector<int16_t> blk(samples);
      std::memcpy(blk.data(), data, samples * sizeof(int16_t));
      buf_.push_back(std::move(blk));
    }
    cv_.notify_one();
    return !dropped;
  }

  // 取一块；timeout_ms 内没有则返回 0
  size_t pop(int16_t *out, int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu_);
    if (!cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return !buf_.empty(); })) {
      return 0;
    }
    auto blk = std::move(buf_.front());
    buf_.pop_front();
    size_t n = blk.size();
    std::memcpy(out, blk.data(), n * sizeof(int16_t));
    return n;
  }

  size_t drops() const {
    std::lock_guard<std::mutex> lk(mu_);
    return drops_;
  }
  size_t depth() const {
    std::lock_guard<std::mutex> lk(mu_);
    return buf_.size();
  }
  size_t block_samples() const { return samples_; }

 private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::vector<int16_t>> buf_;
  size_t capacity_;
  size_t samples_;
  size_t drops_ = 0;
};

}  // namespace audio

#endif  // X1VA_RING_H
