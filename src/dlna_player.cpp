// dlna_player.cpp —— 拉流 → 嗅探 → 解码 → 重采样 → 推 audio_bus(Media)
//
// 线程模型：**每首歌一个 worker 线程**。换歌 = stop() 再 open()（SOAP 层就是这么调的）。
// 比"常驻线程 + 代次"简单，且 stop 时能真正回收所有资源。
// stop 的关键：先 interrupt() 关 socket，否则会卡在 recv 上等 15 秒超时，
// 而 SOAP 的 Play/Pause 是同步等的 —— 手机端会以为设备死了。
//
// 节流用**双基准**（方案 §6.4，这条是必需的）：
//   ① 队列水位：Media 路 ≥600ms 就停读，防止"总线满→丢最旧→爆音"；
//   ② 帧时钟：已推送的 44.1k 帧数不能领先"播放起点的墙钟"太多。
// 只有 ① 会在**静音**时失效：静音下 push 被跳过，队列恒空，水位永远不涨，
// 于是会一路解码到结尾、位置飞走。② 就是补这个洞的。
#include "dlna_player.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "audio_bus.h"
#include "audio_out.h"
#include "dlna_decode.h"
#include "dlna_gena.h"
#include "dlna_state.h"
#include "dlna_stream.h"
#include "xz_log.h"

namespace dlna_player {
namespace {

using dlna_state::Transport;

constexpr int kRate = 44100;          // 总线固定 44.1k
constexpr int kChunkFrames = 1024;    // 每次解码的源帧数（≈23ms @44.1k）
// 水位上限 / 允许领先实时的量。
// ★ 实测（2026-12-13，002 放 QQ音乐那首）：只留 100ms 余量时队列长期只剩
//   1 个块（23ms），等于零库存 —— 网络或调度抖一下就见底。Media 队列容量有
//   3 秒（audio_bus.cpp），所以余量给到 400ms 是安全的：起播/seek 慢 0.4s，
//   换来的是不靠运气。
constexpr int kHighWaterMs = 800;
constexpr int kLeadMs = 400;
// "已推时长"比"解码器报的总长"短多少才算音源被掐断。
// 实测正常结束后差 0.1~0.7 秒（编码器 padding / 最后一帧），所以留 1.5 秒。
constexpr int kEarlyEndToleranceMs = 1500;

std::atomic<bool> g_run{false};
std::atomic<bool> g_paused{false};
std::atomic<bool> g_active{false};
std::atomic<int64_t> g_seek_ms{-1};
std::thread g_thr;
// 串行化open/stop对同一个g_thr的join/赋值；不参与worker音频锁顺序。
std::mutex g_ctl_mu;
std::mutex g_io_mu;
dlna_stream::Stream *g_stream = nullptr;   // 仅用于 stop 时 interrupt
std::mutex g_mu;
std::condition_variable g_cv;
// 只保护“检查暂停/静音/run → push Media → 推进out_frames”与清队列的互斥，不覆盖解码/网络。
std::mutex g_push_mu;
std::mutex g_seek_mu;
std::condition_variable g_seek_cv;
uint64_t g_seek_seq = 0;
uint64_t g_seek_pending_id = 0;
uint64_t g_seek_claimed_id = 0;
uint64_t g_seek_done_id = 0;
int64_t g_seek_pending_ms = -1;
bool g_seek_done_ok = false;

// 源 → 44.1k/2ch/S32 的转换（直通 / 线性插值 + 声道归一）
class ToBus {
 public:
  void init(int rate, int ch) {
    rate_ = rate > 0 ? rate : kRate;
    ch_ = ch > 0 ? ch : 1;
    step_ = static_cast<double>(rate_) / static_cast<double>(kRate);
    pos_ = 0.0;
    last_.assign(static_cast<size_t>(ch_ > 2 ? 2 : ch_), 0);
    passthrough_ = (rate_ == kRate);
  }
  void reset() { pos_ = 0.0; }

