# 声纹真人首测、独立UBM修复与方案27差距（2026-12-26 19:46–20:04）

## 先区分两份方案

- 用户指定目标设计：[27-声纹识别与pVAD目标跟踪方案.md](<developer-local-path>)（桌面只读，状态“方案设计，未写代码”）。目标为：唤醒窗口取1.6s → CAM++ 192维embedding → 余弦1:N（8人+unknown）→ 专属问候；仅命中已知用户后，用该用户256维wq2012目标向量驱动pVAD，做会话期目标说话人跟踪/端点检测。另列MVDR/GSC、DOA细化/跟踪、TFLM CAM++/pVAD等可选/后续。
- X1 `docs/34` 是前期方案背景；实际落地到叮咚的是后来X1实现的经典MFCC39维+GMM-UBM32分量MAP（合成edge-tts语料离线16/16），不是方案27的CAM++/wq2012。不能把当前声纹称为CAM++，也不能把现有识别称为pVAD。

## 当前真实链路（代码事实）

1. 采集8ch原始数据喂厂商唤醒引擎；引擎内部AGC→NS→DOA→波束→ACE→TDNN，命中后`WakeEvent.doa`由`wake_vendor.cpp`解析、`xz_session.cpp`记录并写入`last_doa_`。
2. 上行编码线程：`dsp::BeamSum(last_doa) → HighPass → xz_aec DTLN+NLMS（ch7回采参考）`，输出16k/mono/S16；同一路送ESPHome uplink/小智Opus，并在启用时送`voiceprint::feed`。当前设备配置`aec=1,server_aec=0,full_duplex=1,vad_vendor=0,interrupt_vad=0,interrupt_voice=0`。
3. 声纹只在用户上行阶段收集：小智`uploading_`或ESPHome`kStreaming`期间`set_collect(true)`，解除时提交`JobType::Turn`异步识别，更新Web/HA当前说话人。它识别的是**唤醒之后的用户说话**，不是唤醒词本身的预唤醒窗口；也不是在应答前即时识别。
4. 当前结果只旁路展示“当前说话人”，不参与唤醒、不拦截unknown、不按身份路由或鉴权，不改变提示音。

### 前端现状对照方案27

| 能力 | 当前叮咚 | 方案27目标/差距 |
|---|---|---|
| 唤醒引擎内DOA/波束 | 已用厂商库；唤醒事件含DOA并驱动BeamSum | 可作MVP初始指向；22.5°粗粒度、仅唤醒瞬间 |
| 上行AEC | `xz_aec`已启用，真实AirPlay聆听日志ERLE可达25dB但有实时余量风险 | 非pVAD；只消设备自身播放回声，不消电视/他人 |
| 连续DOA/DOA细化 | 未实现；会话固定用唤醒DOA | GCC-PHAT细化/tracker未做 |
| MVDR/GSC | 未实现，只有固定delay-and-sum BeamSum | 自适应零陷/目标增强未做 |
| 本地厂商VAD | `xz_vad`代码在，配置关闭未真机验收 | 不是wq2012 pVAD |
| pVAD目标跟踪 | 未实现，无ET模型/目标向量/worker/端点控制 | 必须等身份识别可靠后再做 |
| 声纹模型 | 经典MFCC+GMM，独立UBM修复已部署 | 非CAM++192/余弦/wq2012双向量 |

## 真人首测发现的结构性缺陷与修复

### 修复前

- 用户通过Web真实录入`测试1`：有效语音1.6s、203帧，模型约31KB，状态成功。设备不再是空库。
- 同一人点击试识别多次：有效帧138/129/142，约1.3–1.4s，足够；但`test_score≈0.000094`、top1几乎0，全部“未通过”。不是音量不足/时间太短。
- 根因：`build_models`用全部已录入成员语料现场训练UBM。仅1人时UBM就是该人的GMM，MAP适配几乎没有移动，LLR≈0，永远过不了0.30阈值。这是单成员结构性退化，不能靠降低阈值修复。

### 独立背景UBM修复

