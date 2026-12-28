// xz_activate_voice.h —— 激活码语音播报
//
// 场景：天猫精灵 X1 没有屏幕，官方 OTA 返回的 6 位 activation.code 无法显示。
// 主路径是"播出来"，网页(8080)与日志作为兜底。
//
// 播放策略（用户 2026-11-25 确认）：
//   - 每轮："激活码" + 6 位数字，数字间 300ms
//   - play_round()只播放一轮；核心仅在待激活期间命中唤醒时调用一次，
//     不再自动循环；Web/日志始终保留激活码
//   - 每轮都带"激活码"三个字（用户可能中途才拿起手机）
//   - 数字读"一"不读"幺"
//   - 静音键只把音量压到 0，不清队列（音频照常走，解除后接上）
//
// 实现：init() 一次性把 12 个 wav 解码进内存；play_round() 把整轮拼成一个
// PCM 缓冲后一次 push 到 Voice 路（Voice 容量 8s，一轮约 5.3s，放得下）。
#pragma once

#include <string>

namespace xz_activate_voice {

// 预加载 <dir>/{act_code,d0..d9,act_done}.wav。
// 返回 false 表示素材不完整（缺引导语/成功音算可用但会少播；
// 缺任意一个数字则判定不可用），调用方应退回"页面 + 日志"。
bool init(const std::string &dir);

// 素材是否可用（init 成功）
bool ready();

// 把一轮播报整体推入 Voice 队列。
// code 必须是 6 位纯数字；否则返回 false，不逐位乱读（防御官方返回字母码）。
bool play_round(const std::string &code);

// 绑定成功：打断当前轮，播"绑定成功"。
bool play_done();

// 打断并清空 Voice 路（退出时用）
void stop();

// 最近一轮的标称时长（ms），不含轮间 gap。调用方用它算下一轮时间。
int round_ms();

}  // namespace xz_activate_voice