  // 返回写入 out 的帧数（每帧 2 个 int32）
  size_t process(const int16_t *in, size_t frames, int32_t *out, size_t out_cap_frames) {
    if (frames == 0 || out_cap_frames == 0) return 0;
    if (passthrough_) {
      const size_t n = frames < out_cap_frames ? frames : out_cap_frames;
      for (size_t i = 0; i < n; ++i) {
        const int c0 = 0;
        const int c1 = (ch_ >= 2) ? 1 : 0;
        out[i * 2] = static_cast<int32_t>(in[i * ch_ + c0]) << 16;
        out[i * 2 + 1] = static_cast<int32_t>(in[i * ch_ + c1]) << 16;
      }
      save_tail(in, frames);
      return n;
    }
    size_t produced = 0;
    double p = pos_;
    while (produced < out_cap_frames && p < static_cast<double>(frames)) {
      const size_t i0 = static_cast<size_t>(p);
      const double frac = p - static_cast<double>(i0);
      const int c1 = (ch_ >= 2) ? 1 : 0;
      const double l0 = sample(in, frames, i0, 0);
      const double l1 = sample(in, frames, i0 + 1, 0);
      const double r0 = sample(in, frames, i0, c1);
      const double r1 = sample(in, frames, i0 + 1, c1);
      out[produced * 2] =
          static_cast<int32_t>((l0 + (l1 - l0) * frac) * 65536.0);
      out[produced * 2 + 1] =
          static_cast<int32_t>((r0 + (r1 - r0) * frac) * 65536.0);
      p += step_;
      ++produced;
    }
    save_tail(in, frames);
    // 相对下一块的起点（可能为负 = 上一块已超前，正确）
    pos_ = p - static_cast<double>(frames);
    return produced;
  }

 private:
  double sample(const int16_t *in, size_t frames, size_t idx, int c) const {
    const int cc = (c < ch_) ? c : (ch_ - 1);
    if (idx < frames) return static_cast<double>(in[idx * ch_ + cc]);
    // 越界用上一块最后一帧顶（线性插值端点）
    if (!last_.empty()) {
      const size_t li = static_cast<size_t>(cc) < last_.size() ? static_cast<size_t>(cc)
                                                               : last_.size() - 1;
      return static_cast<double>(last_[li]);
    }
    return 0.0;
  }
  void save_tail(const int16_t *in, size_t frames) {
    if (frames == 0 || last_.empty()) return;
    for (size_t c = 0; c < last_.size(); ++c) {
      const size_t cc = c < static_cast<size_t>(ch_) ? c : static_cast<size_t>(ch_ - 1);
      last_[c] = in[(frames - 1) * ch_ + cc];
    }
  }

