# 叮咚 mini2 融合终端方案（R3 复核冻结）

> 状态：已完成多轮复核并冻结，按阶段进入实施；后续范围变化重新走复核。  
> 目标设备：当前已运行 `0.9.0-dingdong.1` 的叮咚 mini2（MT8516/MT8167 同系，4×A35，242 MB 可见内存，内核 4.4.22）。  
> 上游只读参考：`<upstream-x1>\x1-xiaozhi`、`x1-voice-assistant`、`x1-airplay`、`x1-webui-x1va`、论坛附件 `ddmini`、GitHub `sky007007007/dingdong-mini2-xiaozhi`。

## 1. 产品目标

把当前“小智单后端客户端”演进成一台统一、可长期运行的语音与媒体终端：

1. 小智与 ESPHome HA Voice Assistant 同时在线，按唤醒词路由。默认 **“小智小智” → 小智**，**“天猫精灵” → ESPHome**；其他词默认不触发路由，网页可改。
2. 统一媒体入口：DLNA/DMR、Sendspin/Music Assistant、AirPlay2；统一播放状态、元数据、进度、音量、duck/恢复与多房间同步。
3. 完善语音前端：共用唯一采集/AEC/VAD/唤醒；稳定全双工与打断；声纹仅做个性化；pVAD/DOA 增强先 PoC 后按门禁启用。
4. 蓝牙：HA 原生 BLE Proxy（先被动广播，后主动 GATT）；经典蓝牙 A2DP 按硬件验证结果推进。
5. 灯环、按键、音量统一仲裁；保留真机验证过的 237 唤醒、249 静音、115/113/114 音量语义。
6. 统一 Web 控制台 + HA 原生实体 + 小智 MCP 白名单；三者共享一份设备状态与命令仲裁。
7. 吸收论坛/附件的高价值功能：完整 MA 体验、完整 DLNA、闹钟、网络电台、Wi-Fi 配网、NTP、夜间灯、设备自身 MCP 控制；控客/广播/对讲等按硬件条件作为可选插件。

## 2. 不可违反的边界

- 持久文件只写 `<repo>` 与设备 `/data`、`/tmp`（`/var` 若位于同一 UBI 卷按 `/data` 计入）；所有参考目录只读。既有硬件操作所需的运行时白名单接口（`/dev/leds_control`、`/dev/snd/*`、`/dev/input/event*`、accdet 的 `switch_control`、既有 ALSA mixer、`/run` 或 `/tmp` tmpfs）按原已验证方式使用；新组件不得写 `/etc`、`/usr`、`/home`、`/var` 等。AirPlay/avahi/nqptp 运行前做落盘审计并重定向到 `/data`、`/tmp`。
- 不改 rootfs、uboot、boot、分区表、SBC、NVRAM；不刷固件。GitHub 参考仓的 flash/BROM 工具不运行。
- 用户已授权：若 `/data` 空间不够，可按“回收一个系统槽”设计并采用。该授权针对容量问题，不是任意改分区：只有压缩/裁剪/RAM 运行确实不足才触发；执行前必须只读确认具体槽位/UBI 布局与当前启动链、完成全量离线备份与 SHA256、验证恢复路径、证明只操作非活动槽且断电可恢复。布局未知或不一致即停止，不自动猜测；任何方案都不改 rootfs/uboot/分区表/SBC。
- 每个阶段 Git 提交；代码改动后全面复核直至零改动再构建、部署、真机验证。
- 生物特征只留本地（0600），不进普通日志、不上传；网页无鉴权仅限可信内网。
- 不整份覆盖设备现有身份/配置/凭据；改动前留备份，保留当前稳定版回滚。

## 3. 基线与容量

