// xz_vad.h —— 厂家 VAD（libvad_api.so）封装
//
// 来源：x1_reverse/vad/x1vad.c（反编译 libagspeech.so 的 ALIVAD 类 + 两代真机实测）
// 报告：x1_report/专题_VAD接口与两版对比.md
//
// 调用序列（少传参数会把进程打崩，见报告 §6）：
//   dlopen → vad_new(model) → vad_start(h, ctx, cb) → vad_setting(h, json)
//   → vad_feed(h, pcm, bytes) → vad_reset / vad_stop / vad_delete
//
// 输入是**单声道 16k S16**（波束 + AEC 之后那一路），不是 6 麦原始通道。
// 实测延迟：语音起点后约 220ms 报 1，结束后约 300ms 报 0（RightMargin=200）。
#pragma once

#include <cstdint>
#include <string>

namespace xz_vad {

// 加载库与模型并建实例。失败返回 false（调用方降级，不影响其它功能）。
bool init(const std::string &lib_path, const std::string &model_path);

bool ready();

// 喂一帧单声道 16k S16。samples 是样本数（内部按字节数传给库）。
void feed(const int16_t *pcm, int samples);

// 清内部状态（换说话人 / 新一轮聆听开始时调）
void reset();

// 最近一次回调：0=非语音 1=语音 -1=还没出过状态
int state();

void close();

}  // namespace xz_vad