  int rate_ = kRate;
  int ch_ = 2;
  double step_ = 1.0;
  double pos_ = 0.0;
  bool passthrough_ = true;
  std::vector<int16_t> last_;
};

int64_t elapsed_ms(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - t0)
      .count();
}

// 曲终时的"位置策略"。三种，不能一律归零 —— 这是真机事故（2026-12-14）：
//   网易云等安卓控制器**不订阅事件**，只每秒轮询 GetPositionInfo，靠
//   `RelTime 与 TrackDuration` 比大小判断"这首歌播完了"。我们曲终把位置归 0，
//   它就永远等不到 RelTime == TrackDuration → 单曲循环不重播、自动下一首也不触发。
//   （"拖到末尾能切歌"是因为那是 App 自己按自己的时间轴判断的，与我们的回报无关。）
enum class EndPos {
  kReset = 0,   // 归 0：显式 Stop / 打开失败 → 按 Play 从头开始
  kHold = 1,    // 停在当前位置：音源中断 → 手机再按 Play 从中断点续
  kAtEnd = 2,   // 停在末尾：自然播完 → 控制器看到 RelTime == TrackDuration
};

void finish(Transport end_state, const char *why, EndPos policy = EndPos::kReset) {
  dlna_state::set_playing(false);
  // 先定位、再改状态：快照里不应出现"STOPPED + 旧位置"或"STOPPED + 0"的中间态。
  if (end_state == Transport::kStopped) {
    if (policy == EndPos::kAtEnd) {
      const int64_t dur = dlna_state::duration_ms();
      if (dur > 0) dlna_state::seek_ms(dur);
    } else if (policy == EndPos::kReset) {
      dlna_state::seek_ms(0);
    }
  }
  dlna_state::set_transport(end_state);
  dlna_gena::notify_transport();
  xz_log::info("dlna/player: %s", why);
}

void worker(std::string uri) {
  dlna_stream::Stream s;
  std::string ctype, err;
  if (!s.open(uri, &ctype, &err)) {
    dlna_state::set_error("打开失败：" + err);
    g_active.store(false);      // 先置"不在播"，再改状态（理由见函数末尾注释）
    finish(Transport::kStopped, "打开失败");
    return;
  }
  {
    std::lock_guard<std::mutex> lk(g_io_mu);
    g_stream = &s;
  }

  // ---- 嗅探：按魔数为主，Content-Type 为辅 ----
  uint8_t head[4096];
  const int hn = s.peek(head, sizeof(head));
  std::string why;
  const dlna_decode::Codec codec =
      dlna_decode::sniff(ctype, head, static_cast<size_t>(hn < 0 ? 0 : hn), &why);
  xz_log::info("dlna/player: 容器判定 = %s（%s）",
               dlna_decode::codec_name(codec), why.c_str());
  if (codec == dlna_decode::Codec::kUnknown) {
    dlna_state::set_error("无法识别容器：" + why);
    g_active.store(false);
    finish(Transport::kStopped, "容器未知，拒绝解码");
    return;
  }
  dlna_state::set_codec(dlna_decode::codec_name(codec));

  std::unique_ptr<dlna_decode::Decoder, void (*)(dlna_decode::Decoder *)> dec(
      dlna_decode::create(codec, &s, &err), &dlna_decode::destroy);
  if (!dec) {
    dlna_state::set_error(err);
    g_active.store(false);
    finish(Transport::kStopped, err.c_str());
    return;
  }

  const int rate = dec->rate();
  const int ch = dec->channels();
  const int64_t total = dec->total_frames();
  if (total > 0) {
    dlna_state::set_duration_ms(total * 1000 / (rate > 0 ? rate : kRate));
  }
  xz_log::info("dlna/player: %s  %dHz %dch  总长 %lldms%s", dec->name(), rate, ch,
               static_cast<long long>(total > 0 ? total * 1000 / rate : 0),
               total > 0 ? "" : "（长度未知）");

  ToBus tobus;
  tobus.init(rate, ch);
  std::vector<int16_t> pcm(static_cast<size_t>(kChunkFrames) * static_cast<size_t>(ch));
  // 插值输出可能比输入多（32k→44.1k 是 1.38 倍），留足余量
  const size_t out_cap = static_cast<size_t>(kChunkFrames) * kRate /
                             static_cast<size_t>(rate > 0 ? rate : kRate) +
                         16;
  std::vector<int32_t> s32(out_cap * 2);

  int64_t out_frames = 0;                       // 已推送的 44.1k 帧
  int64_t base_out = 0;                         // t0 时刻的基准
  auto t0 = std::chrono::steady_clock::now();
  bool failed = false;
  bool ended_early = false;   // 音源提前中断（见 got==0 处的判定）

  // ---- P3 验收用的播放统计（每 5 秒一行）----
  // 为什么必须有它：日志里"能投、位置在走"不等于"音频真被声卡消费了"——
  // 位置由时钟推进，与解码无关（P2 阶段占位实现也是这么走的）。
  // 唯一能自证的是**队列被实时排空**：Media 队列长期非空且不涨，说明
  // audio_out 真的在按 44.1k 消费它；队列见底（0）说明这一瞬没有数据可出，
  // 就是欠载。`underrun=0` 是方案 §1.4 的验收项，不能靠"我觉得没事"。
  auto stat_t0 = t0;
  size_t q_min = static_cast<size_t>(-1), q_max = 0;
  uint64_t q_sum = 0, q_n = 0, underrun_runs = 0;
  bool q_was_empty = true;
  // 声卡欠载：这是 ALSA 自己的 xrun 计数（硬件层"缓冲被抽空"），
  // 与上面"队列空档"互为印证 —— 队列空一次不一定断音（ALSA 还有自己的缓冲），
  // 但声卡计数涨了就一定断过。
  unsigned hw_ur_last = audio_out::underruns();

  // 队列采样。**两个采样点**：推送前 + 推送后。
  // 只在推送后采样会有盲区 —— 两次推送之间（23ms）队列可能已经空了，没人看见，
  // 于是"欠载 0"只等于"我瞄的那些时刻没见底"（用户 2026-12-13 指出的问题）。
  auto note_q = [&](size_t q) {
    if (q < q_min) q_min = q;
    if (q > q_max) q_max = q;
    q_sum += q;
    ++q_n;
    // 从"有数据"变成"空"算一次欠载起点（每次空档都可能是一声"咔"）
    if (q == 0 && !q_was_empty) ++underrun_runs;
    q_was_empty = (q == 0);
  };

  while (g_run.load()) {
    // ---- seek 请求 ----
    int64_t want_seek = g_seek_ms.exchange(-1);
    uint64_t ack_id = 0;
    if (want_seek < 0) {
      std::lock_guard<std::mutex> slk(g_seek_mu);
      if (g_seek_pending_id != 0 && g_seek_claimed_id == 0) {
        ack_id = g_seek_pending_id;
        g_seek_pending_id = 0;
        g_seek_claimed_id = ack_id;
        want_seek = g_seek_pending_ms;
        g_seek_pending_ms = -1;
      }
    }
    if (want_seek >= 0) {
      const int64_t fr = want_seek * (rate > 0 ? rate : kRate) / 1000;
      const bool seek_ok = dec->seek(fr);
      if (seek_ok) {
        tobus.reset();
        // 队列里还压着 seek 之前的音频（余量 400ms 时最多 0.4 秒）：
        // 不清就会先播旧内容再跳，听起来像"拖了没反应然后突然跳"。
        audio_out::clear(audio_out::Src::Media);
        q_was_empty = true;
        out_frames = want_seek * kRate / 1000;
        base_out = out_frames;
        t0 = std::chrono::steady_clock::now();
        xz_log::info("dlna/player: seek 到 %lldms 成功", static_cast<long long>(want_seek));
      } else {
        xz_log::warn("dlna/player: seek 到 %lldms 失败（服务器不支持 Range？）",
                     static_cast<long long>(want_seek));
        dlna_state::set_error("seek 不支持");
      }
      if (ack_id != 0) {
        std::lock_guard<std::mutex> slk(g_seek_mu);
        g_seek_done_id = ack_id;
        g_seek_done_ok = seek_ok;
        g_seek_claimed_id = 0;
        g_seek_cv.notify_all();
      }
    }

    if (g_paused.load()) {
      q_was_empty = true;      // 暂停期间队列被排空是正常的，别记成空档
      std::unique_lock<std::mutex> lk(g_mu);
      g_cv.wait_for(lk, std::chrono::milliseconds(50));
      continue;
    }

    // ---- 节流：水位 ----
    const size_t q = audio_bus::queued_ms(audio_bus::Src::Media);
    if (dlna_state::mute()) {
      // 静音时队列本就该是 0，别把它记成欠载；同时复位"曾经非空"标记，
      // 否则取消静音后的第一笔采样会凭空多算一次欠载。
      q_was_empty = true;
    } else {
      note_q(q);            // 推送前的采样：补上"两次推送之间见底"的盲区
    }
    if (q >= static_cast<size_t>(kHighWaterMs)) {
      std::unique_lock<std::mutex> lk(g_mu);
      g_cv.wait_for(lk, std::chrono::milliseconds(10));
      continue;
    }
    // ---- 节流：帧时钟（静音时唯一有效的那个）----
    const int64_t expect = base_out + elapsed_ms(t0) * kRate / 1000;
    if (out_frames > expect + (static_cast<int64_t>(kRate) * kLeadMs / 1000)) {
      std::unique_lock<std::mutex> lk(g_mu);
      g_cv.wait_for(lk, std::chrono::milliseconds(5));
      continue;
    }

    // ---- 解码 ----
    const int got = dec->read(pcm.data(), static_cast<size_t>(kChunkFrames));
    if (got < 0) {
      const char *why = dec->last_error();
      dlna_state::set_error(why && *why ? why : "解码失败");
      xz_log::warn("dlna/player: 解码失败（%s），停止", why && *why ? why : "unknown");
      failed = true;
      break;
    }
    if (got == 0) {
      // ★ 解码器返回 0 有两种完全不同的含义：真的播完了，或者音源被掐断。
      //   靠"已推时长 vs 解码器报的总长"区分（长度未知的 VBR 没有总长，只能当正常结束）。
      //   实测（2026-12-13）：QQ音乐私有节点在手机 App 被系统冻结后会掐流，
      //   断点随机（109/130/151/179 秒），原来一律报"播放结束"，手机端以为歌播完了。
      const int64_t pushed_ms = out_frames * 1000 / kRate;
      const int64_t total_ms =
          total > 0 ? total * 1000 / (rate > 0 ? rate : kRate) : 0;
      const bool short_of_total = total_ms > 0 && pushed_ms + kEarlyEndToleranceMs < total_ms;
      if (short_of_total &&
          s.end_reason() == dlna_stream::Stream::End::kTotal) {
        // 源把 Content-Length 的字节全给了，只是容器声明的总长更长
        // （典型：试听片段 / Xing 头高报）。这不是断流，别报错吓用户。
        xz_log::warn("dlna/player: 源数据已读完，但容器声明总长更长"
                     "（已推 %lldms / 总长 %lldms，可能是试听片段）",
                     static_cast<long long>(pushed_ms), static_cast<long long>(total_ms));
      } else if (short_of_total) {
        ended_early = true;
        char detail[128];
        std::snprintf(detail, sizeof(detail), "音源中断：已播 %llds / 总长 %llds",
                      static_cast<long long>(pushed_ms / 1000),
                      static_cast<long long>(total_ms / 1000));
        dlna_state::set_error(detail);
        xz_log::warn(
            "dlna/player: 流中断：已推 %lldms / 总长 %lldms（差 %lldms），"
            "已读 %lld/%lld 字节，原因=%s",
            static_cast<long long>(pushed_ms), static_cast<long long>(total_ms),
            static_cast<long long>(total_ms - pushed_ms),
            static_cast<long long>(s.bytes_read()), static_cast<long long>(s.size()),
            dlna_stream::Stream::end_name(s.end_reason()));
      } else {
        xz_log::info("dlna/player: 到末尾，播放结束");
      }
      break;
    }
    const size_t n = tobus.process(pcm.data(), static_cast<size_t>(got),
                                   s32.data(), out_cap);
    if (n > 0) {
      bool advanced = false;
      bool pushed = false;
      {
        std::lock_guard<std::mutex> plk(g_push_mu);
        // pause/stop/mute与清队列用同一把锁：清队列后worker不能再落入刚解出的迟到块。
        if (g_run.load() && !g_paused.load()) {
          advanced = true;
          // 手机端静音：解码数据照常消费、位置继续走，只是不推总线。
          if (!dlna_state::mute()) {
            if (!audio_out::push_s32(audio_out::Src::Media, s32.data(), n)) {
              dlna_state::set_error("音响不可用（audio_out 未就绪）");
              xz_log::warn("dlna/player: push_s32 失败，停止");
              failed = true;
            } else {
              pushed = true;
            }
          }
        }
      }
      if (failed) break;
      if (advanced) out_frames += static_cast<int64_t>(n);
      if (pushed) note_q(audio_bus::queued_ms(audio_bus::Src::Media));
    }

    // ---- 每 5 秒一行统计：已推秒数 / 队列水位 / 欠载次数 ----
    if (elapsed_ms(stat_t0) >= 5000 && q_n > 0) {
      const unsigned hw_ur = audio_out::underruns();
      xz_log::info(
          "dlna/player: 统计 已推 %.1fs  队列 min/avg/max=%llu/%llu/%llu ms"
          "  队列空档 %llu 次  声卡欠载 +%u(累计 %u)",
          static_cast<double>(out_frames) / kRate,
          static_cast<unsigned long long>(q_min),
          static_cast<unsigned long long>(q_sum / q_n),
          static_cast<unsigned long long>(q_max),
          static_cast<unsigned long long>(underrun_runs),
          hw_ur - hw_ur_last, hw_ur);
      hw_ur_last = hw_ur;
      stat_t0 = std::chrono::steady_clock::now();
      q_min = static_cast<size_t>(-1);
      q_max = 0;
      q_sum = 0;
      q_n = 0;
    }
  }

  {
    std::lock_guard<std::mutex> lk(g_io_mu);
    g_stream = nullptr;
  }
  s.close();

  // 末尾补一行（短音频不到 5 秒也有记录），欠载次数是整段累计
  if (q_n > 0) {
    const unsigned hw_ur = audio_out::underruns();
    xz_log::info(
        "dlna/player: 结束统计 已推 %.1fs  末段队列 min/avg=%llu/%llu ms"
        "  队列空档累计 %llu 次  声卡欠载 累计 %u 次",
        static_cast<double>(out_frames) / kRate,
        static_cast<unsigned long long>(q_min),
        static_cast<unsigned long long>(q_sum / q_n),
        static_cast<unsigned long long>(underrun_runs), hw_ur);
  }

  // ★ 先置"不在播"，再改传输状态。
  //   中间这点窗口里如果有人按 Play，Play 会看到 !active() 去 open()，
  //   而 open() 里的 stop() 会 join 本线程 —— 于是本线程剩下的 finish()
  //   一定在下一个 worker 启动**之前**跑完，不会出现"新 worker 已经 PLAYING、
  //   旧 worker 又把它改回 STOPPED"这种反序。
  g_active.store(false);

  const bool was_running = g_run.exchange(false);
  if (!was_running && !failed) {
    // 被外部 stop() 掉：状态由上层（SOAP Stop）负责，这里不覆盖
    xz_log::info("dlna/player: 已被停止");
  } else if (!failed) {
    if (ended_early) {
      finish(Transport::kStopped, "音源中断，回 STOPPED（保留中断位置）", EndPos::kHold);
    } else {
      // 自然播完：位置停在末尾（不是 0），控制器靠它判断"这首歌放完了"
      finish(Transport::kStopped, "播放完毕，回 STOPPED（位置停在末尾）", EndPos::kAtEnd);
    }
  } else {
    finish(Transport::kStopped, "因错误停止");
  }
  g_paused.store(false);
  g_seek_ms.store(-1);
  // 未接手的同步请求随worker结束明确失败，不让HTTP线程白等到超时。
  std::lock_guard<std::mutex> slk(g_seek_mu);
  g_seek_pending_id = 0;
  g_seek_pending_ms = -1;
  g_seek_cv.notify_all();
}

}  // namespace

