// ss_player.h —— Sendspin 播放端（收音频 → 送进 audio_bus 第三路）
//
// 与 ss_proto 的分工
// -----------------
//   ss_proto  负责"连上、握手、拿角色"（协议状态机）
//   ss_player 负责"长期收流、限速、进总线"（一个独立线程 + 重连）
//
// 三个必须知道的约束（都是实测/设计推出来的）
// ------------------------------------------
// 1. **必须按实时速率限流**。服务器会提前约 900ms 把音频推过来
//    （首包 send_ahead=890257us），而 audio_bus 的 push 在满的时候是"丢最旧"。
//    若不加限制，Sendspin 那路 1.5s 的 ring 会被瞬间灌满并持续丢帧 → 满耳卡顿。
//    做法：每次 push 后看 queued_ms(Sendspin)，超过 target_ms 就按差值 sleep。
//    副作用是天然的抖动缓冲：网络抖动 300ms 以内都感知不到。
//
// 2. **不做时间戳对齐（本阶段）**。帧头里的 ts 是"首样本应输出的服务器时间"，
//    真正对齐需要先做协议里的时间同步。当前直接按到达节奏播，单台没问题；
//    多台同步留到后续（届时用 out_frame() + ts 计算目标帧号）。
//
// 3. **数字增益必须留余量**。实测素材峰值 0 dBFS、287 处平顶削波，
//    满幅直出时小喇叭（功放 80%）明显发毛。默认 -6 dB，可用 sendspin_gain_db 调。
//
// 线程模型：一个阻塞读线程 + 短 sleep 限流，绝不忙等（空闲时单核已被唤醒引擎占 35~50%）。
#pragma once

#include <string>

namespace ss_player {

struct Config {
  std::string url;       // ws://<MA>:8927/sendspin（connect 模式用；listen 模式忽略）
  std::string identity;  // 32 字节 X25519 私钥（持久化，决定 client_id）
  std::string psk;       // 32 字节长期 PSK；文件不存在 = 未配对
  std::string pairing_psk;  // 32 字节配对 PSK；操作员提交配对码后 MA 会用它握手
  float gain_db = -6.0f; // 数字增益，负数为衰减（留 headroom）
  int target_ms = 300;   // 抖动缓冲目标深度
  int sample_rate = 44100;  // 与 player@v1 声明的格式一致（排期换算用）
  bool discover = false; // 是否先尝试 mDNS 发现（查不到再用 url）—— connect 模式
  // ---- 连接模式（协议规定广播与主动连互斥，见 aiosendspin connection.py 的合规检查）----
  // listen = 服务端发起模式（推荐）：广播 _sendspin._tcp + 监听 listen_port，MA 反连。
  //          设备不需要知道 MA 地址，换网络/换 MA 都不用改配置。
  // connect = 客户端发起模式（旧行为）：设备按 url / mDNS 主动连 MA。
  bool listen = true;
  int listen_port = 8928;      // listen 模式的 WS 监听端口（规范推荐 8928）
  // 多房间同步（按服务器时间戳排期播放）。默认关：实现还在验证中
  // （时钟同步已通，水位控制有 bug，见 docs/20 §10.5），打开前先用不同步的方式播。
  bool sync = false;
  std::string version;   // 上报给 MA 的软件版本
  std::string name;      // 在 MA 里显示的设备名（多台必须不同，否则列表里分不清）
};

struct Stats {
  bool connected = false;   // 当前是否已连上并被授予 player@v1
  bool playing = false;     // 是否正在放（stream/start ~ stream/end）
  long long frames = 0;     // 累计推入总线的帧数
  int streams = 0;          // 开播次数（stream/start）
  int gaps = 0;             // 流中断次数（播放中队列见底 → 会有可听的空隙）
  unsigned pushes = 0;      // 音频包数
  int buffer_ms = 0;        // 当前缓冲深度（还没播出去的音频，毫秒）
  long long skips = 0;      // 因"已太晚"整块丢弃的次数（同步模式下才有）
  int clock_rtt_ms = 0;     // 时钟同步最好 RTT（毫秒，0 = 还没有可信基准）
  std::string last_error;   // 最近一次连接错误（连接正常时为空）
  std::string server_name;  // MA 的名字
};

// 启动后台线程。返回 false 表示参数不合法（此时不会有线程）。
bool start(const Config &cfg);
void stop();
bool running();

// 线程安全快照，给日志/HA 状态用
Stats stats();

// 是否正在放（供唤醒 duck 判断：sendspin 在放才需要压低）
bool playing();
// 音频输出重新初始化后立即重放MA播放器软静音/用户音量到base gain层。
void reapply_base_gain();

// 设备静音键：**用增益归零代替丢帧**。
// 为什么不能丢帧：丢掉未消费的帧会让 MA 侧 TCP 积压，解除静音瞬间积压突涌 →
// 队列深度剧烈波动 → 可听抖动（2026-11-01 实测）。增益归零则流照常消费，
// 解除时 300ms 淡入，队列状态与静音前一致。
void set_mic_muted(bool m);

}  // namespace ss_player
