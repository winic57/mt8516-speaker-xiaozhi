# 声学校准移植与真机实测（2026-12-26 21:13–21:18）

## 来源与范围

- 只读上游：`<upstream-x1>\x1-voice-assistant` v0.9.0/v0.9.1，前端实现提交`c26d586`，`src/acoustic_calib.{h,cpp}`与`docs/35-语音前端实施记录.md`。
- 叮咚此前已有AEC/VAD/声纹，但漏移植声学校准。本轮补齐：播放已知扫频、采原始8ch、分析麦克风阵列与ch7回采、原子写JSON、Web与HA入口。
- **只测量、落盘和展示，不自动改BeamSum权重、DOA或AEC系数**；上游也尚未把结果接入波束。不改厂商唤醒引擎、不切对话模式、不碰分区。

## 实现

### 核心模块

- `src/acoustic_calib.{h,cpp}`：算法来自上游，文件名/配置路径适配叮咚；主要数据流不变：
  1. Session串行消费Web/HA请求，仅`state==Idle`、未静音、ESPHome idle、DLNA/Sendspin/AirPlay未播放、Voice播放队列空、声纹不忙时开始。
  2. `begin()`置采集中并返回2秒200Hz→4kHz扫频（32000帧、幅值9000、S16 16k mono），由`audio_out::push_s16_mono_16k(Src::Voice)`播放。
  3. 采集线程每20ms把**未经BeamSum/AEC的原始8ch S16**直接喂校准模块；采满56000帧（3.5秒）交独立worker分析。校准期间厂商唤醒引擎只收等长静音，防扫频误唤醒；采集结束/取消/超时自动恢复真实音频。
  4. 采集期间收到静音、外部会话/媒体播放介入则取消本次；8秒无采集超时失败；分析worker不阻塞音频主循环。
- 分析指标：有效ch7能量块（20ms RMS>120）、6麦RMS/相对中位数dB/削顶数、6麦两两Pearson相关、ch1..5相对ch0整数时延（±8样本）、ch7相对已知扫频的0..4000样本回采延时和归一化相关。
- 移植时修正相关方差分母使用实际降采样样本数、负方差钳位0；纯分析函数与全局线程/文件解耦，便于主机回归。
- 输出`/data/xiaozhi/acoustic_calib.json`：先写`.tmp`、flush/fsync、rename原子替换；设备实测365B、权限0644，均在`/data`，无原始音频落盘。
- 结果状态放内存快照供Web/HA读取；重启后需重测显示本次运行结果，磁盘JSON保留上次测量。

### 配置（持久化于设备`/data/xiaozhi/xiaozhi.conf`）

```ini
acoustic_calib=1
acoustic_calib_file=/data/xiaozhi/acoustic_calib.json
```

配置备份`/data/xiaozhi/xiaozhi.conf.bak-pre-calib`；代码默认`acoustic_calib=0`，未启用不创建线程。

### 控制与展示

- Web：新卡片“声学校准（本机测量）”，按钮“开始声学校准”，显示状态、6麦RMS/相对dB/时延/削波/相关、ch7回延与相关、分析帧/有效块。
- Web API：`POST /api/calibrate`，`action=start`（或空）；WebUI通过`/api/report`响应下发`cmd.calibrate=1`，核心`xz_report::apply_command`只调用`acoustic_calib::request()`，真正音频操作由Session主循环串行执行。上报接收上限从4096提至8192。
- HA：可选button key22 `acoustic_calibrate`“声学校准”、text_sensor key48 `acoustic_calib_status`“校准状态”，仅模块启用时注册；按钮只置请求，拒绝/进度/结果文本由核心更新。声纹/当前说话人等既有实体不变。
- 状态同时进`/api/status`的`device.calib`，字段：enabled,busy,has_result,status,frames,active_blocks,corr_min,corr_max,ref_delay_samples,ref_delay_ms,ref_corr,mic_rms[6],mic_rel_db[6],mic_lag[6],clip[6]。

