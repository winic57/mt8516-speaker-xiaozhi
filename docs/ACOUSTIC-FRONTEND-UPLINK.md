# 唤醒后上行声学前端：AEC实时统计、调度优化与DOA安全回退（2026-12-26 20:38–20:56）

范围：只改我们自己的唤醒后上行链路；原厂唤醒引擎/模型/库不动，不切当前对话模式，不启用实验打断。

## 1. 阶段一：AEC分窗口统计 + NEON窗口能量

### 代码

- `xz_aec.cpp`：`LinearAec::process_block`每个8ms块、128样本计算512抽头窗口能量，原为标量约65K乘加/块。ARM NEON改为与回声估计相同的4路FMA点积，保留标量回退。NLMS步长、`e2`归一化下限、双工冻结、复位/限幅保护未改。
- `xz_aec.h/cpp`：每块实际耗时记录到原子统计窗口：块数、总和/平均、最大、>4ms/>6ms/>8ms块数、NN成功次数/参考静音跳过次数/推理失败次数。P95用250us分桶上界估计，不是精确微秒值。
- `xz_session.h/cpp`：5秒心跳取走窗口统计并输出完整指标；状态快照用只读peek，不偷走心跳统计。
- `xz_report.cpp`：`device.aec`新增`blocks,avg_us,p95_us,max_us,over4ms,over6ms,over8ms,nn_runs,nn_skips,nn_fail`，原有`erle_db,resets,uplink_frames`保留。

### 复核

- 无新锁、堆分配或实时日志；每块仅原子计数和一次CAS最大更新。
- 浮点归约顺序有微小差异，但仅影响归一化分母，下限`1e-2`保留；ARM构建成功。
- **局限**：阶段一之前没有逐块统计，NEON相对旧标量实现没有单独的A/B数字；首次真机基线已经包含NEON优化。不能把后面RT调度的全部收益归给NEON。

## 2. 阶段一真实基线（核心0.12.3，`rt_encode=0`）

设备保留`vad_vendor=1,aec=1,full_duplex=1,interrupt_voice=0,interrupt_vad=0`。用户真实喊“小智小智”，真实TTS长回答/多轮对话，非合成注入。

采集窗口：20:43:37–20:44:58，15个处理窗口共9443块。完整日志在ignored `artifacts/raw/aec-stage1-real-core.log`。

| 指标 | 基线 |
|---|---:|
| 加权平均块耗时 | 2579 us |
| 单块最大 | 24010 us |
| 各窗P95上界最大值 | 14499 us |
| >4ms块 | 1006 |
| >6ms块 | 884 |
| >8ms块 | 767 |
| NN成功/跳过/失败 | 5333 / 4110 / 0 |
| 复位/限幅 | 0 / 0 |
| 上行帧 | 重负载窗约79–85帧/5秒 |

结论：瓶颈不是空窗线性部分（全跳NN窗平均约255–283us），而是重负载时DTLN推理与调度抢占；旧日志只打印最后一块严重低估了风险。

## 3. 阶段二：编码线程实时调度A/B

设备配置备份`/data/xiaozhi/xiaozhi.conf.bak-pre-rtenc`，仅把`rt_encode: 0→60`，重启后无`SCHED_FIFO失败`警告。算法/模型不变，保持同一统计口径。

真机A/B：20:47:57–20:48:37，8个窗口共4823块。日志ignored `artifacts/raw/aec-stage2-rtenc-real-core.log`。

| 指标 | 基线rt=0 | RT60 | 变化 |
|---|---:|---:|---:|
| 加权平均块耗时 | 2579 us | 1232 us | -52.2% |
| 单块最大 | 24010 us | 8998 us | -62.5% |
| 各窗P95上界最大值 | 14499 us | ≤2999 us | 明显收敛 |
| >4ms块 | 1006 | 1 | 极显著减少 |
| >6ms块 | 884 | 1 | 极显著减少 |
| >8ms块 | 767 | 1 | 剩1个约9ms离群 |
| NN成功/跳过/失败 | 5333/4110/0 | 1980/2843/0 | 无推理失败 |

说明：不同窗口下行/说话时长不同，属于真实连续对话A/B而非受控实验室基准。重负载纯播放倾向窗ERLE约27.1–30.9dB；低ERLE窗（约8–14dB）包含近端说话或回声阶段，不能简单当AEC退化。

残余问题：RT60本轮出现2次`线性滤波器发散，已复位`安全保护，一次TTS起始小信号瞬态、一次会话重连/切换附近；此后自动旁路/复位恢复，未崩溃、未推理失败。调度优化解决实时尖峰，不等于线性发散保护已根治。