| 项目 | 当前事实 |
|---|---|
| 核心 | `0.9.0-dingdong.1`，stripped 2,069,200 B；唤醒/AEC/DLNA/Sendspin/WebUI 已真机通过 |
| `/data` | 总量 12,956 KiB；实测已用约 7,040–7,096 KiB，余约 5.7–5.8 MiB |
| `/tmp`、`/run` | 各约 118 MiB tmpfs；重启丢失；不能在 `/data` 持续写大日志 |
| 内存/CPU | MemAvailable 约 184 MiB；4 逻辑核；内核 4.4.22 aarch64；硬件 AES/PMULL/NEON |
| 参考容量 | X1 独立 AirPlay2 占 `/data` 44–59 MB；CAM++/pVAD 神经方案约 10 MB；x1va 最新未 strip 约 17 MB |

容量结论：双助手原生 API/路由本身以复用现有代码和小型状态为主，先严控 `/data` 增量；AirPlay2 与神经声纹不能假定直接装得下。任何大块资产先压缩/裁剪测量，确需回收系统槽再另开安全评审。

## 4. 目标架构

```text
             Web 控制台                HA(ESPHome API / 自动化)          小智 MCP
                  \                              |                           /
                   +----------- CommandBus / DeviceState / Source -------+
                                              |
 8ch ALSA → Capture → AEC/SpeechFrontend → WakeEngine → WakeRouter
                                               |
                            +------------------+------------------+
                            |                                     |
                     Xiaozhi Backend                    EspHome Backend
                   OTA/WS/MCP/Opus                Native API/VA/Opus or API audio
                            |                                     |
                            +----------> Voice TTS <---------------+
                                              |
 MP3/AAC/FLAC/WAV/HLS → DLNA ─┐               |
 MA/Sendspin ─────────────────+→ MediaRouter → AudioHub/混音/主音量 → hw:0,0
 AirPlay2(helper) ────────────┘       |
 本地电台/闹钟/提示音 ─────────────────+→ LedArbiter → /dev/leds_control
 Keys/Vol/Provisioning/NTP/Alarms/BluetoothProxy 均通过统一服务访问硬件
```

### 4.1 架构决策

