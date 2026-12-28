// xz_aec.h —— DTLN-aec 回声消除（两级模型，TFLM）
//
// 位置：采集链 BeamSum → HighPass → 【AEC】 → Opus
// 参考：第 7 通道（播放回采），与回声反相，实测时延 8-13 样本。
//
// 实现要点（都有实测依据，别随意改）：
//   1. 512 点帧、128 移位、rfft 取 257 bin，与官方 run_aec.py 一致；
//   2. 两级模型之间用 irfft(mic_fft * mask)，重叠相加；
//   3. 算法延迟 384 样本（512-128），输出用 FIFO 对齐；
//   4. LSTM 状态是"输入张量→输出张量"，每帧必须回灌，否则 ERLE 从 27 掉到 9。
//
// 实测（002 / MT8167 A35）：5.93 ms 每 8ms 块（74% 实时），ERLE 26.9 dB。
#pragma once

#include <cstddef>
#include <cstdint>

namespace aec {

// 加载两个模型文件；任一失败返回 false 并保持 disabled 状态。
bool init(const char *model1_path, const char *model2_path);
bool ready();

// 就地处理：mic 为单声道 16k，ref 为播放参考（同长度）。
// 长度任意；内部按 128 样本一块处理，跨调用保持状态。
void process(int16_t *mic, const int16_t *ref, size_t n);

// 统计：最近一次处理耗时（us），供日志观察
long last_block_us();

// 冷启动中（播放开始后 2 秒内，AEC 输出为旁路原始信号）
bool warming_up();

// 取最近一段的实测 ERLE（dB）并清零统计
float take_erle_db();

// 取最近一段的双讲 SIR 估算（dB）并清零
float take_sir_db();

// 最近一个 128 样本块的近端语音判据 ratio = ypow/(ypow+epow)。
// 纯回声收敛后接近 1，近端说话时显著下降；-1 表示本块无效（冷启动/参考能量不足）。
// 注意：这是"块级瞬时值"，单个值不可靠，调用方应做多帧统计。
float last_near_ratio();

// 取走自上次调用以来的滤波器复位次数 / 权重限幅次数（诊断用，取后清零）。
// 复位次数是"参数在真实语音上是否稳定"的直接指标。
int take_reset_count();
int take_clamp_count();

// 只读版本（不清零），供 /api/status 这类旁路观测使用。
// 不能用 take_*：那会把 5 秒心跳的统计偷走，日志里的 ERLE 会变成 0。
float peek_erle_db();
int peek_reset_count();
int peek_clamp_count();

// 每块（128样本/8ms）耗时与NN调用统计。encode线程写，日志/状态旁路只读。
// P95为250us分桶上界的保守估计；大于等于16ms的样本落入溢出桶，用max_us兜底。
struct BlockStats {
  uint64_t blocks = 0;
  uint64_t avg_us = 0;
  uint64_t max_us = 0;
  uint64_t p95_us = 0;
  uint64_t over4ms = 0;
  uint64_t over6ms = 0;
  uint64_t over8ms = 0;
  uint64_t nn_runs = 0;
  uint64_t nn_skips = 0;
  uint64_t nn_fail = 0;
};
BlockStats take_block_stats();  // 取走并清零当前窗口
BlockStats peek_block_stats();  // 只读不清零

}  // namespace aec
