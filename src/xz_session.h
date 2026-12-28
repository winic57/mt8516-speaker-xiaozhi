// xz_session.h —— 小智会话：音频链路 + 协议状态机 + 唤醒/按键/LED/MCP
//
// 线程：
//   采集（SCHED_FIFO 由调用方或本模块设置）→ 唤醒引擎 + 环形缓冲
//   编码（60ms 帧 → BeamSum/HighPass → Opus → 发送队列）
//   网络（唯一访问 WebSocket 的线程：先 flush 发送队列，再 recv 20ms）
//   主线程 run()：唤醒事件、按键、超时、续听
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "dsp.h"
#include "wake_vendor.h"
#include "led_policy.h"
#include "xz_config.h"
#include "xz_mcp.h"
#include "xz_opus.h"
#include "xz_proto.h"
#include "xz_resample.h"
#include "xz_ws.h"

namespace xz_session {

enum class State {
  kBoot = 0,
  kConnecting,
  kIdle,
  kListening,
  kSpeaking,
  kError,
};

class Session {
 public:
  ~Session();
  Session() = default;
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;

  bool init(const xz_config::Config &cfg, std::string *err);
  bool start(const std::string &ws_url, const std::string &token, int version,
             const std::string &device_id, const std::string &client_id,
             std::string *err);
  void run();
  void stop();
  // 仅置 running_=false（async-signal-safe），由 run() 退出后调用 stop() 清理
  void request_stop() { running_ = false; }

  // 静音键按下时的收尾：清语音队列 + 立即结束当前会话。
  // 线程安全，供 main 的按键回调在任意时刻调用。
  void end_for_mute();

  // 叮咚物理唤醒键（237）：只置原子请求，由 run() 线程统一走 on_wake()。
  // 不在按键线程直接改状态机；静音期间由 on_wake() 按既有规则忽略。
  void wake_by_key() { key_wake_req_.store(true); }

  // 待激活阶段的本地唤醒监听：只启动采集线程给厂商唤醒引擎喂8ch，
  // 不启动编码/网络线程，不上传、不连接任何服务器。init()成功后可调用；
  // stop_wake_monitor()只停采集线程，保留已初始化的唤醒引擎给后续正常会话复用。
  bool start_wake_monitor(std::string *err);
  void stop_wake_monitor();
  wake::WakeEvent take_wake_event() { return wake_.take_event(); }
  // 待激活/未绑定小智时由本地唤醒直接发起一轮 HA 对话。复用待机采集线程做
  // 6麦波束+高通并送入 esphome 上行队列，不建立小智连接、不需要 ws_url。
  bool begin_standby_esphome(const wake::WakeEvent &ev, const std::string &wake_phrase);

  State state() const { return state_.load(); }
  // 小智云端连接失败/会话中途掉线计数，仅用于唤醒后的本地离线提醒，不参与重连决策。
  uint32_t cloud_failures() const { return cloud_fail_seq_.load(); }
  std::string state_name() const;
  const std::string &ws_url() const { return ws_url_; }

  // 阶段 3：给 /api/status 用的只读快照。
  // 只读 atomic + 加锁拷贝字符串，不改变任何运行状态。
  struct Status {
    std::string state;        // idle / connecting / listening / speaking / boot / error
    bool uploading = false;
    std::string session_id;
    std::string last_stt;
    std::string last_tts;
    long long uptime_s = 0;
    float erle_db = 0.f;
    int resets = 0;
    int uplink_frames = 0;
    uint64_t aec_blocks = 0;
    uint64_t aec_avg_us = 0;
    uint64_t aec_p95_us = 0;
    uint64_t aec_max_us = 0;
    uint64_t aec_over4ms = 0;
    uint64_t aec_over6ms = 0;
    uint64_t aec_over8ms = 0;
    uint64_t aec_nn_runs = 0;
    uint64_t aec_nn_skips = 0;
    uint64_t aec_nn_fail = 0;
    bool net_connected = false;
  };
  void snapshot(Status *out) const;

 private:
  // 8ch S16 环形缓冲（会话上行）
  class Ring {
   public:
    void init(size_t frames);
    void push(const int16_t *p, size_t frames);
    size_t pop(int16_t *p, size_t frames);  // 阻塞到够 frames 或 stop
    size_t count();                          // 当前积压（采样点，8ch 交织）
    void clear();
    void stop();