- **AD-01 主宿主**：以当前 `new-xiaozhi` C++ 叮咚适配为宿主；它已经拥有已验证的采集、AEC、Opus、唤醒、audio_bus、DLNA、Sendspin、按键和 LED。不要把 x1va 第二个完整进程直接放上设备争用 ALSA。
- **AD-02 复用 X1**：ESPHome 原生协议从 `x1-voice-assistant/src/{api_server,messages,wire}.{h,cpp}` 学习/移植，保留其消息号、帧格式与踩坑注释；播放复用当前 `audio_out::Voice` 与混音总线，不另开声卡。需要适配的仅设备身份、状态机、BLE transport。
- **AD-03 单硬件归属**：采集、播放、按键、LED、音量、配网只有一个写入者；后端、媒体协议、Web/HA/MCP 都是适配器。
- **AD-04 会话互斥与租约**：“同时在线”指两个后端均启用且可被路由：ESPHome API 常驻，小智按官方连接生命周期建连/空闲断线/下次唤醒重连，不要求云端 WS 永远不断。唤醒命中后由路由器原子分配 `{owner_backend, turn_id/generation}` 租约；提示音只播一次，另一后端不收本轮上行、不抢 TTS/提示音/LED。单轮结束后释放租约回等待唤醒；连续对话只属于当前后端。HA 主动 announce/媒体/`start_conversation` 也必须申请同一租约：普通播报在忙时回明确 busy/失败或按配置排队；显式抢占必须取消旧租约并使旧 generation 失效，不能直接清共享 Voice 队列。静音、停用、断线或取消后，旧 generation 的 TTS/事件一律丢弃，解除静音不补播、不自动续聊。
- **AD-05 默认词表**：`小智小智→xiaozhi`、`天猫精灵→esphome`；`你好天猫/小美小美/小秘书/小管家` 默认 disabled。匹配用配置的中文名与引擎回调拼音归一化结果（引擎可能回报 `tian mao jing ling` 变体，不能直接字符串相等）。物理唤醒键默认 `xiaozhi`，可配置 `xiaozhi/esphome/last`。路由保存在配置/持久状态，网页修改后即时或按提示重启生效，不能两边同时触发。Web 路由是本地权威；HA 可控制后端启停实体，但不能用旧的激活词列表把本地已配置的 ESPHome 词静默禁掉，除非用户在 Web 显式同步。
- **AD-06 ESPHome voice**：先确保 HA 能发现原生 ESPHome 设备、看到实体/版本/在线状态，并实现 HA→设备 TTS 与设备→HA 语音流的最小闭环；优先 x1va 已验证的 API audio（TCP）路径，UDP 暂不做。后续扩展媒体播放器/灯/开关/传感器实体。设备名/MAC 使用叮咚独立身份（由当前设备 ID/MAC 派生并持久化），不复用 X1 身份。ESPHome mDNS 与现有 Sendspin `_sendspin._tcp` 可能共用 UDP 5353：优先抽共享 mDNS 发布/收包循环，至少保证 SO_REUSEADDR/REUSEPORT 与多实例注册互不吞包，不能端口抢占导致 Sendspin 或 ESPHome 任一方消失。参考 api_server 允许多连接且把 PCM/回执广播给全部连接：移植必须改为每连接保存握手/订阅状态，麦克风音频、TTS、写命令和回执只绑定唯一主 HA 连接；重连旧连接立即失效，主连接断开释放语音租约。VA 就绪必须同时满足已握手、已订阅 VA、能力包含 API_AUDIO 且 HA 选择 TCP port=0；UDP/错误/超时确定性收尾并释放租约，绝不静默把“天猫精灵”回落小智（自动回落仅显式配置且默认关闭）。
- **AD-07 MediaRouter**：DLNA、Sendspin、AirPlay2 是互斥主媒体源；语音为高优先级前景，媒体按能力 duck 或暂停再恢复。主音量/来源音量/仲裁增益分层，沿用当前 `audio_bus` 三路模型。AirPlay2 时间是硬约束，接入不得无条件穿过会破坏时序的缓冲。
- **AD-08 AirPlay2**：先复用 `x1-airplay` 的 shairport-sync-avahi+nqptp 经验并做叮咚可运行性/体积/同步 spike。可执行文件可来自只读参考构建，但产物/运行只写本项目与 `/data`,`/tmp`。优先验证低延迟 PCM 输出接入 AudioHub；若时间线无法达标，则退为显式独占输出权（进入 AirPlay 前暂停其它媒体、退出后释放），不得与其它引擎裸抢 `hw:0,0`。未通过前置验证前不替换稳定播放链。
- **AD-09 蓝牙**：按用户指示先研究 ddmini 二进制里的 MTK 蓝牙服务用法，并与 x1va `ble_proxy/ble_gatt/bt_stack` 对照。已只读确认叮咚 rootfs 存在 `/dev/stpbt`、`/usr/bin/btservice`、`libmtk_bt_service_client.so`、`libbt-mw.so`、`libmas2.so`（没有独立 `/usr/bin/masd`，ddmini 是自带的 `masd` 模式），说明 RPC/直连路线有硬件基础，但能否兼容仍须探针。不把 ddmini 二进制作为运行依赖，只学调用序列；BLE Proxy 优先。
- **AD-10 语音前端**：继续当前 DTLN+NLMS/全双工；声纹先评估移植 x1va 经典 GMM 版或更轻方案，神经 CAM++/pVAD 仅在模型/算力/存储真机 PoC 通过后启用。unknown 不阻断；pVAD 默认 monitor。
- **AD-11 控制面**：
  - Web：所有配置（唤醒映射、后端开关、Wi-Fi 配网、声纹/校准/闹钟/灯效）、诊断、版本、启停/重启、实时音量/媒体/灯控制；HA 离线时仍可本地操作。
  - HA：原生实体（媒体播放器、灯、开关、诊断 sensor、按钮/提醒）与自动化；通过 ESPHome API 控制同一状态和仲裁。
  - 小智 MCP：只暴露允许的运行时动作（播放/暂停/停止/切歌/音量/灯/闹钟/查询），不暴露凭据、配网、声纹原始模板或关闭保护开关。
  - 冲突：静音最高；闹钟/提醒按配置抢占；语音临时 duck 不改用户音量；串行命令最后有效者生效，所有面收到同一新状态。静音是共享位：立即停任一轮上行、清 Voice、ESPHome 发送 audio_end/stop 并拒收旧 TTS，小智走既有 end_for_mute；HA `media_player.mute` 操作同一位，不拿音量 0 冒充静音。
