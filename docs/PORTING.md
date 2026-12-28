# 移植说明（X1 → 叮咚 mini2）

## 1. 任务边界

- 只读上游：`<upstream-x1>\x1-xiaozhi`、`<upstream-x1>\x1-webui`。不修改、不在其中运行构建或部署。
- 设备：rootfs 只读且受 SBC 保护，不改固件、uboot、分区表、systemd 原文件。持久化仅 `/data`，临时日志/测试资产在 `/tmp`。
- 新工作区：`<repo>` 独立 Git；每次导入的 X1 源码/资产是一个基线提交，之后所有改动可追踪。

## 2. 保留的整体功能

小智核心（官方 OTA/激活、WebSocket v1/v2/v3、Opus、连续对话、MCP minimal、激活码语音）、
DTLN AEC/全双工、DLNA/DMR（WAV/MP3/AAC/FLAC）、Sendspin listen、配套 WebUI 全部保留在同一份
叮咚构建里；没有裁剪成只能聊天的子集。首版仅做硬件接口适配，后续 Switch/MA 状态来自同一总线。

## 3. 接口替换表

| 子系统 | X1 原实现 | 叮咚实现（本仓库） |
|---|---|---|
| 启动 | X1 systemd/守护脚本，`x1va` 等 | `/data/dingdong/factory/uart`（从新机 V9 改）+ `/data/xiaozhi/boot_init.sh`（旧叮咚 V13 序列） |
| 采集/播放 | `hw:0,1` S32/16k/8ch，`hw:0,0` S32/44.1k/2ch | 原样复用 `alsa_io/audio_out`；新机实测音频、AEC 参考、DLNA、TTS 均工作 |
| 功放初始化 | X1 自己方式 | `boot_init`：停 appmainprog → accdet → `ppccli` 复位/设 speaker（带超时强杀）→ 音量/路由 → 7/7 读回校验 |
| 唤醒 | 思必驰库 + 8 路 S16/16k | 库与模型从 X1 复制到 `/data/xiaozhi/vendor`；`wake_vendor/wake_words` 未改算法，实测有效 |
| 按键 | event1：110/111/112 | `keys.cpp` 重写：poll `event0`+`event1`。**115=音量+，113/114=音量-，237=唤醒，249=静音/睡眠** |
| 按键业务 | main 直接改硬件音量/静音 | 237 投递原子 `Session::wake_by_key()`，由 `run()` 走 `on_wake()`；249 走本地静音；音量走 12 档 `step()` |
| 音量 | `amixer numid=14` 硬件 + 软件兜底 | `xz_volume` 重写为叮咚软件主音量：`audio_bus` 新增独立 `g_device` 增益层，与 duck/MA/DLNA base 相乘，不互相覆盖 |
| LED | `/dev/is3236` ioctl 36 字节帧 + 顶灯 PWM | `led.cpp` 重写为 `/dev/leds_control` 84 字节双 step 帧；CHAIN 后缀音量条、BGR 顺序；写成功返回 0 只判负值；顶灯 API 为无操作桩 |
| 配置/身份 | `/data/xiaozhi`、x1 user-agent、MCP name=x1 | 路径沿用 `/data/xiaozhi`；叮咚独立 Client-Id（state.json）；user_agent/网页副标题/MCP serverInfo 改叮咚；OTA board 字段保留 X1 兼容值 |
| 配套控制台 | x1-webui 0.3.0（三模式卡片） | **不用 0.3.0**；取 0.2.3（`df65b5d`）源码，路径 `/data/xiaozhi/webui`、二进制 `dingdong_webui`、8080，去掉 X1 运行模式相关代码；保留状态/配置/实时音量/重启/Sendspin 配对码 |

## 4. 关键设计说明

### 4.1 软件音量与静音

旧叮咚资料确认硬件 mixer 没有可用的标准音量控件。`audio_bus` 现在有三层：
`g_gain[src]`（duck/静音仲裁）× `g_base[src]`（MA/DLNA 投放端用户音量）× `g_device`（设备 12 档主音量）。
静音时 `g_device→0` 且有淡变，同时 `audio_out::set_mic_muted` 阻断 Voice/Media、`xz_sendspin::set_muted`
保持时间线静默消费。对外 API 仍是 0..100 百分比（MCP/WebUI 兼容），`get()` 返回实际档位百分比。

### 4.2 按键真相

旧 `esphome_sat` 曾把 237 当麦克风静音、249 当播放禁用；旧叮咚报告 §39.2 的 keytest 四键学习
记录的是 `WAKE=237, SLEEP=249`。2026-12-21 用户实测按唤醒键亮红灯指出错配，已按硬件事实改回：
237 不再改任何静音状态，只请求唤醒；249 本地静音亮红。橙灯“播放禁用”这一临时设计已完整移除，
`led_policy`/`xz_sendspin` 相应恢复干净，仅保留当前物理键语义。

### 4.3 唤醒与 AEC

引擎版本 `wku sync version:0602Apr 25 2022`，内部 `xengine ... mt8516_a35_arm64-v8a_release`。
启动时 ACE 复检子库不在叮咚 rootfs，会打印 `Failed to load Ace library`；基础引擎正常检测并产生回调，
因此当前不引入额外 1.18 MB 的 X1 `libace.so`。若以后需要更严格误唤醒抑制，可作为独立实验。
`vad_vendor` 默认关闭（叮咚无 X1 的 `libvad_api.so`）；本地人声打断仍可用 RMS 判据，全双工不依赖它。

### 4.4 时间与 TLS

设备无 RTC，时钟固定在 2019-08-30。X1 的 `xz_tls` 通过 dlopen 系统 OpenSSL 1.1 并跳过证书校验，
新机实测官方 OTA 与 WSS 正常。该行为继承自上游，仅适合受控内网/本设备；若改自建后端可用 CA/时间同步加强。

### 4.5 WebUI 版本选择

`x1-webui` Git 历史中 `7840d01` 才引入 0.3.0 的 `/api/mode` 和三模式卡片。最后纯小智版是
`df65b5d`（0.2.3，含 Sendspin 配置与状态卡）。本移植用 `git archive df65b5d` 导入新工作区；
不引入任何 0.3.0 代码。页面 8080 端口，由 `boot_init` 在小智之前拉起；小智 `webui_url=http://127.0.0.1:8080`
每秒推 `/api/report`，WebUI 在响应中回传实时音量/静音命令；保存配置只改 whitelist 对应行并留 `.bak`。
