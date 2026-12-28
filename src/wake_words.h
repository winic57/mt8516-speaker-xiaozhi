// wake_words.h —— 自定义唤醒词的词表加载、音节校验、拼音匹配
//
// 设计要点（详见 docs/23-自定义唤醒词方案.md）：
//   1. 配置文件 /data/x1va/wake_words.conf 属**程序本体**，随版本发布、部署/升级时
//      整体覆盖，保证所有设备逐字节一致（与 x1va.conf 同等对待）。
//      用户要自定义就自己改，升级会被覆盖回出厂值 —— 这是有意的。
//   2. 音节必须在引擎的 409 个白名单内 —— 表外音节会让引擎 SIGSEGV（实测 exit=139）
//   3. 任何配置错误都只跳过该行/该词，绝不崩溃；最坏情况回退内置默认
//   4. 指令词（声音大一点/播放暂停…）**不在本模块**，它们与 classify_shortcut 的
//      字符串匹配逻辑强绑定，写死在 main.cpp
#ifndef X1VA_WAKE_WORDS_H
#define X1VA_WAKE_WORDS_H

#include <cstddef>
#include <string>
#include <vector>

namespace wake_words {

// 引擎能接受的最大词数（含 main.cpp 里的指令词时的上限由调用方把握）
constexpr size_t kMaxWords = 8;

struct Entry {
  std::string name;    // 中文显示名（HA 下拉里显示这一列）
  std::string pinyin;  // 引擎用拼音，可含 | 变体，如 "tian|ting mao"
  float thresh = 0.45f;
};

struct LoadResult {
  std::vector<Entry> words;   // **保证非空**（失败时是内置默认）
  bool file_missing = false;  // 文件不存在 → 调用方应生成默认文件
  bool used_fallback = false; // 配置不可用，已回退默认
  std::vector<std::string> notes;  // 逐条说明，调用方按行打成日志
};

// 内置默认唤醒词（6 个）
const std::vector<Entry> &defaults();

// 按音节数给建议阈值：3→0.25，4→0.30，≥5→0.35；原厂词由配置自己给 0.45
float thresh_for_syllables(size_t n);

// 音节是否在 409 白名单内
bool valid_syllable(const std::string &s);

// 校验整串拼音（空格分音节，| 分同位置变体）
// 不合法时把首个非法音节写进 *bad（可为 nullptr）
bool valid_pinyin(const std::string &py, std::string *bad);

// 归一化：每个位置取第一个变体，"tian|ting mao" → "tian mao"
// 用于生成 HA 的唤醒词 id（引擎回调实测是标准化串）
std::string normalize(const std::string &py);

// 两个拼音串是否可能指同一个词：逐位置求变体交集，全部位置有交集才算匹配。
// 这样无论引擎回调的是标准串还是某个变体串，都能认出来。
bool phrase_match(const std::string &a, const std::string &b);

// 从文件加载（CSV：中文名,拼音,阈值）
LoadResult load(const std::string &path);

// 生成默认配置文件内容（首次部署时写盘用）
std::string render_default_file();

}  // namespace wake_words

#endif  // X1VA_WAKE_WORDS_H
