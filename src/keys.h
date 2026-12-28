// keys.h —— 叮咚 mini2 双输入设备实体按键
//
// 叮咚与 X1 的键码/设备分工不同（旧机真机实测；报告 §39.2 keytest 四键学习
// 与 2026-12-21 新机人工复核一致）：
//   /dev/input/event0  mtk-kpd   115=音量+，113/114=音量-，均只响应按下沿
//   /dev/input/event1  gpio-keys 237=唤醒键（发起/打断会话），249=静音/睡眠键
// 注意：旧 esphome_sat 曾把 237 当麦克风静音、249 当播放禁用，属于错配；
// 用户 2026-12-21 指出"按唤醒键亮红灯"后按真机事实纠正，不再沿用旧错映射。
// 两路都只上报 value==1；长按自动重复(value==2)与松开(value==0)一律忽略，
// 避免 249 长按触发原厂恢复出厂或音量无限连跳。
//
// 本模块只负责读内核输入并返回原始键码；业务动作在 main_xz.cpp。
#pragma once

#include <cstdint>
#include <functional>

namespace keys {

enum : uint16_t {
  kVolumeUp = 115,
  kVolumeDown = 113,
  kVolumeDownAlt = 114,
  kWake = 237,   // 物理唤醒键：触发会话，不改变静音状态
  kMute = 249,   // 物理静音/睡眠键：本地静音切换，红灯
};

using Callback = std::function<void(uint16_t code, bool pressed)>;

// 同时监听 event0 + event1；pressed=true 只表示按下沿。
bool start(Callback cb);
void stop();

}  // namespace keys