- 离线从项目自有`host_vp_test.dat`（8个edge-tts中文合成音色、7822帧）训练32分量对角GMM背景，仅保存统计参数到`ubm.bin`，大小10,128字节；不含任何真实用户音频/声纹，不新增原始语料落盘。
- 可复现训练脚本纳入`tools/train_vp_ubm.py`，紧凑模型纳入`tools/voiceprint_ubm_v1.bin`（SHA-256 `0D165E12B991F3260792A65F343DC96EC48A2CEA5B175AE6E953AF52A4738A41`）；训练语料为ignored工件`artifacts/raw/host_vp_test.dat`（SHA-256 `E7EF6B301940E5CDF090547675DBBF0D617D405806811D1246C8897E7048B507`）。部署时把模型复制到设备`/data/xiaozhi/voiceprint/ubm.bin`。
- 运行时`voiceprint.cpp`启动加载`/data/xiaozhi/voiceprint/ubm.bin`；有独立背景时固定作为UBM，每名真实成员仅MAP自适应，不再把成员混入背景；文件缺失才回退旧行为。合成语料8音色在原离线16/16基线上的UBM与此相同，故保留该基线。
- 核心版本`0.12.1-dingdong.1`，stripped 2,366,776 B，SHA-256 `A1D6A27BC7736ECF433F751FE936314AE0459AF3C151B792E6D30A0E2AA6E265`。WebUI仍0.2.4-dingdong.1。部署后设备冷启动日志：
  ```text
  [voiceprint] 已载入 1 个声纹
  [voiceprint] 启动：1 人，模型后台重建=1，min_score=0.30 min_margin=0.25 ... 背景UBM=独立
  [voiceprint] 就绪：1 人
  ```
- 设备文件：`ubm.bin`10,128B、`voiceprints.dat`31,699B（1人，`测试1`203帧2.03s）；`/data`可用约2720KiB。

## 修复后真机分数

- `测试1`本人两次试识别：`top=测试1 score=2.078 margin=2.078 match=1 frames=144`；`score=2.081 margin=2.081 match=1 frames=168`。均通过。单成员时margin等于score。
- 用户随后又用**同一个人**录入第二个模板`测试2`（1.7s/218帧）。在两人模板下测试2通过一次：`top=测试2 score=2.434 margin=1.088 frames=113`。这只能证明两个模板的模型/打分能运行，**不是两个真实说话人区分验收**。
- 同一人再测：`top=测试1 score=1.947 margin=0.179 frames=169`未过margin0.25；下一次`score=1.901 margin=0.259 frames=159`仅勉强过。同人重复模板相互竞争导致margin不稳定，符合预期，不能用来标定多人阈值。
- 用户明确说明测试1和测试2都是本人。已通过Web删除重复的`测试2`；当前设备恢复1个真实模板`测试1`。两人测试库仅保留在ignored `artifacts/raw/voiceprints-real-2members.dat`作诊断，不作为验收库。
- 日志还记录了若干上行Turn自动识别`测试1`：top1=1.35 margin=0.95 frames=87；1.04/0.38/73；0.64/0.84/1209。说明唤醒后用户说话的自动Turn路径能产出结果，但仅同一人、非对照试验，不能据此宣称准确率。

## 验收结论与仍需用户配合

- **同人接受**：修复前0分失败→独立UBM后多次通过，真人同人基线修复有效。
- **多成员1:N准确率、串人率、未知拒绝/FAR、安静/音乐/电视噪声**：尚未验收。需要至少两位真实不同成员分别录入并在两人模型下各自多次试识别；最好第三人未录入作unknown负向。不能用同一人重复名字替代。
- 当前只完成“唤醒后、整轮说话结束的异步身份标注”基础闭环；方案27的唤醒窗口识别、即时专属问候、CAM++/pVAD目标向量均未实现。
- CAM++ int8约8.2MB + pVAD/subspace等约10MB模型预算；叮咚`/data`当前仅约2.7MiB空闲，方案27依赖回收B槽后的`/data/opt`45MiB。未获得槽回收授权/未执行，不得假装模型已可部署。
- pVAD在身份可靠前不接入；先完成真人两人/多人识别验收，再讨论模型部署、目标向量、monitor模式与阈值标定。

## 说话中增量识别（0.12.2-dingdong.1，2026-12-26 20:13–20:16）

用户要求若唤醒瞬间CAM++方案难度高，先实现“说话中识别是谁”。方案27所需CAM++/wq2012模型文件在`<workspace>`、`<upstream-x1>`检索未发现，桌面仅发现方案文档和部署包；模型转换/TFLM LSTM运行时与准确率PoC未完成，因此先增强现有经典GMM链路。

