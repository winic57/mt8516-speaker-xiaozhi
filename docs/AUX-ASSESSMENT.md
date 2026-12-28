# AUDIO JACK / “AUX 自动外放”只读评估（2026-12-26）

## 用户现象与待确认方向

用户插入 AUX 后没有从外放听到声音，希望自动外放，并询问是程序控制还是硬件控制。这里“外放”可能指：

1. 外部音源（手机/电脑/TV）→ 叮咚 3.5mm 口，希望叮咚内置喇叭出声；
2. 叮咚 → 3.5mm 口 → 外接耳机/音箱，希望外接设备出声。

两种方向对应完全不同的硬件拓扑，当前不能混为一谈。尚未修改任何 AUX/回环寄存器，也没有进行可能啸叫的环路试验。

## 已完成的只读证据

### 融合宿主

- `deploy/boot/boot_init.sh` 的音频初始化只包含原厂播放链：`ppccli mw.aud.audreset`、`Audio Amp Playback Volume`、`HPOUT Mux=AUDIO_AMP`、`HP Ext Amp Switch=1`、`INT ADDA O03_O04`、`O03 I05/O04 I06/O05 I05/O06 I06`。
- 融合核心代码未实现 AUX-IN 插入检测、采集或输入转发；因此即使硬件支持模拟输入，目前宿主也没有软件通路会把它自动送去内置喇叭。

### 设备混音器（完整170个控件见 ignored `artifacts/raw/mixer-contents.txt`）

- 输出侧存在 `HPOUT Mux`（OPEN/AUDIO_AMP）、`HP Ext Amp Switch`、`LINEOUT Mux`（OPEN/VOICE_AMP）、音频功放、多组 Oxx/Ixx 路由开关。
- 未发现 `AUXIN`、`LINEIN`、`Line In PGA Mux` 等独立线路输入选择器或采集通道。
- ADC相关是 `AIN Mux`（INT ADC/EXT ADC）、`AIF TX Mux`（Analog MIC/Digital MIC/Aif Rx）、`ADC1..4 PGA`、`Left/Right PGA Mux`（CH0/CH1/OPEN），硬件主要面向麦克风阵列。
- `AP_Loopback_Select` 只有 NONE/AMIC→SPK/HP、DMIC→SPK/HP、HEADSET_MIC→SPK/HP、DUAL_AMIC/DUAL_DMIC→SPK/HP，没有明确的线路输入源。
- `Codec_Loopback_Select` 同样只有 AMIC/DMIC/HEADSET_MIC 到 SPK/HP。
- `AP_Loopback_Select=0`、`Codec_Loopback_Select=0`、`Audio_SideGen_Switch=0`、`Codec_DL_Switch=Off`。这些都是模拟麦克风/侧音回环，不是已证实的 AUX-IN 播放通道；直接打开AMIC→SPK可能造成声学啸叫/过大音量，因此未尝试。
- 当前声卡PCM：pcm0p软件播放DL1由融合宿主占用；其余可见采集多为TDM/DMIC/AWB/DL1_AWB/ULM麦克风；pcm4/5为BTCVSD dummy。没有明确标注LINEIN的PCM。

### 原厂程序线索

- 已只读拉取原厂 `/usr/bin/dingdong`（11,123,944B）、`/usr/bin/appmainprog`（736,168B）、`/usr/lib64/libmas2.so`（242,880B）到 ignored `artifacts/raw/` 做字符串/上下文分析，未运行原厂程序，未反汇编完整控制流。
- 原厂 `dingdong` 的显式混音器初始化与当前开机脚本同类，都是播放输出路由；出现 `Audio Amp Playback Volume`、`HPOUT Mux`、`HP Ext Amp Switch`、`O03/O04/O05/O06` 等。未出现 `AUXIN/LINEIN/LineIn` 路由命令；`loopback`只出现在通用SDK `EnableLoopback`符号。
- 原厂 `dingdong` UTF-8 资源在音频初始化附近含中文：
  - `耳机或音箱`
  - `插入耳机或音箱线`
  - `拔出耳机或音箱线`
  这强烈提示3.5mm接口的设计用途是**输出到耳机或外接音箱**，插拔由耳机检测/accdet触发；不是插入外部音源后由智能音箱播放。仅凭字符串不能恢复原厂完整状态机，也没有在真机运行原厂固件验证具体切路由动作。
- `libmas2.so`的`MasOutputLoopback`是软件音频输出HAL，不构成线路输入证据。
- `appmainprog`的`AUX/ALSA`字符串主要来自通用输入键名/蓝牙A2DP播放模块，`SW_LINEIN_INSERT`是Linux头文件通用键值，不能证明硬件支持AUX-IN。

### 重启与accdet

- 用户重启后设备恢复：WebUI `0.2.3-dingdong.6`、核心版本`0.10.0-dingdong.1`、AirPlay默认host/off；开机校验的输出路由7/7为on，包括`O03 I05=on`。说明此前在长时间播放/某次操作后看到的`O03 I05=off`不是永久硬件状态，可能与运行中状态变化有关，尚未确认触发源，不能归因为AUX检测。
- `accdet` sysfs仅见`switch_control`，读取为空（写入0/1可被boot_init接受）；启动脚本用它在PPC复位前关闭、复位后重新打开检测。
- dmesg包含accdet驱动初始化/first time detect headset/EINT配置，但在已读日志中未捕获明确的插入/拔出事件状态机；可能需在用户拔插时实时观察。

