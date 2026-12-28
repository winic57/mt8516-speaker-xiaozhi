// led.h —— 叮咚 mini2 12 颗灯环控制（/dev/leds_control）
//
// 硬件协议来自叮咚逆向报告 §33/§35，并在旧机真机验证：
//   - 写 84 字节帧：头 `7f 02 02 00`，偏移 12 起 36 字节为 step0（12 通道 × B,G,R），
//     偏移 48 起 36 字节为 step1（常亮时复制 step0，避免只闪一下）。
//   - 全灭写 48 字节帧：头为 `23 01 01 00`，其余全 0。
//   - 逻辑灯序 CHAIN={3,4,5,6,7,8,9,10,11,0,1,2}；组内字节序是 B,G,R。
//   - 驱动 write 成功返回 0（不是写入字节数），只能把负返回值当失败。
//
// X1 的 led_policy / xz_session / xz_mcp 仍调用同一组语义函数；叮咚没有 X1 的
// 独立顶灯 PWM，因此 top_* 保留为无硬件副作用的成功桩。
#pragma once

#include <cstdint>

namespace led {

bool init();
bool ready();

bool set_rgb(int r, int g, int b);  // 全环纯色 0..255
bool off();
bool bars(int n, int r, int g, int b);  // 按叮咚原厂顺序亮 n 颗（0..12）
// 每颗灯独立 RGB（逻辑顺序0..11，每项R,G,B），用于彩虹等自定义灯效。
bool set_colors(const unsigned char rgb[12][3]);

bool breathe(int r, int g, int b, int phase);
bool spin(int r, int g, int b, int phase);

// 叮咚无独立顶灯：保留 X1 接口供 led_policy 调用，不写任何 sysfs。
bool top_white(int level = 10);
bool top_red(int level = 10);
bool top_off();
bool top_mix(int red_level, int white_level);

bool idle();     // 灭
bool listen();   // 蓝：正在听
bool think();    // 青：等待回复
bool speak();    // 绿：播报/播放中
bool mute();     // 红：麦克风静音
bool error();    // 橙：出错

}  // namespace led
