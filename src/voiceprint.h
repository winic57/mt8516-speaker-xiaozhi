// voiceprint.h —— 本地 8 人声纹（MFCC + GMM-UBM，docs/34 P4）
//
// 纯本地：不上传音频/声纹；模型与特征存 /data/x1va/voiceprint/。
// 输入：AEC 之后的 16k 单声道 S16（来自 uplink_dsp 线程）。
// 识别时机：一轮对话上行结束（主循环 on_turn_end）；结果异步算完由主循环轮询推 HA。
// 录入：HA 按钮 / 命令文件 /（可选）网页调用 begin_enroll()，喂音频直到检测到说完。
#ifndef X1VA_VOICEPRINT_H
#define X1VA_VOICEPRINT_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace voiceprint {

struct Config {
  bool enabled = false;
  std::string db_path = "/data/x1va/voiceprint/voiceprints.dat";
  float min_score = 0.30f;   // 最低 top1 LLR（自测/离线口径见 docs/34）
  float min_margin = 0.25f;  // top1 - top2 至少这么多
  int max_speakers = 8;
};

bool start(const Config &cfg);
void stop();
bool enabled();

// ---- DSP 线程调用（60ms/960 样本；内部加锁、不做重活）----
void feed(const int16_t *pcm16k, size_t frames);

// ---- 主循环调用 ----
void set_collect(bool on);      // Streaming 上行期间收集本轮音频（on=false 时结束并提交识别）
void on_turn_end();             // 兼容语义：结束收集并异步识别（等价 set_collect(false)）
bool enrolling();               // 正在等待/采集录入音频（主循环需让 DSP 保持活跃）
bool wants_audio();             // 同 enrolling（DSP 线程取音频判据）
void tick();                    // 主循环周期调用：检查命令文件、超时、清理状态
bool begin_enroll(const std::string &name);  // 开始录入（最多 8 人；同名追加语料）
bool begin_enroll_auto(std::string *used_name = nullptr);  // 自动取 成员1..8 空位
bool delete_speaker(const std::string &name);

// ---- 主循环轮询结果（有变化才返回 true）----
bool take_result(std::string *speaker);  // 例如 "张三" / "未知"
bool take_status(std::string *status);   // 录入/删除/错误状态
std::string status_text();
std::string speaker_text();
std::string speaker_list();              // "张三,李四"（调试/网页用）

// ---- 网页桥（docs/36）用：状态快照与控制 ----
struct WebSpeaker {
  std::string name;
  int frames = 0;  // 10ms/帧（39 维）→ 秒 = frames / 100
};
struct WebState {
  int enroll_state = 0;  // 0 idle | 1 recording | 2 training | 3 success | 4 failed
  std::string enroll_name;
  int progress_ms = 0, speech_ms = 0, window_ms = 5000;
  int last_enroll_speech_ms = 0, last_enroll_frames = 0;

  int test_state = 0;  // 0 idle | 1 recording | 2 analyzing | 3 done | 4 failed
  int test_progress_ms = 0, test_window_ms = 3000, test_speech_ms = 0;
  std::string test_name;
  float test_score = 0.0f, test_margin = 0.0f;
  bool test_match = false;
  std::string test_msg;

  std::string status;
  std::string current_speaker;
  float min_score = 0.0f, min_margin = 0.0f;
  std::vector<WebSpeaker> speakers;

  bool has_last = false;
  std::string last_result, last_top;  // result="张三"/"未知"，top=最高分候选
  float last_score = 0.0f, last_margin = 0.0f;
};
bool busy();  // 录入/试识别进行中（采集或后台训练/评分）
bool begin_test();  // 试识别 3 秒（库为空/忙时返回 false 并写状态文本）
bool rename_speaker(const std::string &old_name, const std::string &new_name);
bool clear_all();  // 清空全部声纹（忙时拒绝并写状态文本）
void web_state(WebState *out);

// 供离线单测工具（tools/vp_selftest）直接调用，不经过麦克风/线程状态机
namespace test {
bool enroll_pcm(const std::string &name, const int16_t *pcm, size_t n, std::string *msg);
bool identify_pcm(const int16_t *pcm, size_t n, std::string *out, float *top1, float *margin);
}  // namespace test

}  // namespace voiceprint

#endif  // X1VA_VOICEPRINT_H