- **AD-12 额外功能**：先做本地闹钟/电台/配网/NTP/夜间灯/灯效与 MCP 扩展；A2DP、控客、广播/对讲后置且以硬件验证/可选插件为门禁，不阻塞核心融合链路。
- **AD-13 安全与凭据**：新控制接口默认最小暴露；报告接口只接受回环，配对 PSK/令牌不进通用状态、日志或未鉴权页面，专用配对信息经鉴权或本机短时显示。Web 的口令若启用走请求头并常时比较，支持 CSRF/Origin 防护，不把口令放 URL；现有 LAN 开放基线在融合版加固。MCP 不提供 reboot/解除静音等保护动作。ESPHome API 初版是实验功能，只有配置显式 `esphome=1` 才监听；验证通过后再由设备配置启用。其明文/加密能力如实标注，不把明文端口暴露到不可信网络；若实现 Noise 再声明加密。
- **AD-14 可观测与降级**：日志/状态区分 liveness、readiness、degraded 与原因码；端口监听/进程存活不等于语音就绪。新后端异常只影响自身并上报 error，不崩溃循环、不静默把用户路由到另一后端；核心小智继续可用，管理员可显式停用故障后端。普通日志避免长期保存 token/PSK/Wi-Fi 口令/声纹模板；原始语音只可显式诊断写 `/tmp` 并限时清理，禁止写 `/data`。每阶段设备发布前保存已知良好版本到主机，支持原子回退并做冷启动恢复验证。
- **AD-15 ESPHome 轮次协议**：严格按 x1va 实测事件语义移植，不简化为“TTS 播放→RUN_END”。`TTS_STREAM_START(98)` 后、属于当前活跃 generation 的 `106` 音频才可入队；`TTS_END(8)` 可能早于音频，`TTS_STREAM_END(99)` 后等本地 Voice 队列真正播完再终结并回 `VoiceAssistantAnnounceFinished(120)`；`RUN_END(2)` 可能提前或属于旧轮，只作元数据。中断/静音/停用后旧 106/99/120 全丢弃，取消时按 HA 约定补终结回执。
- **AD-16 连续对话与退出词**：小智维持现有官方连续对话与退出词语义；ESPHome 侧 HA `continue_conversation` 与本地显式退出词都可结束本轮，显式退出词优先且只结束当前租约；最大续轮数、无有效语音不续聊、续听无人声超时均有限制。是否自动续聊由共享配置控制但各后端协议分别实现，不把一个后端的 TTS stop 规则套给另一个。

## 5. 分阶段交付与验收

### P0 方案与基线（本轮）

- 产出本方案；独立复核架构、协议、资源、安全、验收；修订到复核零改动。
- 冻结 `0.9.0-dingdong.1` 稳定部署与工作区 HEAD；后续新分支/提交可回退。

### P1 融合底座与 ESPHome 在线（实验开关默认关）

- 引入 ESPHome API 模块（从 x1va 移植，保留来源注释）；独立配置键 `esphome`，代码默认 0，验证通过后在设备配置显式开启；无 BLE 时用安全桩不假报 proxy。
- 启动 6053/tcp + mDNS `_esphomelib._tcp`；设备身份为叮咚版独立 name/mac（不能冒用 X1 或另一台已有设备身份）。
- 网页/状态上报 `esphome.connected/subscribed/va_active` 等；小程序化构建复核、部署、真实 HA/协议客户端验证。
- 最小验收：清缓存后 mDNS 可发现；API hello/device info/实体列表/状态订阅成功；HA 在线状态 true；停用开关不再监听/广播且小智完全不受影响。设备日志/状态不含 PSK；未订阅 BLE 时 capability 不声明代理。

### P2 双语音路由与完整会话