## 当前结论

- **程序/固件控制的部分**：正常播放输出必须由软件/原厂库初始化codec功放路由；当前融合宿主已配置内置功放输出，但没有AUX-IN自动转发功能。
- **硬件限制的可能性很高**：3.5mm口更像耳机/外接音箱输出；若用户试图把外部音源灌入叮咚并期待内置喇叭响，硬件/驱动没有可用的线路输入通道证据，不能靠简单加一个软件开关解决。
- 若用户实际意图是“插外接音箱/耳机后从外接设备响”，则属于输出插拔检测/切换问题，仍有排查空间，但不能把打开AMIC→SPK回环当成AUX。

## 继续需要用户提供

1. 连接方向：外部音源→叮咚，还是叮咚→外接音箱/耳机？
2. 重启后插着线测试，内置喇叭/外接设备分别是否有声？
3. 若方向是外部音源→叮咚，需要确认是否接受“硬件大概率不支持输入”的结论；不应通过危险回环实验制造假功能。
4. 若方向是叮咚→外接设备，需用户在旁进行一次拔插，同时只读采样mixer、dmesg与输入事件，确认accdet是否切换`HPOUT Mux/HP Ext Amp/LINEOUT Mux`，再评估是否在boot_init/宿主中实现安全切换。

在用户确认前不写入任何mixer/accdet，不做模拟回环，不运行原厂程序抢占声卡。

## 最终实测结论（2026-12-26 18:37–18:42，用户听音确认）

用户明确目标为**叮咚输出到外部音箱（LineOut）**，并配合进行了插拔听音。以下实测结果优先于上文早期推断：

- 保持 AUX 拔出、整机重启后：核心PID635、WebUI622、`h2w/state=2`，开机7条输出路由均为on（含O03 I05、O04 I06），功放volume2,2，`HPOUT Mux=AUDIO_AMP`、`HP Ext Amp Switch=on`、`LINEOUT Mux=OPEN`。音量40%未静音。通过真实HA本地响铃按钮循环播提示音，用户确认**内置喇叭正常响**，未插线基线恢复。
- 保持提示音播放，用户实际插入AUX线：用户确认**内置与外接音箱两边都能听到**。驱动/硬件自动把信号送到外部输出，不需要融合宿主额外写mixer。
- 保持提示音播放，用户拔出AUX：用户确认**外接停止、内置继续响**，自动恢复内置。
- 保持提示音播放，用户重新插入AUX：用户确认**外接自动恢复，两边都响**。热拔插自动输出有效。
- 随后 Web 开启统一 AirPlay：`active=true,mode=airplay_unified,autostart=false`。用户用真实iPhone播放音乐并确认**外接AUX音箱有声音（内置也可能同时响）**。18:41:52设备实测 `playing=true,frames=940896,pushes=1463,received_frames=1034300,silent_frames=93404,buffer_ms=27,last_error=""`；核心idle、vol100、muted=false、HA/ESPHome connected/subscribed、Sendspin connected/not playing、DLNA无媒体。当前正常工作的mixer仍是开机默认：O03/O04/O05/O06/INT ADDA/HP Ext Amp on，HPOUT Mux=AUDIO_AMP，LINEOUT Mux=OPEN，Audio Amp Playback Volume=2,2。

### 对早期错误推断的纠正

- `h2w/state=2` 在插入和未插入时都读到2，不能把它直接当成“已检测到耳机”的可靠判据；它可能是驱动默认/掩码状态，需进一步查MTK编码。早先“state=2证明插头已检测”的表述作废。
- 早先看到 O03 I05 off 是在长时间播放或试验后的空闲态，随后重启恢复on；它不能单独作为插入检测信号。DAPM可能按播放/空闲电源状态切换，不能据此设计插拔检测。
- 可回滚试验：插入且循环响铃时把 `LINEOUT Mux` 临时设为 `VOICE_AMP` 没听到声音，已立即回滚OPEN；该次热插状态也不代表硬件失效。之后热拔内置也暂时无声，重启恢复。当前验证通过的配置是**默认值**，没有遗留软件路由改动。
- 用户最初报告“插入后外接无声”的确切诱因未完全隔离，可能与长时间播放/热插状态或接线时点有关；但干净重启后插入、拔出、重插及真实AirPlay→外接均已实测有效。若以后再次出现，优先保存 `amixer -c0 contents` 并做一次整机重启对照，不应盲写LINEOUT或模拟回环。

### 当前边界

- 硬件/驱动自动切换是“内置 + 外接同时输出”，不是插入后静音内置的独占切换。用户已确认外接有声；若要求只外接响，需要另行实现可靠插拔检测与内置静音，当前未做。
- 现有软件不依赖自定义AUX检测即可输出到外接；本轮最终没有修改boot_init、核心或accdet。临时播放提示音已停止；用户验收AirPlay时音乐仍在播放，保持开启不打断。