static void stop_locked() {
  if (!g_run.exchange(false)) {
    if (g_thr.joinable()) g_thr.join();
    g_active.store(false);
    return;
  }
  {
    std::lock_guard<std::mutex> lk(g_io_mu);
    if (g_stream) g_stream->interrupt();
  }
  {
    std::lock_guard<std::mutex> lk(g_mu);
    g_cv.notify_all();
  }
  if (g_thr.joinable()) g_thr.join();
  g_active.store(false);
  g_paused.store(false);
  {
    std::lock_guard<std::mutex> slk(g_seek_mu);
    g_seek_pending_id = 0;
    g_seek_pending_ms = -1;
    g_seek_cv.notify_all();
  }
}

bool open(const std::string &uri, const std::string &protocol_info, int64_t start_ms) {
  if (uri.empty()) return false;
  std::lock_guard<std::mutex> ctl(g_ctl_mu);
  // 换歌：先让上一首彻底退出（含 join），再起新的
  stop_locked();
  if (!g_run.exchange(true)) {
    g_active.store(true);
    g_paused.store(false);
    // ★ 起始位置在起线程**之前**写：worker 进循环第一件事就是 exchange 它。
    g_seek_ms.store(start_ms >= 0 ? start_ms : -1);
    // 换歌/重起时清掉 Media 队列里上一首没播完的尾巴（Voice 不动）
    audio_out::clear(audio_out::Src::Media);
    xz_log::info("dlna/player: 开始拉流 %s | proto=%s",
                 uri.size() > 110 ? (uri.substr(0, 110) + "…").c_str() : uri.c_str(),
                 protocol_info.empty() ? "?" : protocol_info.c_str());
    g_thr = std::thread(worker, uri);
    return true;
  }
  return false;
}