- 唤醒事件包含命中词；WakeRouter 依据配置选择 `xiaozhi`/`esphome`/忽略；`wake_by_key` 使用配置默认；日志与 Web `/api/routes` 可观测/配置。
- ESPHome 后端：设备发起 VoiceAssistantRequest → HA response → 现有 AEC 后上行 PCM（API audio）→ TTS 回放/停止 → RUN_END；中断、超时、HA错误、静音、退出词、断线全部有确定状态与回落，不泄漏到另一后端。
- 验收：两词各连续至少 10 次只进对应后端；“小智小智”仍可完整STT/LLM/TTS；“天猫精灵”走 HA Assist 并出声；静音期间无上行/无TTS；播报中按键打断正确；无双重提示音/LED闪烁。状态超时初值：ESPHome 请求等待响应 10 s、单轮上行硬上限 15 s、TTS 结束收尾 2.5 s、HA 断线立即取消本轮；所有迟到音频按轮次代号丢弃。实测后可按体验调参，但不得无限等待。

### P3 控制面与 HA 实体

- Web 新能力：后端启停/默认/映射配置（按行写 conf 或持久 runtime JSON，留备份）、ESPHome小智运行状态、实时音量/静音/媒体/灯，保持原0.2.3纯小智基线适配并缩进到新版本。
- ESPHome 实体：switch 后端/媒体控制、media_player、sensors（版本/在线/状态/音量/当前后端/erle等），按钮/灯实体；命令回调接 CommandBus。
- 小智 MCP 扩展：runtime status/volume/play/pause/next等能实现的先接 audio_bus/MediaRouter，白名单测试。

### P4 媒体完善

- DLNA：矩阵验证 MP3/M4A(AAC-LC/HE-AAC)/FLAC/WAV/HLS/FLV；真实 HTTP 流/Seek/位置/时长；失败明确回UPnP错误，不卡后续播放。
- Sendspin：MA 完整播放、元数据/进度/控制、duck 恢复、多房间；补足当前仅连接/授权证据。
- AirPlay2 spike→整合：先确认叮咚上进程能起、能播、内存/CPU/存储占用；不足时提交容量方案（保留压缩/RAM运行优先，系统槽回收另审）；通过后再统一控制/LED/音量与同步验收。

### P5 语音前端增强

- 共享前端基准回归（AEC 播报/音乐 ERLE、全双工、打断、无回声误触发）。
- 声纹：轻量、可关闭、8人内、录入/试识别/删除/阈值；unknown 正常唤醒路由。若经典实现需大量 X1 硬件依赖，先隔离复用纯算法部分。
- pVAD/CAM++：仅 PoC，报告延迟/内存/精度；默认关闭，不破坏 P1/P2 已有功能。

### P6 蓝牙与附加功能

- BLE Proxy：调研 ddmini/x1va → 叮咚 transport 探针 → passive adv 上报 → HA发现BTHome等；开关即真停扫；失败不影响语音/媒体。
- 本地闹钟/提醒/电台：持久配置、时段/重复、语音或闹钟音、失败降级、HA/Web/MCP统一。
- Wi-Fi配网/TZ/NTP：先 NTP 小闭环；配网必须支持取消/回退，不可把正常联网设备锁死；仅在可信内网启用。
- 夜间灯/灯效扩展、MQTT?不需要；A2DP/控客/广播按硬件探针结论列已完成/受限。

## 6. 统一状态与接口草案

```text
backend[xiaozhi|esphome]: {enabled: bool, availability: disabled|starting|ready|offline|error, phase: idle|connecting|listening|thinking|speaking|error, reason}
owner_backend: none | xiaozhi | esphome; turn_id: monotonic; revision: monotonic
routing: {"小智小智":"xiaozhi","天猫精灵":"esphome", ...}  (unknown/disabled = ignore)
media: idle/playing/paused/buffering/stopped, source=none|dlna|sendspin|airplay|alarm|radio
volume: device_level 0..11 + percent; muted bool; source gains separate
ble: disabled|stopped|scanning; advertisement stats; never fake enabled when unsupported
```