   private:
    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<int16_t> buf_;
    size_t cap_frames_ = 0;
    size_t r_ = 0;
    size_t count_ = 0;
    bool stop_ = false;
  };

  struct OutMsg {
    int opcode = 0;
    std::vector<uint8_t> data;
  };

  bool open_audio(std::string *err);
  bool open_wake(std::string *err);
  void capture_loop();
  void encode_loop();
  void net_loop();
  bool net_connect_once(std::string *err);
  bool wait_hello(int timeout_ms);
  void handle_event(const xz_proto::Event &ev);
  void handle_audio(const std::vector<uint8_t> &data, uint32_t timestamp);
  void flush_out();
  void send_text(const std::string &s);
  void send_binary(std::vector<uint8_t> &&b);
  void set_state(State s);
  // State → LED 模式。LED 只在 run() 里按它统一刷。
  static led_policy::Mode led_mode_for(State s);
  void start_listening(bool clear_ring = true);
  // 播放中被打断：发 abort + 停播 + 开麦（与唤醒词打断同一套机制）
  void interrupt_speaking(const char *reason);
  void stop_listening();
  // 结束本次会话：能发就发 goodbye，然后关闭连接并进入"不重连"状态。
  // reason 只用于日志。
  void end_session(const char *reason);
  void on_wake(const wake::WakeEvent &ev);
  void setup_mcp();
  std::string get_status();
  long long now_ms() const;

  xz_config::Config cfg_;
  xz_ws::Client ws_;
  xz_proto::Codec codec_{1};
  xz_opus::Encoder enc_;
  xz_opus::Decoder dec_;
  xz_resample::Resampler resampler_;
  // 下行解码/重采样的缓冲。放堆上而不是 handle_audio 的栈上：
  // 那两个局部数组合计约 76KB，虽然默认 8MB 栈足够，但一旦将来给网络线程
  // 设 RT 调度并调小栈就会直接溢出，且崩溃点难以定位。
  // 只被网络线程使用，不需要锁。
  std::vector<int16_t> dec_pcm_;   // 5760 样本（24k/60ms 的 4 倍余量）
  std::vector<int32_t> res_pcm_;   // 8192 帧 × 2ch
  xz_mcp::Server mcp_;
  wake::VendorWake wake_;
  dsp::BeamSum beam_;
  dsp::HighPass hp_;
  Ring ring_;

  std::atomic<State> state_{State::kBoot};
  std::atomic<bool> running_{false};
  // 仅待激活唤醒监听线程为true：允许把原始麦克风降混后送入声纹录入/试识别。
  // 正常会话由encode线程带AEC的链路送入voiceprint，不能重复喂。
  std::atomic<bool> wake_monitor_only_{false};
  std::atomic<bool> uploading_{false};
  std::atomic<bool> connected_{false};
  std::atomic<uint32_t> cloud_fail_seq_{0};
  // 是否需要保持连接。false = 会话已结束，待在待唤醒状态等用户再发起。
  // 这条把"服务端正常收尾"与"网络掉线"分开：只有 true 时才重连。
  std::atomic<bool> want_connection_{true};
  // end_session() 置位；由网络线程真正发 goodbye + 关闭 socket（避免跨线程操作连接）。
  std::atomic<bool> pending_goodbye_{false};
  std::atomic<bool> pending_listen_{false};
  // 音频链路是否激活（AEC 是否运行）。语义：从 start_listening 开始，到 end_session 结束。
  // 为什么不用 want_connection_：它的初值是 true（启动即连服务器），
  // 会让"待唤醒 / 唤醒→hello"阶段 AEC 也在跑，与设计不符。
  // 这条标志保证 AEC 只在真正需要音频的会话期间运行，且 tts stop → 续听之间不断。
  std::atomic<bool> audio_active_{false};
  // 本会话是否已经发过 listen start。官方 realtime 下只在首次进入聆听时发一次
  // （application.cc:1068-1076），tts stop 后不重发。重发会让服务端重置 ASR，
  // 把"触发打断的那句话"丢掉。收到 hello（新 session_id）时重置。
  std::atomic<bool> listen_started_{false};