### 实现

- `voiceprint::feed`在上行收集中累计音频；满1秒后提交`JobType::TurnLive`，之后约每1秒在低优先级worker对当前累计语音做暂定识别。worker忙则跳过暂定更新，不阻塞采集；只取能量选帧≥40的暂定结果。
- 每次收集会话递增`turn_gen`，暂定与最终结果均校验generation；新一轮/静音/切换后旧任务迟到结果不覆盖。整轮结束仍提交最终`Turn`，最终结果覆盖暂定值。
- 结果继续通过现有`take_result → ESPHome文本传感器/Web当前说话人`上报；不参与唤醒、路由或鉴权。
- 核心`0.12.2-dingdong.1`，stripped 2,367,640 B，SHA-256 `CBB709ADC957CCC407D51B6907CF134DDFFBEECD18E12E50CC86A77C7DFFB720`。独立UBM/真人`测试1`模板保留。

### 真实语音验收（用户真人开口，非合成注入）

- 真实厂商唤醒日志：`[wake] *** xiao zhi xiao zhi score=0.348 DOA=232.5 idx=5 recheck=2`，随后真实小智会话多轮STT/TTS（含“退下吧。”→“有事再叫我。”），最终回idle。说明“小智小智”真实唤醒、DOA输出、网络对话与全双工聆听链路工作。
- 声纹worker整次真实说话共输出38次说话中暂定结果：第一次仅50帧、top1=0.19，低置信度正确判“未知”；其后37次均为`测试1`，score范围0.50–1.34，选帧140–1308。最终整轮`识别: 测试1 (top1=0.49 margin=0.49 frames=1296)`通过（当前仅一个真实模板，margin等于score）。
- Web/HA上报当前说话人`测试1`；结束时设备idle、音量52%、未静音、HA connected/subscribed、Sendspin在线。真实聆听段日志`aec[listening]`单块454us约5%实时、ERLE10.8dB、上行84帧、复位0、限幅0，说明AEC在真实全双工轮次运行；仍不等于音乐/电视强噪声准确率验收。
- 证据：ignored `artifacts/raw/vp-live-run-stdout.log`、`vp-live-run-core.log`。

### 结论

- 当前能做到：**唤醒后，用户说话约1秒开始出现暂定身份，说话过程中多次更新，整轮结束给最终身份**；对唯一真人`测试1`的真实多轮说话已通过。
- 仍不能做到方案27的“仅凭唤醒词那一小段、应答前返回CAM++身份并播专属问候”；当前暂定结果也不会反向切换本轮路由。真实多成员1:N与unknown FAR仍未验收，不能因单人37/37暂定结果夸大准确率。

## 槽位/模型空间只读核查（2026-12-26）

- `/proc/cmdline`：`ubi.mtd=8 root=ubi0:aud8516p1v2-consys-slc-128-rootfs rootfstype=ubifs`。`/proc/mtd`与sysfs：`mtd8 ROOTFS1`47,185,920B（45MiB）为当前活动根，挂载`/`只读且100%满；UBI0仅1卷。
- `mtd10 USRDATA`20,054,016B对应UBI1唯一动态卷`ubi1_0`=`useradata`，挂载`/data`与`/var`，可用约2768KiB。
- `mtd9 ROOTFS2`同样47,185,920B，未被当前UBI设备占用/挂载；只读头为有效UBI镜像，字符串含同一`aud8516...rootfs`与2018镜像标识，判断为原厂备用/恢复根卷。**可回收候选是mtd9 ROOTFS2，不是当前mtd8，也不是USRDATA。**
- 仅发现`/usr/sbin/ubiattach`，没有ubimkvol/ubirmvol/ubiformat/mkfs.ubifs等；真正回收需先完整只读备份mtd9、attach检查卷、移除旧卷/创建新动态卷、生成并写入空UBIFS、挂载到/data/opt并校验掉电恢复，且会失去原厂备用根恢复能力。本轮未擦除、未attach写入、未改分区表/rootfs/uboot/NVRAM。
- 因CAM++/pVAD模型及运行时尚未取得，即使现在回收也无法立即完成方案27；先保留mtd9现状，待模型与PoC准备后再按用户授权做可回滚回收。pVAD继续暂缓。