void play() {
  g_paused.store(false);
  std::lock_guard<std::mutex> lk(g_mu);
  g_cv.notify_all();
}

void pause() {
  g_paused.store(true);
  // 不能只停止以后的push：清掉尚未混进声卡的排队尾音。已写入ALSA的当前块
  // 无法单独撤回，保留硬件缓冲的短尾。
  std::lock_guard<std::mutex> plk(g_push_mu);
  audio_out::clear(audio_out::Src::Media);
  std::lock_guard<std::mutex> lk(g_mu);
  g_cv.notify_all();
}

void stop() {
  std::lock_guard<std::mutex> ctl(g_ctl_mu);
  stop_locked();
  std::lock_guard<std::mutex> plk(g_push_mu);
  audio_out::clear(audio_out::Src::Media);
}

void flush_output() {
  std::lock_guard<std::mutex> plk(g_push_mu);
  audio_out::clear(audio_out::Src::Media);
}

bool seek(int64_t ms, int timeout_ms) {
  if (ms < 0) ms = 0;
  if (!g_active.load() || !g_run.load()) return false;
  std::unique_lock<std::mutex> lk(g_seek_mu);
  // worker退出时先清g_active、后在g_seek_mu下清pending；锁内复查避免向已死worker投递后空等。
  if (!g_active.load() || !g_run.load()) return false;
  // 同时只接受一个定位请求；旧请求未决时明确拒绝新请求，避免后到的seek覆盖先前回执。
  if (g_seek_pending_id != 0 || g_seek_claimed_id != 0) return false;
  const uint64_t id = ++g_seek_seq;
  g_seek_pending_id = id;
  g_seek_pending_ms = ms;
  lk.unlock();
  g_cv.notify_all();
  lk.lock();
  const auto deadline = std::chrono::steady_clock::now() +
      std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 1);
  const bool finished = g_seek_cv.wait_until(lk, deadline, [&] {
    return g_seek_done_id >= id || g_seek_pending_id != id;
  });
  if (!finished) {
    // worker尚未接手：撤回请求，返回失败后不会再迟到执行。
    if (g_seek_pending_id == id) {
      g_seek_pending_id = 0;
      g_seek_pending_ms = -1;
    }
    return false;
  }
  if (g_seek_done_id >= id) return g_seek_done_ok;
  // 已被接手（或已取消）：已接手时等明确完成，保证不会“回失败后音频又跳”。
  if (g_seek_claimed_id == id) {
    g_seek_cv.wait(lk, [&] { return g_seek_done_id >= id; });
    return g_seek_done_ok;
  }
  return false;
}

bool active() { return g_active.load(); }

void start() {}

void stop_all() { stop(); }

}  // namespace dlna_player