  // 诊断录音句柄（cfg_.dump_uplink=1 时在 start_listening 打开，覆盖写）。
  // 三个文件逐帧对齐：mic_pre（AEC 前）/ uplink（AEC 后，实际发出）/ ref（ch7）。
  FILE *dump_up_ = nullptr;
  FILE *dump_mic_ = nullptr;
  FILE *dump_ref_ = nullptr;
  // 已写入字节数（三个文件合计）。设备 /data 只剩约 29MB，
  // 16k×2B×3 路 = 96KB/s，必须封顶，否则长会话会把分区写满。
  size_t dump_bytes_ = 0;

  // 阶段 3：给 /api/status 用的观测数据。
  // 上行帧数用 atomic 计数，5 秒心跳时 exchange(0) 取走，snapshot 读到的是
  // "自上次心跳以来的帧数"（正常播放期约 80~84）。
  std::atomic<int> up_frames_{0};
  std::atomic<int> down_frames_{0};   // 5 秒内收到的下行音频帧数（0 = 服务端没发音频）

  // v2 服务端 AEC 的时间戳对齐：下行音频帧的 ts 入队，上行编码一帧出队一个回填。
  // 与官方 audio_service.cc 的 timestamp_queue_ 同构（net 线程入队、encode 线程出队）。
  // 队列深度天然等于播放缓冲深度，所以出队拿到的就是"此刻正在播的那帧"的时间戳。
  std::mutex ts_mu_;
  std::deque<uint32_t> ts_q_;
  int ts_hits_ = 0;   // 5 秒内成功回填的帧数
  int ts_miss_ = 0;   // 5 秒内队列为空、按 0 发出的帧数
  uint32_t ts_last_ = 0;
  bool ts_first_logged_ = false;  // 只打一次"收到首个非零 ts"
  bool hdr_logged_ = false;       // 每个连接只打一次下行首帧帧头
  int dbg_recv_ = 0;              // 临时诊断：每个连接前 6 帧的 op/长度
  int bad_frames_ = 0;            // 二进制帧解析失败计数（日志节流用）
  // 最近一轮的 stt / tts 文本：net 线程写，HTTP 线程读，用一把小锁保护。
  mutable std::mutex text_mu_;
  std::string last_stt_;
  std::string last_tts_;
  std::atomic<bool> pending_continuous_{false};
  std::atomic<bool> key_wake_req_{false};  // 物理唤醒键请求（main 写，run 消费）
  // 唤醒时提前点火 AEC 的时刻（0 = 没预热）。用途见 on_wake 的注释：
  // 音乐播放中唤醒时，AEC 必须在"等提示音散完"的那 ~1 秒里先跟着 duck 后的
  // 音乐收敛，否则开麦瞬间滤波器是冷的，前几百毫秒的回声几乎消不掉。
  // run() 会在 8 秒内没进入聆听时把它熄掉，避免连接失败后 AEC 白跑。
  std::atomic<long long> audio_preheat_at_{0};
  // ESPHome/HA离线时本地“在呢+离线提示音”播放期间维持媒体duck的截止时刻。
  std::atomic<long long> prompt_duck_until_ms_{0};
  // 命中退出词后置位：本句 TTS 播完就不再续听。
  std::atomic<bool> exit_pending_{false};
  // 本地人声打断请求：判据在编码线程算，状态切换统一由 run 线程执行
  // （start_listening/stop_listening 只在 run/网络线程调用，避免 state_ 竞态）
  std::atomic<bool> interrupt_req_{false};
  // 近端首次命中的时刻（编码线程独占）。用于统计打断延迟 = pre-roll 需要回溯的长度。
  long long near_start_ms_ = 0;
  int near_hold_ = 0;   // 近端消失的连续帧数，超过 5 帧才认为这句话结束（防 VAD 抖动）
  // probe 日志降噪：只在"变化"时打，另加 5 秒保底。
  //   last_probe_near_：上次打印时的 near（-1 = 还没打过）
  //   last_probe_ratio_big_：上次打印时 ratio 是否 >= 0.3（与 near 判据同一阈值）
  int last_probe_near_ = -1;
  bool last_probe_ratio_big_ = false;
  // 厂家 VAD 从"非语音"跳到"语音"的时刻（编码线程独占）。
  // 只作候选起点：VAD 对擦音/轻声也敏感，能比 rms 门槛更早发现开口；
  // 但 VAD 也会被残余回声误触发，所以必须等 near（ratio<0.3）确认后才采用，
  // 且候选点与确认点间隔超过 1.5s 就丢弃（那是回声，不是人）。
  long long vad_edge_ms_ = 0;
  int prev_vad_state_ = -1;   // 上一帧的 VAD 状态，用来检测 0→1 跳变

