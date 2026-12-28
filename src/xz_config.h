// xz_config.h —— key=value 配置（与 x1va 的 x1va.conf 同风格）
#pragma once

#include <string>
#include <vector>

namespace xz_config {

struct Config {
  // 服务器
  std::string server_mode = "official";  // official | custom
  std::string ota_url = "https://api.tenclass.net/xiaozhi/ota/";
  std::string ws_url;                    // custom 模式必填
  std::string ws_token;
  int protocol_version = 1;              // 1|2|3

  // 身份
  std::string device_id;                 // 空=读 wlan0 MAC
  std::string client_id;                 // 空=从 state.json 读/生成
  // 设备所在区域（如 客厅 / 卧室 / 厨房）：仅用于上报，让上层按区域找对应设备。
  // 出口：webui 的 /api/status（xz_report）；MCP self.device.get_status 的返回；
  // server_mode=custom 时 hello 也带。官方协议没有专门的区域字段。
  // UTF-8，上限 64 字节，空 = 未设置。
  std::string area;
  std::string user_agent = "dingdong-mini2/0.1.0";

  // 音频
  std::string mic_dev = "hw:0,1";
  std::string spk_dev = "hw:0,0";
  std::string prompt_dir = "/data/xiaozhi/prompts";
  // 0.6.3 的 wake_words 模块：CSV（中文名,拼音,阈值），带 409 音节校验。
  // 留空则退回下面的 wake_words/wake_thresh（无音节校验，仅兼容旧配置）。
  std::string wake_words_file = "/data/xiaozhi/wake_words.conf";
  std::vector<std::string> wake_words;   // 拼音，| 分隔
  std::vector<float> wake_thresh;        // 与 wake_words 等长
  float doa_fallback = 0.0f;             // 无 DOA 时的固定角度

  // 交互
  // continuous 默认开启：没有配置文件、或配置里不写这一项，都按"连续对话"跑。
  // 要关掉就在配置里显式写 continuous=0。
  int continuous = 1;
  // ---- 聆听窗口（2026-11-27 重构，语义已变）----
  // A 无人开口：唤醒/续听后这么久没有检测到语音就收尾（原 15s 死窗口的替代）。
  int listen_nospeech_ms = 8000;
  // B 硬顶：单次聆听最长时长，防止环境噪音让会话永远挂着。
  int listen_max_ms = 30000;
  // C 等回复：已收到 stt（服务端判定说完）后，等待 tts 的上限。
  int reply_wait_ms = 30000;
  // 判定"有人开口"的 RMS 阈值（beamform 后的单声道 int16）。
  // 实测参考：安静底噪 16~27，键盘/桌椅杂音 341~439，正常说话 808~1609。
  // 取 600 是为了同时避开杂音、又不漏掉小声说话；换房间/换摆放时可调。
  int listen_voice_rms = 600;
  // 打印聆听期的 RMS 采样（每 2 秒一行），仅校准时打开，平时关。
  int listen_debug = 0;
  // 播放中"检测到人声就打断"总开关。1=开（默认）；0=只记录不打断。
  // 标定时必须设 0：打断会切状态、停 AEC，把"纯回声"数据打断成碎片。
  int interrupt_voice = 1;
  // 整个会话只发一次 listen start(realtime)。
  // 官方行为（xiaozhi-esp32 application.cc:1068-1076）：realtime 下只有首次进入聆听
  // 才 SendStartListening，tts stop 后不重发 —— 重发会让服务端重置 ASR 会话，
  // 丢掉"触发打断的那句话"。设 0 可退回旧的每轮发送行为（服务端若不认就得关）。
  int session_single_listen_start = 1;
  // 诊断录音：把上行音频落盘，用于离线分析 / 肉耳试听。
  // 每次 start_listening 覆盖写 /data/xiaozhi/dump/ 下三个文件：
  //   mic_pre.raw  AEC 前（beam + highpass 输出）
  //   uplink.raw   AEC 后（实际发出去的上行）
  //   ref.raw      第 7 通道（播放回采）
  // 16kHz / S16LE / 单声道，三者逐帧对齐。默认关，只用于测试。
  int dump_uplink = 0;
  // 设备 MCP 工具暴露级别：minimal(默认) = 音量读/写 + 设备状态；
  // full = 再加 set_mute / led.set_color / led.set_state。
  // reboot 另有 allow_reboot 单独把关，不受此档位影响。
  std::string mcp_expose = "minimal";
  // 唤醒提示音文件（完整路径）。
  //   空字符串 = 用 <prompt_dir>/wakeup_response_5.wav
  //   "none"   = 禁用自定义音，使用内置合成音
  std::string wake_prompt_wav;
  // ESPHome/HA专用唤醒提示音：空/none=内置合成音；same=跟随wake_prompt_wav；
  // 其他=WAV路径。与小智分开，Web可选不同音频。需重启生效。
  std::string esphome_wake_prompt_wav;
  // 提示音播完后的静默守卫（毫秒）：等扬声器余音/混响衰减再开麦，避免被 STT 收进去。
  //   -1 = 自动：加载到自定义 wav 用 180ms，否则 0（与 x1va 0.6.3 一致）
  //  >=0 = 强制使用该值
  int prompt_guard_ms = -1;
  // 以下两个键已废弃：仍能解析，但只打告警、不再生效（见 xz_config.cpp）。
  int continuous_timeout = 6000;
  int wake_listen_timeout = 15000;
  // 连续对话退出词：stt 文本包含其中之一 → 本句答完就结束会话，回到待唤醒。
  // 内置 6 个，**不可删除、不可修改**（用户 2026-12-06 明确要求）：
  //   要加就写 exit_words_extra，程序合并后生效。
  // 实测补充（2026-11-25）：用户说"晚安"时设备仍在对话，因为原表里没有它。
  std::vector<std::string> exit_words = {"再见", "拜拜", "晚安", "退下",
                                         "结束对话", "我要睡了"};
  // 用户追加的退出词（竖线分隔），与上面的内置列表合并。
  // 这条是给网页配置用的；exit_words 保留为"完全自定义"的高级入口。
  std::vector<std::string> exit_words_extra;
  // duck_volume 已于 2026-12-13 移除：它从 0.4.0 起只被解析、从未接线，
  // 真正生效的是 dlna_duck（对话时把 Media 压到 20%）。老 conf 里留着不报错，只告警。
  int volume = 50;
  int allow_reboot = 0;

