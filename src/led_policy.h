// led_policy.h —— 灯环的单一决策入口
//
// 为什么需要这一层：灯有两个互相独立的输入
//   1) 会话状态（idle/connecting/listening/speaking/error）
//   2) 静音状态（用户按静音键，可能发生在激活阶段——那时还没有 Session 实例）
// 如果两处各写一套 led::xxx()，就会出现"按了静音不出红灯"或"状态变化把静音灯覆盖掉"。
// 所以统一走这里：先记模式，再按"静音优先"决定最终颜色。
//
// 灯语义（用户 2026-11-25 确认）：
//   idle        全灭      —— 待机就是灭，不亮呼吸灯
//   connecting  青
//   listening   蓝常亮    —— 正在收音上传
//   speaking    绿常亮
//   error       橙
//   muted       红常亮    —— 覆盖以上所有状态；解除后立即恢复当时的模式
//
// X1 顶灯接口保留供策略层共用；叮咚后端没有独立顶灯，top_* 为无硬件操作桩。
#pragma once

#include <cstdint>
#include <string>

namespace led_policy {

enum class Mode {
  Idle = 0,
  Connecting,
  Listening,
  Speaking,
  Error,
};

// 待机灯效：只替代 Idle 的全灭；静音红灯和 Connecting/Listening/Speaking/Error
// 始终优先，语音结束回 Idle 后自动恢复所选灯效。
enum class Effect {
  Auto = 0,   // 跟随语音状态，待机全灭（原行为）
  Solid,      // 常亮
  Breathe,    // 呼吸
  Spin,       // 旋转流光
  Rainbow,    // 12颗环形彩虹旋转
};

struct Status {
  Effect effect = Effect::Auto;
  int r = 0, g = 0, b = 0;
  int brightness = 80;
  bool visible = false;  // 当前是否正在显示待机灯效
};

// 可选持久化路径；在主线程首次 set_mode 前调用，加载上次保存的待机灯效。
void init(const std::string &path);

// 设置并持久化待机灯效。硬件写失败返回 false；参数会自动夹到合法范围。
bool set_effect(Effect effect, int r, int g, int b, int brightness);
Status status();
const char *effect_name(Effect e);
bool parse_effect(const std::string &name, Effect *out);

// 记录当前会话模式并按优先级上色（静音优先）。
void set_mode(Mode m);

// 音量条：临时覆盖 2 秒（level 0..100 → 12 颗按比例点亮）。
// 静音期间不显示（保持红），因为红灯的语义比音量更重要。
void show_volume(int level);

// 由主循环周期调用（Session::run / 激活循环）：音量条到期后恢复状态色。
// 只在到期时做一次绘制，平时是纯判断。
void tick();

// 只按"当前模式 + 当前静音状态"重新上色。按键改音量/静音后调用。
void refresh();

// 当前模式（调试/日志用）
Mode mode();

}  // namespace led_policy
