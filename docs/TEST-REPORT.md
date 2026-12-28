# 叮咚 mini2 真机测试报告

测试日期：2026-12-21（主机时间）；设备无 RTC，日志时间固定在 2019-08-30，以日志先后顺序为准。
目标：新的叮咚 mini2（初始 ADB `JYZ30996`，重启后序列号变化）。测试配置最终 `aec=1 full_duplex=1 dlna=1 sendspin=1 webui_url=http://127.0.0.1:8080`。

## 1. /tmp 兼容性试验（未动 /data 持久化）

- `xiaozhi 0.8.16 --version/--help` 在叮咚正常运行，退出码 0。
- 独立探针 `build/wake_probe`：加载 `libwakeup_sync_api.so`、模型，`wku_*` 启动成功；8 s 基线采 128000 帧、无崩溃。
- 首轮 40 s/60 s 无人声有效时段无回调（峰值仅环境底噪），不作为库失败结论。
- 用户清晰发声后 60 s：960000 帧，**10 次回调**，含 `xiao zhi xiao zhi`（最高 0.714）、`ni hao tian mao`（0.767）、`tian mao jing li`（0.724）。ACE 子库未加载仅属可选复检告警。原始日志 `artifacts/wake-live3.log`。

## 2. 移植版核心运行

- 二进制动态依赖仅 `libm/libc/libpthread/libdl`，最高 GLIBC_2.17；设备 glibc 2.24；`--diag` 报 `opus OK / tls OK`，MAC `<device-mac>`。
- 首次启动官方 OTA 返回激活码 `793598`，用户绑定成功；设备状态 `activated=true`。后续冷启动直接 `ota: 配置就绪 wss://…`。
- 语音对话证据：
  - `wake: word=xiao zhi xiao zhi score=0.36 doa=262` → `stt: 今天星期几？` → `tts: 今天是星期一喔，12月21号。`
  - 连续聆听中 `stt: 再见。` → 命中退出词 → `tts: 拜拜啦，下次再聊！` → 会话结束。
  - 另一次：`wake xiao zhi xiao zhi score=0.30` → `stt: 明天天气怎么样？` → 调用天气 MCP 并 TTS 回答“明天廊坊是晴天…”。
- AEC：首轮 speaking `单块 2627 us（32% 实时），ERLE 14.2 dB`，listening `ERLE 31.6 dB`；天气长 TTS 26s 左右期间 `ERLE 4.4/25.5 dB`、无 resets。全双工运行中 `收到 stt，保持上传等回复`、`tts: stop → 直接聆听（full_duplex，不落 idle，上传不断）`。

## 3. 物理按键（含一次错配纠正）

- 初始按旧 ESPHome 记忆把 237 当静音：用户反馈“按唤醒键亮红”。查旧报告 §39.2 keytest：237=WAKE、249=SLEEP，确认错配。
- 代码改为 237→`Session::wake_by_key()`、249→本地静音后重新构建/部署。新一轮日志：
  - `key: wake -> requested` → `wake: word=wake_key score=1.00` → `state=listening` → `stt: 启动语音助手。` → `tts: 我在呢，想聊点什么呀？`
  - `volume: local mute on` / `key: mute -> on`，一秒后 `local mute off` / `mute -> off`；stdout `mic-mute on (local silent)` / `off`。静音与解除调用 `led_policy::refresh()` 的红灯/恢复路径，LED 写帧无失败日志。
- 音量键早前实测连续事件：`volume up -> 68/75/100`、`volume down -> 75/68/52/40/30`；提示音与蓝条由按键逻辑触发。
- 固件层面输入 `value==2` 重复与 `value==0` 松开忽略；249 长按不会反复切换。

## 4. 冷启动自启（两次）

- 第一次（修订按键后、最终 WebUI 前）：ADB 15 s 回来；`healer.log` 显示 `xz-uart` → `boot_init` → 两个 ppccli 超时受控 → 路由 7/7 → 网络就绪 → 小智 pid633 存活。随后按键唤醒、TTS、全双工、DLNA、Sendspin 自动连接均正常。
- 第二次（含 WebUI 自启）：uptime 约45 s 就绪，`WebUI 已启动 pid=635`、`小智已启动并存活 pid=648`。HTTP `/api/health` 返回 `version=0.2.3-dingdong.1,pid=635`；`/api/status alive=true age_ms≈982`，设备由 `state=idle` 变在线；小智日志 `report: 每秒上报 http://127.0.0.1:8080/api/report`。

## 5. DLNA 与 Sendspin

- DLNA：`python tools/dlna_probe.py suite <lan-ip>:8090` → **52 通过 / 0 失败**（描述、SCPD、状态机、音量、事件、协议能力）。说明：suite 播放 URL 是不可达测试地址，仅证明控制面；另用主机 HTTP 提供真实 `volume.wav`（48 kHz mono，550 ms）投放，设备日志 `容器判定 = wav（magic RIFF/WAVE）→ 到末尾，播放结束；已推 0.6s，队列空档 0 次，声卡欠载 0 次`。
- Sendspin：启用后首次生成 identity/配对 PSK；Music Assistant `<lan-ip>` 主动反连，`server: Music Assistant … codecs=pcm:1 flac:1 opus:1`，`activate: active_roles=1 个 player@v1`，日志 `已获得 player@v1（可播放）`；冷启动自动恢复，时钟同步 RTT 4.3–12 ms。验证到连接/授权/时钟同步；未用用户 MA 账号另行点播一首歌曲做听感验收。

## 6. 配套 WebUI（0.2.3-dingdong.1）

- 版本基线：`git archive df65b5d`（v0.2.3，0.3.0 三模式提交 `7840d01` 的父提交）。`/api/mode` HTTP 404；页面 `<h1>小智 · 叮咚 mini2</h1>`。
- 手动实例：`/api/health` 返回版本/pid；`/api/config` 返回39字段，含 `server_mode=official, dlna=1, sendspin=1, full_duplex=1, aec=1, webui_url=http://127.0.0.1:8080`；`/api/wavs` 列出3个提示音。
- `/api/volume` POST `volume=68` → 下一次 `/api/status` 中 `volume=68` 且 `alive=true`；小智日志 `report: webui 设置音量 68`。
- `/api/restart` POST 返回 `ok=true,rc=0,out="xiaozhi stopped\nstarted pid=1289\n"`；旧 pid633 被替换，新 pid1289 自动重连、上报恢复，WebUI pid1224 不受影响。
- 第二次冷启动后网页、状态上报与 WebUI 自启再次通过。

## 7. 最终占用与未闭环项

- `/data`：总数/使用/可用约 12956 / 7040 / 5916 KiB（55%），足够容纳日志轮转与状态。
- 未在字面意义上完成的验收：① 未另行用 Music Assistant 账号点播一首歌做 Sendspin 听感验收（连接/授权/同步已实测）；② 未实测一周稳定性/长期 MA 配对；③ X1 ACE 复检子库与厂家 VAD 未部署，对应功能为已知限制而非静默失败。
