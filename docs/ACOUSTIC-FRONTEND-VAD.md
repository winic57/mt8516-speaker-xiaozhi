# 声学前端进展：厂商LSTM VAD真机启用（2026-12-26 20:21–20:23）

## 本次改动

此前叮咚只部署唤醒库/模型与AEC模型，`/data/xiaozhi/vendor`没有VAD库/模型，配置`vad_vendor=0`。从只读参考工件`<upstream-x1>\x1-voice-assistant\build\poc\vendor`取得并部署：

| 文件 | 大小 | MD5 |
|---|---:|---|
| `/data/xiaozhi/vendor/libvad_api.so` | 791,240 B | `0D019799CE2D68B43B40BBF4708EB320` |
| `/data/xiaozhi/vendor/vad_lstm_2020_0110.bin` | 147,691 B | `FFB8EC29C64242FD8CCD2F02A68B3533` |

配置备份`/data/xiaozhi/xiaozhi.conf.bak-pre-vadv`，只改：

```ini
vad_vendor=1
vad_lib=/data/xiaozhi/vendor/libvad_api.so
vad_model=/data/xiaozhi/vendor/vad_lstm_2020_0110.bin
```

保持`interrupt_vad=0,interrupt_voice=0,aec=1,server_aec=0,full_duplex=1`。没有源码改动；这是启用并验收已有可选前端模块，不是pVAD，也不是神经目标分离。`/data`可用由约2768KiB降至约2288KiB（两文件约0.9MB），仍在门禁内。

## 接入位置与作用

`xz_session::encode_loop`：`BeamSum → HighPass → DTLN/NLMS AEC（ch7回采）→ mono16k/S16 → xz_vad::feed`。VAD看的是AEC后的单声道上行，不是6麦裸通道；它只判断“是否有人开口”，用于`spoken_`置位、避免用户长句被本地`nospeech=8000ms`计时误掐断。句子何时结束仍由服务端STT/VAD决定，未启用本地打断或丢弃帧。

## 真机验证

- 整机重启后核心日志`vad: 已启用（/data/xiaozhi/vendor/vad_lstm_2020_0110.bin）`；独立UBM声纹`就绪：1人`，AirPlay自启`active=true,autostart=true`，核心/WebUI/HA/Sendspin在线。
- 用户真人正常语音完成一整轮连续对话。真实唤醒：`[wake] *** xiao zhi xiao zhi score=0.518 DOA=232.5 idx=5 recheck=2`。
- 真实VAD开口检测4次：`vad=1 rms=319/166/386/311`，分别对应多轮真人说话。STT包括“你好。”“平安过得不太好呗。”“还是写小智的程序，写的我很抑郁。”以及退出词“不说了，再见吧。”→TTS“拜拜～”，会话正常回idle。长句没有被本地8秒计时误结束，没有误触发打断。
- 这轮增量声纹39次暂定均`测试1`（本次真实对话中未出现unknown）；最终`识别: 测试1 (top1=0.43 margin=0.43 frames=1368)`。当前仍仅1个真实成员，不构成多成员准确率。
- 真机`aec[listening]/aec[speaking]`本轮8个周期样本：单块403–6570us，ERLE最高30.9dB，复位1次（首段warmup ERLE0），限幅0。大多数聆听块约403us≈5%实时；重负载TTS段出现5588us≈69%、6570us≈82%实时及ERLE5.5/12.3/13.7dB的差窗口，同时上行仍约83–85帧/周期、对话未断。结论：AEC/VAD链路真实工作，但最坏实时余量与部分段回声抑制仍不足，不能把当前状态宣传成稳定强噪声双讲，也不能马上启用本地打断。

## 下一步声学前端重点

1. 为AEC增加更细的实时统计/降载选项，定位6570us尖峰来自线性NLMS、DTLN还是与VAD/声纹worker争用；优先保证聆听实时余量。
2. 本地VAD先保持presence模式观测，统计纯静音/播放回声误报与开口延迟；标定后再讨论`interrupt_vad`或端点，不直接打开。
3. 方案27 pVAD、MVDR/GSC、连续DOA tracker仍缺模型/实现，继续保持未完成。