## 复核与主机回归

- ARM核心/WebUI构建无warning/error；Node `--check app.js`通过；`tools/acoustic_calib_test.cpp`合成8ch回归全PASS：
  - 注入麦克风增益[1,0.9,0.8,1.1,1.2,0.95]、整数时延[0,1,2,-1,0,3]、ch7延迟2638样本的扫频回采。
  - 分析恢复全部5个非零麦间时延、相对增益、有效扫频块101、回环2638样本=164.875ms、相关>0.99、无虚假削波；过短输入拒绝。
- 设备冷启动：核心/WebUI版本更新，`calib: 声学校准已启用（输出 /data/xiaozhi/acoustic_calib.json）`、HA/声纹/独立UBM正常、`device.calib.enabled=true,status=未校准`。

## 真机实测（用户授权，设备真实外放与ch7回采）

通过与Web卡片相同的`POST /api/calibrate action=start`触发两次，设备均真实播放2秒扫频并采集：

| 指标 | 第1次 | 第2次 |
|---|---:|---:|
| frames / active_blocks | 56000 / 101 | 56000 / 101 |
| ref_delay_samples / ms | 2827 / 176.69 | 2686 / 167.88 |
| ref_corr | 0.9911 | 0.9990 |
| 6麦相关 min~max | 0.8328~0.9723 | 0.8395~0.9742 |
| mic_rms CH0..5 | 1192.2,1160.6,1166.0,803.6,1283.7,1333.0 | 1140.6,1109.5,1114.0,768.0,1228.1,1275.1 |
| mic_rel_db CH0..5 | 0,-0.23,-0.19,-3.43,+0.64,+0.97 | 0,-0.24,-0.20,-3.43,+0.64,+0.97 |
| clip各通道 | 全0 | 全0 |
| mic_lag CH1..5 | 全0 | 全0 |

- 两次约4秒分析完成；状态`校准完成`与`/data/xiaozhi/acoustic_calib.json`一致，第二次原子覆盖第一次；`device.calib`与日志同值。设备日志见ignored `artifacts/raw/calib-real-core.log`、`calib-real-stdout.log`，落盘JSON备份`artifacts/raw/acoustic_calib-device.json`。
- 可重复结论：CH3比6麦中位数稳定低约3.43dB，其余通道偏差小且两次一致；相关与无削波稳定；回环相关高。整数`mic_lag`全0符合72mm孔径（16k最大约1.7样本）与上游现象，**不能据此断言麦间无分数时延或方向已校准**。
- 回环绝对延时两次相差141样本≈8.8ms，约5%波动；该值是“扫频入队→播放缓冲/调度→ch7回采”端到端相对延时，不是固定声学传播时间，不能直接写死为AEC固定补偿。
- 校准期间日志无厂商唤醒误触发；两次完成后真实喊“小智小智”得到`score=0.333 DOA=237.5 idx=5 recheck=2`，核心/HA真实多轮STT/TTS正常、声纹仍上报`测试1`。最终设备idle、音量52、未静音、HA connected/subscribed、Sendspin在线、AirPlay active/autostart、独立UBM声纹就绪；`/data`可用空间约2.2MiB量级，校准文件仅365B。

## 产物与边界

- 核心`0.12.5-dingdong.1`，stripped 2,392,456B，SHA-256 `C71488201D27CA32DF9FCB2B20D6CBDB29A121BA651CF401CB296BF8878E2CAE`。
- WebUI`0.2.5-dingdong.1`，stripped 305,064B，SHA-256 `E5047A0AF1D6AB44A5BC33736EAA67B11FE1C50F92E4CAA3D13C6B1CDA454AE8`。
- 未做：把校准增益/分数时延反馈进BeamSum、方向零点/DOA修正、AEC延时重调。需要更多可重复测量及离线验证，不能凭本轮就直接改波束。
