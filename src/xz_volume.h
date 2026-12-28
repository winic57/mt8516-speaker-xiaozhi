// xz_volume.h —— 设备音量 / 本地静音（叮咚 mini2 实现）
//
// 叮咚的硬件 mixer 没有可用的音量控件；原厂音量是播放端软件增益。因此本模块
// 不再调用 X1 的 `amixer numid=14`，而是用 audio_bus 的独立设备主音量层
// （与 duck、MA/DLNA 投放端音量相乘，互不覆盖）。
//
// 逻辑沿用 X1：
//   - 本地静音（叮咚 249 静音/睡眠键）期间不唤醒、不监听、无播放；
//     正在对话由 main 调 Session::end_for_mute() 立即结束。
//   - 静音期间按音量键只改数值，不解除静音。
//   - 本地静音由 audio_out::set_mic_muted 承担。
//
// 叮咚界面适配：
//   - 对外仍是 X1 的 0..100 百分比 API（MCP / 配置 / 状态上报不变）。
//   - 实际输出走叮咚原厂 12 档曲线 {1,2,4,8,16,24,30,40,52,68,75,100}；
//     set(pct) 吸附到最近档位，get() 返回实际生效的曲线百分比。
//   - 物理音量键按档位步进：step(+1) / step(-1)。
//
// ★ init() 必须在 audio_out::start() 之后调用：start() 会重置 audio_bus 的增益。
#pragma once

namespace xz_volume {

// 叮咚原厂 12 档曲线（见 DINGDONG_按键与音量LED分析报告 §36）。
constexpr int kLevelCount = 12;
extern const int kCurve[kLevelCount];

bool init(int initial);
bool set(int v);              // 0..100，吸附到最近的原厂档位
int get();                    // 当前档位实际生效的百分比
int step(int delta_levels);   // 物理按键：按档位增减，返回新的实际百分比
int level();                  // 当前档位 0..11
int level_for_pct(int pct);   // 百分比 → 最近档位

bool set_mute(bool m);        // 本地静音（249；不唤醒、不监听、不出声）
bool muted();

// 重新施加当前音量/静音状态（audio_out 重启后调用）。
void reapply();

}  // namespace xz_volume
