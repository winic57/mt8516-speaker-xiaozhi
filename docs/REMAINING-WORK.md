# 融合终端：交付边界、剩余工作与验收条件

更新时间：2026-12-26。实现与历史证据以 [FUSION-STATUS.md](FUSION-STATUS.md)、[AIRPLAY-SPIKE.md](AIRPLAY-SPIKE.md) 及 ignored 的 `artifacts/` 日志为准。本文只列当前可交付边界，不把未完成的硬件/真人验收写成通过。

## 已实现并有真机证据

- **双语音助手**：小智（唤醒词小智小智）与 ESPHome 原生 API/MDns 同时在线；默认唤醒词路由，物理键/Web 可指定后端；真实 HA 已接纳设备为 ESPHome 集成。HA Assist TTS 真机播放完并回 idle；双唤醒词真人实时对照与负向误唤醒率仍需人工验收。
- **HA 实体**：最终 8 个实体，包含媒体主音量、运行时长、设备音量、本地响铃测试、ESPHome 语音阶段、本地闹钟计划、当前说话人、声纹状态。媒体支持 volume_set/mute/play_media URL/media_stop；暂停/继续/seek 未接。
- **统一媒体**：MA→DLNA 真机播放；MA→Sendspin 真机真实库曲目播放；真实 HA→央广中国之声 HLS 经 HA ffmpeg 转 WAV→共享 Media 路连续播放并 media_stop 即停；AirPlay pipe→统一 audio_bus 第四路、非静音能量门、duck、看门狗、宿主崩溃恢复、可选开机自启均已实现/验证。
- **Web/HA 分工**：Web 管理声纹命名录入/改名/删除/清空/试识别、闹钟、AirPlay 开关/自启；HA 只读声纹状态与阶段，不提供声纹录入/清空按钮。Web 还提供统一状态/音量/音效/激活等既有控制台能力。
- **本地额外功能**：本地持久闹钟（once/daily/workdays/weekend/custom，真机响铃/启停/删除验证）；纯 libc SNTP 开机校时；真实网络电台由 HA 媒体服务提供（设备不新增 HLS 栈）。
- **基础BLE广播代理（2026-12-26新增）**：核心0.11.0-dingdong.1，`bt_proxy=1`显式开启后只通过原厂btservice RPC被动扫描并转发原始广播。真机HA bluetooth条目loaded，扫描器source=<device-mac>/connectable=false/remote，HA WebSocket真实收到该来源解析广播；设备连续约5分钟469/469条上报HA无丢弃，btservice/核心/HA/Sendspin在线。仅宣告PASSIVE_SCAN|RAW_ADVERTISEMENTS，不宣告主动连接。详见 [BLE-PROXY-BASIC.md](BLE-PROXY-BASIC.md)。
- **Web灯环待机灯效与静音红灯（2026-12-26新增）**：核心0.12.0-dingdong.1/WebUI0.2.4-dingdong.1；常亮、呼吸、旋转流光、环形彩虹、颜色/亮度、恢复auto、持久化led.conf均真机目视通过。冷启动恢复保存的彩虹；静音红灯覆盖、解除恢复彩虹经用户复验。修复Web/HA程序静音未调用led_policy::refresh导致红灯不刷新缺陷。最终恢复auto。仅Web控制，HA light实体未做，详见 [LED-EFFECTS.md](LED-EFFECTS.md)。
- **厂商LSTM VAD已启用真机通过（2026-12-26 20:21–20:23）**：部署libvad_api.so791240B+vad_lstm_2020_0110.bin147691B，vad_vendor=1；仅用于AEC后单声道上行“有人开口”检测，interrupt_vad/interrupt_voice仍0。真人真实多轮连续对话4次`检测到语音(vad=1)`，长句/退出词正常，唤醒score0.518 DOA232.5，声纹暂定39/39测试1、最终通过。AEC聆听常见403us约5%，重负载TTS尖峰6570us约82%、ERLE低至5.5dB，实时余量/回声抑制仍需优化，不宣称强噪声双讲。详见 [ACOUSTIC-FRONTEND-VAD.md](ACOUSTIC-FRONTEND-VAD.md)。
- **唤醒后上行前端三阶段（2026-12-26 20:38–20:56）**：核心0.12.4-dingdong.1。AEC加原子分窗口统计（avg/P95上界/max/>4,6,8ms/NN运行跳过失败）并NEON化窗口能量；真实基线rt=0负载15窗平均2579us/P95上界最大14499us/最大24010us/>8ms767块。阶段二`rt_encode=60`实测8窗平均1232us(-52.2%)/P95上界最大≤2999us/最大8998us/>8ms仅1块，推理失败0。最终回归7窗平均1503us/最大8497us/>8ms1块，真实唤醒valid1 DOA217.5 beam218、VAD3次、声纹52暂定+最终通过，HA/声纹/AirPlay正常。DOA缺失/非法不再默认0°，回退上有效或6麦全向平均；合成波束回归15项通过。残余：每轮仍偶发1次线性发散保护复位（TTS起始/会话切换），DTLN仍主要耗时；未做在线GCC跟踪/MVDR/GSC/分离。详见 [ACOUSTIC-FRONTEND-UPLINK.md](ACOUSTIC-FRONTEND-UPLINK.md)。
- **声学校准移植真机通过（2026-12-26 21:13–21:18）**：核心0.12.5/WebUI0.2.5。移植x1va v0.9.0 acoustic_calib，新增Web卡片/POST /api/calibrate、HA button22/text_sensor48、device.calib状态、/data/xiaozhi/acoustic_calib.json原子输出；仅测量不改波束/AEC。合成回归通过。真机两次真实扫频回采：frames56000/有效块101，ref_delay2827→2686样本(176.69→167.88ms,8.8ms队列抖动)，ref_corr.9911/.9990，麦相关.83-.97，CH3稳定约-3.43dB，clip全0，整数mic_lag全0不能当方向校准完成。校准后真实唤醒/对话/声纹恢复正常。详见 [ACOUSTIC-CALIBRATION.md](ACOUSTIC-CALIBRATION.md)。
- **WebUI信息架构重排（2026-12-26 21:21–21:38）**：核心0.12.6/WebUI0.2.6。顺序改为总体功能→设备状态→常用设置→功能细节→系统高级。长期能力用开关（小智/ESPHome默认开，DLNA/Sendspin/AirPlay/BLE），一次性动作用快捷按钮（声纹管理/开始声学校准/灯效设置/本地闹钟），修复声学校准误放总体开关的逻辑问题。新增真实配置`xiaozhi`默认1、ESPHome默认1、schema暴露bt_proxy/audio调度等；底部脏状态保存栏、麦克风快捷静音、音量实时，细节折叠分组。Node/ID检查、1280与500宽Edge真实渲染、API写入恢复与最终冷启动验证通过。详见 [WEBUI-OVERVIEW.md](WEBUI-OVERVIEW.md)。
- **声纹（单成员说话中/回合结束已真实验收，多成员未验收）**：经典MFCC+GMM，非方案27的CAM++。修复单成员UBM退化：部署10KB独立背景UBM，真人`测试1`录入203帧/1.6s成功，试识别从≈0分到2.078/2.081通过。核心0.12.2新增说话中增量识别：真实“小智小智”唤醒(score0.348,DOA232.5)后多轮真人对话，38次暂定结果中首次低置信unknown，其后37次均测试1(score0.50–1.34)，最终测试1 score0.49 frames1296通过。同一人重复`测试2`不作多人证据且已删除；当前1成员，未用于路由/门禁；缺第二真实成员、多成员准确率/FAR/噪声验收。详见 [VOICEPRINT-UBM-REAL-TEST.md](VOICEPRINT-UBM-REAL-TEST.md)。