  // ---- pre-roll（模式 3 第二步）----
  // 半双工下 TTS 播放期间不上传，但用户已经在说话了。检测延迟实测 377~1526ms，
  // 不留存就会整句被吞（实测 8 秒超时收尾）。这里把 AEC 之后的音频留在内存，
  // 打断生效后先补发，再发实时音频。34 块 × 60ms ≈ 2.0 秒（约 66KB，不落盘）。
  struct PrerollSlot {
    long long t;
    int16_t pcm[960];
  };
  static constexpr int kPrerollSlots = 50;   // 50 × 60ms ≈ 3.0 秒（约 96KB，不落盘）
  std::deque<PrerollSlot> preroll_;          // 仅编码线程访问
  // 补发起点（编码线程写、run 线程只读不到；由编码线程在请求打断时一并写好）
  std::atomic<long long> preroll_from_{-1};
  // 会话已主动结束（goodbye/退出词/窗口结束）。置位后忽略残留的 tts/listen
  // 事件与续听请求，直到下一次唤醒（on_wake 清掉）。
  // 实测必要性：服务端一次应答会发两次 tts stop，第二次会把续听又打开并立刻重连。
  std::atomic<bool> ended_{false};
  // 本地打断（AEC 后人声检测）发出 abort 后，服务端会回一条 tts stop。
  // 这条 stop 是"我们自己要求停的"，不能按"播完"处理：按播完走会掉回 idle，
  // 触发 run() 的"idle 禁止上行"，180ms 后再重开麦 —— 用户插话前半句被丢
  // （0.7.6 设备日志实测：listening → idle → 强制停止上行 → listening）。
  // 用到期时间而不是布尔标志：abort 后若服务端不回 stop，标志不会永久残留。
  std::atomic<long long> local_abort_until_{0};
  // 无任何有效唤醒DOA时用哨兵，BeamSum据此走6麦全向平均；不能默认指向0°。
  static constexpr int kNoDoa = -1000;
  std::atomic<int> last_doa_{kNoDoa};
  std::atomic<int> down_rate_{24000};

  std::string ws_url_;
  std::string host_;
  std::string path_;
  std::string token_;
  std::string device_id_;
  std::string client_id_;
  int port_ = 443;
  bool use_tls_ = true;
  int version_ = 1;
  std::string session_id_;
  mutable std::mutex sid_mu_;   // mutable：snapshot() 是 const 也要锁

  std::mutex out_mu_;
  std::deque<OutMsg> out_q_;

  std::thread cap_th_;
  std::thread enc_th_;
  std::thread net_th_;

  // ---- 聆听窗口（2026-11-27 重构）----
  // 旧实现是"从 listen start 起的绝对时长"，说长句会被中途掐断。现在拆成四个计时器：
  //   A 无人开口：listen_start_ 起 nospeech 时间内没检测到语音 → 收尾
  //   B 硬顶    ：listen_cap_ 到点 → 收尾（防环境噪音挂死）
  //   C 等回复  ：收到 stt 后 tts 迟迟不来 → 收尾
  //   D 播放    ：speak_deadline_（原有逻辑）
  // 关键：一旦 spoken_ 为真，A 永久失效；"说完"由服务端 VAD 决定（stt 事件）。
  std::atomic<long long> listen_start_{0};
  std::atomic<long long> listen_cap_{0};
  std::atomic<bool> spoken_{false};
  std::atomic<long long> reply_deadline_{0};
  std::atomic<long long> speak_deadline_{0};
  std::atomic<long long> continuous_at_{0};
  long long started_ms_ = 0;
};

}  // namespace xz_session