  // ---- DLNA / DMR（手机投送音乐；设计与实测见 docs/DLNA-方案.md）----
  // 1 = 开启（默认）：监听 1900/8090，手机能在"投屏/设备"里看到本机。
  // 0 = 关闭：不建线程、不开端口，行为与没有这个功能时一致。
  int dlna = 1;
  int dlna_port = 8090;
  // 手机设备列表里显示的名字。**空 = 自动**：finalize 里补成
  // "小智音箱-MAC 后六位-DLNA"；手工填则原样使用（同网多台设备要能分开）。
  std::string dlna_name;
  // 对话中音乐压到的增益（0.0~1.0）：唤醒时压音量但不暂停，AEC 照常消回声。
  // 0.0 = 音乐静音但位置继续走（兜底：若 0.2 时 stt 仍被音乐污染就调到 0）。
  float dlna_duck = 0.2f;
  // 报文级诊断：打印每条 SOAP/SUBSCRIBE。日志量很大，只在排障时打开。
  int dlna_log = 0;

  // ---- Sendspin（Music Assistant 推流播放端，移植 x1va 0.6.5；默认关）----
  // 1 = 开启：设备广播 _sendspin._tcp:8928，MA 主动反连（listen 模式）；
  // 0 = 关闭：不建线程、不开端口、行为与没有这个功能时一致。
  int sendspin = 1;
  int sendspin_port = 8928;
  // MA 里显示的设备名。空 = 基础名 + "-MA"（基础名默认"小智音箱-MAC后六位"）。
  std::string sendspin_name;
  // 数字增益（dB）：MA 推来的 PCM 峰值可达 0 dBFS，默认 -6 dB 留余量防削顶。
  float sendspin_gain_db = -6.0f;
  // 多房间同步（按服务器时间戳排期播放）。0 = 收到就播（单台足够）。
  int sendspin_sync = 1;
  // ---- 蓝牙音箱 A2DP SINK（手机连本机放歌，默认启用）----
  // 1=核心拉起/data/xiaozhi/bt/bt_audio_helper并由FIFO接入audio_bus::BtAudio；
  // 与Sendspin/AirPlay共用主音量、静音、唤醒duck。与实验性bt_proxy互斥。
  int bt_speaker = 1;
  // 空=自动沿用DLNA/Sendspin设备名“小智音箱-<MAC后六位>”，不再使用原厂测试遗留名。
  std::string bt_name;