## 独占外接（只外接响、内置静音）追加试验（18:42–18:47）

用户明确要求独占，而不是并联两边响。保持真实AirPlay音乐播放，用户多次配合物理拔插并听音，结果如下：

### 插拔检测不可靠/不可读

- 插入播放时与拔出播放时均读取 `/sys/class/switch/h2w/state=2`；`/sys/class/switch/h2w/uevent`为空。
- `/proc/interrupts` 的 `ACCDET-eint` 在插入态读到计数3，用户拔出后再读仍为3；没有可用于软件轮询的状态变化。
- 插入与拔出且均在播放时，逐项读取关键mixer（包括Audio Amp Playback Volume、HP Ext Amp Switch、O03/O04/O05/O06、INT ADDA、HPOUT Mux、LINEOUT Mux、SideGen、Loopback）完全相同，均保持正常默认值。
- 用户确认插上时“两边响，但内置声音也变小了”；拔下时外接停、内置恢复。说明插入时确有硬件机械/模拟检测与自动衰减，但没有向当前驱动暴露可用的GPIO/输入事件/ALSA状态供软件判断。

### 候选内置静音控制全部失败并已恢复

1. `HP Ext Amp Switch` 从on改off：读回off，但用户确认两边仍响。恢复on。
2. `Audio Amp Playback Volume` 从2,2降到0,0：读回0,0，用户确认两边仍响、变化不明显。恢复2,2。
3. `HPOUT Mux` 从AUDIO_AMP改OPEN：用户确认两边都没声——它是所有输出主路，不是独立内置静音。保持OPEN时再设 `LINEOUT Mux=VOICE_AMP`，用户确认仍两边无声，不能独立点亮外接。随后恢复 `LINEOUT Mux=OPEN`、`HPOUT Mux=AUDIO_AMP`，读回正常，真实AirPlay仍在播放（累计有效帧超过2100万、核心未崩溃）。
4. 早期已试 `LINEOUT Mux=VOICE_AMP`（HPOUT默认AUDIO_AMP）未产生可听输出，已回滚。

最终读回恢复为：Audio Amp Playback Volume=2,2、HP Ext Amp Switch=on、O03/O04/O05/O06与INT ADDA均on、HPOUT Mux=1(AUDIO_AMP)、LINEOUT Mux=0(OPEN)、SideGen/Loopback均0。没有遗留软件改动。

### 独占结论与可选下一步

- 现有MTK/ALSA接口没有暴露可靠的LineOut插拔状态；唯一可读h2w不随用户物理插拔变化，中断计数也不变。
- 所有安全可逆的混音器候选中，没有发现能在保留外接输出的同时单独静音内置的开关；能关掉全部主路的HPOUT OPEN也不能只留外接。
- 因此当前软件条件下“自动检测并只外接响”无法可靠实现；硬件自动行为是两边并联且插上时内置自动减小。仍是**需求未满足**，不能宣称独占通过。
- 若必须独占，需要更深入的硬件/内核级工作：查阅MT8167 accdet/音频功放原理图并找到独立内置功放enable GPIO或accdet输入事件；可能需要挂载debugfs查看GPIO或读取内核驱动，不属于已确认安全的ALSA操作，存在误关/硬件损坏风险，需用户另行明确授权。不建议盲写gpio-sysfs或未公开寄存器。

## 重启后进一步只读发现（h2w插头已检测）

- 设备存在 `/sys/class/switch/h2w/name` 与 `state`；在用户说已插入AUX线、重启恢复后读取 `state=2`（非0），证明 MT8167 `1001b000.accdet`（compatible `mediatek,mt8167-accdet`）已经检测到插头/线路类负载，不是完全未检测。
- 原厂 `dingdong` 二进制在 `0x82bf83` 附近包含 `switch/h2w`、`open failed /sys/class/switch/h2w/state`、`CheckLineOutState`、`NotifyLineOutPlugIn`、`NotifyLineOutPlugOut`、`LineOut Plug In, state = %s`、`LineOut Plug Out, state = %s`。这把该插头明确命名为 **LineOut**（输出），并说明原厂守护进程有插拔监测/通知逻辑；原厂二进制 stripped，未进行完整反编译，也没有运行原厂程序做动态验证。
- 重启后、插头状态2时当前混音器仍是：HP Ext Amp Switch=on、HPOUT Mux=AUDIO_AMP、LINEOUT Mux=OPEN、O03/O04/O05/O06皆on、INT ADDA on、功放volume2,2；所有回环/侧音仍关闭。融合宿主没有读取h2w或根据插拔切换音量/路由的代码。
- 结论加强：**这是检测既有硬件事件、配置由原厂软件/驱动处理的 LineOut 输出口；不是融合宿主已经实现的 AUX-IN 输入功能。** 外部音源灌入叮咚内置喇叭没有可用通道证据；若是叮咚→外接音箱，需要用户确认实际出声方向，随后才能评估在融合宿主中补 h2w 监测和安全的输出路由切换。