## 未完成硬项

1. **AirPlay 真实 Apple 验收（大部分信号/共存已通过）**：真实iPhone推流持续3分钟以上，超过10M有效帧，shairport解码→统一audio_bus→宿主633唯一ALSA运行；静音间隙能量门正确工作。日志确认播放时物理键调节共享主音量，iPhone远程音量未验证。真实音乐不暂停的Web触发小智聆听已实测：duck=true约9秒、20%压低日志、音频帧连续/缓冲正常、窗口结束自动恢复且音乐不断流。AEC在真实音乐聆听时ERLE25.4dB、第二段无复位，但单块约8ms接近实时预算，需真人近端双讲/AEC听感及更长性能验收。仍需用户确认实际听感和配对提示；暂停/切歌/自然断开重连、多房间/PTP、更长稳定性继续。pyatv不能替代。勿无故停止用户播放。
2. **BLE 代理（基础广播已实现，主动GATT未做）**：用户已授权测试，2026-12-26通过原厂btservice RPC实现被动广播代理并真机HA端到端验证，见上及 [BLE-PROXY-BASIC.md](BLE-PROXY-BASIC.md)。原厂经典GAP回调有非法调用缺陷，用严格限定的回调跳过规避，其他段错误不吞；若核心异常退出应重启设备清理服务端回调，热重启后稳定性未验收。主动连接、服务发现、读写、通知、配对、远端缓存仍未实现，能力flags不含ACTIVE_CONNECTIONS/REMOTE_CACHING；HA退订/重载、长时稳定、BLE扫描同时真实音频实时性未完整验收。
3. **声纹真人验收（下一步）**：设备现有1位真实成员`测试1`，同人试识别/真实说话中增量识别通过；尚缺第二位真实不同成员，不能把同一人重复模板当多成员。需真人分别录入、各自多次试识别、第三人unknown/FAR及安静/音乐/电视噪声；再决定是否用于问候或门禁。方案27的CAM++192/专属问候/应答前ID未实现，当前仅唤醒后说话中与整轮结束旁路。模型空间：只读确认活动根mtd8 ROOTFS1、USRDATA mtd10；候选回收mtd9 ROOTFS2为未挂载原厂备用根，未擦除。模型文件尚未取得，回收暂不执行。
4. **pVAD/目标跟踪/高级DOA与AEC质量残余**：方案27设计wq2012 ET（272KB）+speaker_subspace472KB，未移植/未部署/未标定；须在身份识别可靠后再做。现有前端：厂商唤醒引擎内部AGC/NS/DOA/波束，WakeEvent DOA(有效位校验)驱动上行BeamSum+HighPass+DTLN/NLMS AEC；厂商LSTM VAD已部署并验收用于开口存在检测，interrupt_vad/interrupt_voice仍关闭。RT60后重负载实时尖峰明显收敛，但DTLN仍主要耗时、个别8.5–9ms离群；TTS起始/重连时线性AEC仍偶发发散保护复位，需改进瞬态/双讲保护并离线录音回归。DOA仅唤醒瞬间粗粒度；GCC-PHAT在线细化、连续tracker、MVDR/GSC均未实现。pVAD不是分离，不承诺电视下只留目标人声。
5. **配网、媒体完善与灯效边界**：未实现 Web/一键配网或便携热点；WebUI现0.2.4-dingdong.1，已有中国之声HA电台快捷播放/停止、自定义地址及待机灯效；仍缺多电台持久列表、自定义地址兼容性验收、节目元数据/断线重连；未实现统一多源仲裁（例如 Sendspin 与 AirPlay 同时播放）、暂停/继续/seek/队列/多房间。灯环仅实现Web待机灯效，HA light实体/音乐频谱/速度调节未做。HA REST CORS 预检拒绝叮咚 Web 源，因此采用后端代理而非浏览器直连，未将测试令牌写入设备或仓库。
6. **最终长期验收**：真实用户长时间混用、断网重连、重启后状态恢复、HA自动化全套回归仍有限；目前无系统槽回收授权触发条件证据（/data约2.5MiB空闲），未改 rootfs/uboot/分区表/SBC/NVRAM，也未刷固件。
7. **AUX/LineOut外接自动输出已通，独占未通**：外接音箱自动出声、热拔插恢复正常，真实AirPlay也从外接出声。用户进一步要求“插AUX后内置静音、只外接响”，追加试验发现h2w/中断/mixer均无可读插拔变化，HP Ext Amp off/功放增益0不能单静音内置，HPOUT OPEN会连外接一起静音，LINEOUT VOICE_AMP无法独立驱动外接；所有值已恢复默认。现有安全ALSA条件下独占未实现，需硬件原理图/独立功放GPIO或accdet驱动级进一步工作并另行风险授权。详见 [AUX-ASSESSMENT.md](AUX-ASSESSMENT.md)。

## 关闭目标前需要的证据

- Apple 真流音频与听感/配对/PTP/多房间记录；
- 真人声纹多成员录入/识别率与是否门禁的决策，pVAD可行性实验或明确不做；
- BLE基础代理已完成真机验证；若目标包含完整代理，还需主动GATT/连接/读写/通知的后续实现与风险控制，以及核心异常退出后的恢复策略验证；
- 配网/媒体仲裁等剩余功能按优先级实现及回归，或用户明确缩减范围。

在这些条件满足前，持久目标保持 active，不调用 complete。