  // ---- 融合终端：ESPHome 原生 API / Voice Assistant（默认关闭的实验能力）----
  // 0=不监听/不广播；1=启动 API 与 mDNS。协议模块来自只读 X1 参考，P1 先提供
  // 设备发现与只读状态；语音路由在后续阶段启用。该端口目前为明文，只在可信内网
  // 显式开启，不向公网转发。
  // 融合终端默认同时启用两套语音助手；可在Web总体功能中单独关闭。
  int xiaozhi = 1;
  int esphome = 1;
  int esphome_port = 6053;
  // 基础蓝牙代理（ESPHome bluetooth_proxy，仅被动扫描/原始广播）。0=关闭不宣告；
  // 1=HA 订阅后经原厂 btservice RPC 开扫。主动 GATT 连接未实现，不随此项宣告。
  int bt_proxy = 0;
  // 空 = 按叮咚 MAC 自动派生 dingdong-mini2-xxxxxx；不得沿用 X1 身份。
  std::string esphome_name;
  std::string esphome_friendly_name;
  // 路由用的唤醒词中文名（必须存在于 wake_words.conf）；后续阶段生效。
  std::string esphome_wake_word = "天猫精灵";
  // 默认走官方小智的唤醒词中文名（同样必须在 wake_words.conf 中）。
  std::string xiaozhi_wake_word = "小智小智";
  // 237 物理唤醒键默认目标：xiaozhi（当前已验证行为）| esphome。
  std::string wake_key_backend = "xiaozhi";

  // 实时优先级（0=不设置）。设备是 root；实测稳定后可设 capture=80 / encode=60。
  // 默认 0：与 x1va 基线行为一致，避免未实测就改变调度。
  int rt_capture = 0;
  int rt_encode = 0;

  // AEC（DTLN 模型）。
  // 1 = 加载模型 + 需要时自动运行（会话中 / 音乐播放中唤醒的预热窗口），默认。
  // 0 = 完全不加载（排障用）。
  // 为什么不常开：实测 speaking 期单块 2.8ms（≈34% 单核），纯放音乐时没必要一直烧。
  int aec = 1;
  // 服务端 AEC：1 = 设备不做 AEC，hello 声明 features.aec=true，由服务端消除回声
  //   （需要 protocol_version=2 的 timestamp 对齐；与 aec=1 互斥，置 1 时忽略 aec）
  int server_aec = 0;
  // 厂家 VAD（libvad_api.so + LSTM 模型）：0=关闭（默认），1=用 VAD 判"有人开口"
  int vad_vendor = 0;
  std::string vad_lib = "/data/xiaozhi/vendor/libvad_api.so";
  std::string vad_model = "/data/xiaozhi/vendor/vad_lstm_2020_0110.bin";
  // 声学校准（只测量/落盘，不改BeamSum/AEC系数）；工具默认就绪，只有用户点按钮/HA按键才执行。
  int acoustic_calib = 1;
  std::string acoustic_calib_file = "/data/xiaozhi/acoustic_calib.json";
  // 本地人声打断（模式 3：半双工 + AEC + 本地判打断）
  //   interrupt_voice=1 才启用；interrupt_vad=1 时判据换成"厂家 VAD 判人声 + ratio 判近端"
  int interrupt_vad = 0;
  int interrupt_frames = 6;          // 16 帧窗口内需命中的帧数（6 帧 = 360ms）
  int interrupt_cooldown_ms = 1500;  // 打断后的冷却，防连续误触发
  // 全双工：播放时保持上行，让服务端能在说话中打断（需要 AEC 生效）
  int full_duplex = 0;
  std::string aec_model1 = "/data/xiaozhi/aec/dtln_aec_128_1.tflite";
  std::string aec_model2 = "/data/xiaozhi/aec/dtln_aec_128_2.tflite";

  // 网络 / 日志
  // 状态上报地址（x1-webui），例如 http://127.0.0.1:8080
  //   留空 = 不上报（默认）。填了就每秒 POST 一次 <webui_url>/api/report。
  std::string webui_url;  // 已废弃：内置 8080 页面已移除，此键仍被解析但不再使用（旧 conf 不必改）
  int activate_page_port = 8080;
  std::string log_file = "/data/xiaozhi/xiaozhi.log";
  int log_max_kb = 2048;
  int http_timeout_ms = 10000;
  std::string state_file = "/data/xiaozhi/state.json";

  // 激活码语音播报
  //   进入激活后每轮播 "激活码" + 6 位数字，轮间隔 gap_ms，循环直到绑定成功。
  //   voice_volume：进入激活时强制设置的系统音量（用户按 ± 可改，静音键有效）。
  int activation_voice = 1;
  int activation_voice_gap_ms = 2000;
  int activation_voice_volume = 50;
  std::string activation_prompt_dir;  // 空=<prompt_dir>/activation
};

// 读取失败不致命：缺失项用默认值，返回 true；仅文件存在但格式错时返回 false。
bool load(const char *path, Config *out, std::string *err);

// 从 /sys/class/net/wlan0/address 读 MAC；失败返回空。
std::string read_wlan_mac();

}  // namespace xz_config