所有写入串行通过宿主线程或受控命令队列；跨线程回调只投递事件，不在 HA/HTTP/按键线程直接改会话状态或写LED。Web 控制台保存的 `xiaozhi.conf` 是持久配置权威，运行态音量/静音/播放是独立 live state；配置项逐项标“热生效/重启生效”，保存后展示持久值与当前生效值，不让旧运行值反写覆盖用户配置。

建议仲裁优先级（高→低）：安全/配网/静音状态 > 闹钟到点 > 语音会话/TTS > 主媒体（DLNA/Sendspin/AirPlay2）> 提示音/夜间灯。静音是全局输出与上行门禁；语音 duck 是临时仲裁增益；用户主音量/来源音量不被 duck 或状态同步回写。

## 7. 风险与降级

- **时间/范围**：这是多阶段产品，不以“编译通过”冒充真机完成；未实测的明确标记未闭环。
- **AirPlay2**：容量、PTP、第三方进程、统一混音同步是最大不确定项；失败保留DLNA/Sendspin/双助手稳定回滚。
- **ESPHome兼容**：HA版本/API audio细节复杂；以 x1va 已真机实测的协议实现为基线，不猜字段；每个回调异常有日志与降级。
- **BLE**：叮咚 rootfs 的厂商库/服务名需只读核对；不支持则功能开关保持关闭并报告原因，不假成功。
- **内存/CPU**：新服务线程全部可关，日志限长，录音/模型不常驻不必要内存；观察RSS/underrun/ERLE。
- **空间**：默认不往 `/data` 写大日志或模型；strip后测量；任何大资产先确认容量。
- **发布与回滚**：每次真机升级前主机保存上一已知良好核心/WebUI/配置/状态（敏感备份不入库）；新二进制先 `.new` 校验 SHA256/大小再原子切换。回滚不仅 `git reset`，必须实际恢复设备文件并冷启动验证。新功能默认可关；验收记录须注明 实现未验/协议验/真机验/受限。
- **安全负测**：未鉴权/伪造报告、超长 JSON/畸形 protobuf 帧、错误口令、静音后迟到 TTS、断网/重连、HA 拒绝/超时、进程重启恢复都列入每阶段回归。日志和 `/tmp` 设配额，避免重演参考项目日志写满 tmpfs。

## 8. 复核记录

- **R0 草案**：落盘需求/架构/阶段/风险初稿，未改代码、未部署。
- **R1 独立评审**：测试/安全评审与协议/控制面评审分别只读检查。采纳并修订：
  1. 写入边界拆成“持久文件”和“已允许的运行时设备/mixer/tmpfs 接口”，防 AirPlay/avahi 落盘越界。
  2. 明确系统槽回收授权只用于实际容量不足；执行前以布局/启动链只读确认、离线全量备份/校验/恢复、只碰非活动槽为硬门，不自动猜测分区。
  3. 增加凭据/日志/API 最小暴露：ESPHome 默认关，实验开启必须显式配置；不在通用状态/日志暴露 PSK/配对码；MCP 保护动作不暴露；Web 报告/控制加固。
  4. 多连接 ESPHome 不得向所有客户端广播麦克风/TTS；唯一主连接、owner/turn generation、过期音频丢弃、静音/断线取消和补终结回执。
  5. VA 轮次按 98→106→99→本地播完→120 的实测语义，RUN_END 不当作串行终点；HA announce/timer/start_conversation 也必须仲裁，不与小智抢 Voice。
  6. 连续/退出词、物理键默认/`last` 语义、配置权威与运行态、Liveness/readiness、超时/资源/回滚/验收证据口径补全。
- **R2 一致性复核**：发现 AD-14 仍写“异常自动回退小智”，与 AD-06“不得静默串后端”矛盾；改为故障隔离并上报 error，显式停用，另一后端不擅自接管。同步修正方案状态和阶段口径。
- **R3 零改动复核**：逐项对照用户 7 条需求、既有设备红线、当前源码能力与参考项目事实；确认无残留“默认明文外网/自动静默回落/绕过 Web 鉴权/抢占未仲裁”承诺。本轮没有文件改动。方案冻结；以下实现若改变范围，重新评审。