## 4. 阶段三：DOA有效性、全向回退与BeamSum验证

### 代码

- `WakeEvent`新增`doa_valid`。`wake_vendor.cpp`仅在JSON含有限数值且在[-180,360]时置true，负角/360归一到[0,360)；缺失、NaN、inf、越界不再默默当0°。厂商原始日志仅在非法时加`(invalid)`，真实引擎库不改。
- `dsp::normalize_doa`统一解析/上行路由；`xz_session`真实小智唤醒与ESPHome路由都只接受有效DOA，记录`valid`与最终`beam`。无效DOA时若已有上一有效值则沿用，否则保留哨兵让`BeamSum`走6麦等权全向平均；不会用默认0°做定向。
- 物理唤醒键/Web后端无真实引擎DOA，仍用既有`doa_fallback`，但先做合法性校验并标记`doa_valid`。
- `BeamSum`有效角行为不变；仅新增非法角度的6麦等权平均回退。没有宣称新增MVDR/GSC或连续DOA tracker。

### 回归

- 主机合成声源测试`tools/dsp_frontend_test.cpp`：15项检查全PASS（g++ -std=c++17 -O2 -Wall -Wextra，ARM交叉构建同时通过）。
- 源角度90°、1500Hz、8块稳态后输出RMS：正确DOA 10997.6，错误DOA180°为6239.0，非法DOA全向回退为8711.1；正确方向明显更高，全向输出逐样本等于6麦平均。
- DOA解析测试：232.5/0保持；-22.5→337.5；360→0；NaN/inf/-200/400拒绝；JSON缺DOA或`nan`均`doa_valid=false`；真实格式负角解析为有效并归一。
- 真机真实唤醒：`[wake] *** xiao zhi xiao zhi score=0.365 DOA=217.5 idx=5 recheck=2`；核心`route: word=xiao zhi xiao zhi -> xiaozhi`、`wake: word=... doa=217.5 valid=1 beam=218`，证明真实有效DOA仍正常进入上行BeamSum。

### 阶段三最终真机回归（核心0.12.4-dingdong.1，RT60）

20:54:31–20:55:13真实唤醒、长TTS、多轮说话/退出。7个处理窗口共4238块。ignored `artifacts/raw/aec-stage3-final-core.log`、`aec-stage3-final-stdout.log`。

| 指标 | 最终RT60回归 |
|---|---:|
| 加权平均块耗时 | 1503 us |
| 单块最大 | 8497 us |
| 各窗P95上界最大值 | ≤2999 us |
| >4ms/>6ms/>8ms块 | 3 / 1 / 1 |
| NN成功/跳过/失败 | 2212 / 2026 / 0 |
| 复位/限幅 | 1 / 0 |

真实功能：VAD `vad=1`开口3次（rms388/385/60），STT含“明天的天气怎么样呀？”“啊哈，那我明天想骑自行车出门怎么办呀？”“好吧，我知道了。”等，TTS正常，最终退出词后回idle。声纹增量52次暂定均`测试1`，最终`识别: 测试1 (top1=0.90 margin=0.90 frames=542)`。最终状态idle、vol52、未静音、speaker测试1、1成员、HA connected/subscribed、Sendspin connected、AirPlay active=true/autostart=true。

## 5. 总结与未完成边界

- 已完成并真机验证：AEC可观测性、NEON窗口能量优化、RT60调度A/B、DOA有效性与非法回退、合成波束回归、最终真实对话回归。
- 真实收益主要来自RT调度：重负载平均耗时约减半，最坏>8ms块从数百降为每轮1个，推理失败0，上行/唤醒/VAD/声纹/媒体接口均正常。
- 残余：DTLN仍是主要算力；TTS起始/会话切换时线性AEC仍可能触发发散保护复位，需后续专门改进DTD/瞬态保护并做离线录音回归。不能宣称强噪声双讲或零复位。
- 未实现且不在本次结果中：GCC-PHAT在线DOA细化/连续tracker、MVDR/GSC、神经目标语音分离、CAM++/wq2012 pVAD。它们需要真实多方向录音/模型后才能验证收益。
- 最终核心`0.12.4-dingdong.1`，stripped 2,372,808B，SHA-256 `BCD32F2210DE7F86F267E267A5917EB976871A7F2AC54C0D640701A8DFE5F245`；设备配置已持久化RT60，可用备份恢复rt=0，代码路径回退为Git提交前版本。
