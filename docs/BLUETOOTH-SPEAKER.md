# 蓝牙音箱 A2DP SINK（0.13.0）

## 参考与架构

参考 `DINGDONG_蓝牙音箱实现方案与临时验证报告.md` 与 `ddmini-device-2026.12.24-fb7b407.zip` 的 RPC/PTY方案；原厂 `btservice` 负责协议、SBC解码、AVRCP，不自行解码SBC、不改rootfs。

临时验证版由glibc `bt_spk_test` 同时启动 `masd(libmas2)` 直接独占 `hw:0,0`，不能与融合核心的统一混音共存。正式版采用：

```text
手机 A2DP → 原厂 /usr/bin/btservice 解码
  └─ 子进程独有 ALSA_CONFIG_PATH=/data/xiaozhi/bt/asound.conf
     sub2(S16/设备请求) → 原厂libasound plug → 44.1k/2ch/S32_LE原始PCM
     → /tmp/xz-bt/bt.pcm FIFO
→ 融合核心 xz_bt_audio reader → audio_bus::Src::BtAudio（4秒缓冲）
→ Voice/Media/Sendspin/AirPlay/BtAudio 统一求和 → audio_out → hw:0,0
```

- 不启动`masd`，不写`/tmp/masd_vol`，不抢`hw:0,0`。
- glibc助手[bt_audio_helper.c](../bt/bt_audio_helper.c)负责RPC开射频、设名称、使能SINK、可连接可发现、PTY读事件、`sink_start/stop`。核心只fork/exec、读FIFO、监管重启；助手`PR_SET_PDEATHSIG`，退出停射频/子进程并恢复系统`6627_btservice.service`。
- [asound.conf](../bt/asound.conf)包含原厂配置后仅覆盖`pcm.sub2`；不影响核心或其他进程的ALSA。
- 构建：`wsl -d Ubuntu -- bash <repo>/bt/build_helper.sh`（用设备rootfs glibc sysroot）。产物`bt/bt_audio_helper`由`deploy.ps1 -Mode assets/all`安装到`/data/xiaozhi/bt/`。

## 配置、默认与命名

- `bt_speaker=1`默认启用；`0`完全不拉起助手、不碰蓝牙。Web总体功能→媒体播放有“蓝牙音箱（A2DP 接收）”开关，保存并重启生效。
- 与实验性`bt_proxy`互斥：若两者同时配置1，警告并把`bt_proxy`按0处理，避免两个btservice争用。
- 名称规则与DLNA/Sendspin同源：`bt_name`为空自动为`小智音箱-<Wi‑Fi MAC后六位>`；可用`bt_name`显式覆盖。不再使用原厂`/data/misc/bluetooth_name.txt`的临时测试名。
- 本机名称：`小智音箱-158CDE`。旧`JYZ16883`上的临时测试名/程序不属于本机集成，未被修改。

## 音量、静音、duck

- `audio_bus::BtAudio`与Sendspin/AirPlay同级；设备主音量/静音通过全局`device_gain`实时作用，蓝牙帧持续消费，不重建连接。
- 对话/本地提示播放时`xz_bt_audio::set_duck(true)`压到`dlna_duck`（默认20%，150ms ramp），结束恢复100%（300ms）。已接入正常小智`on_wake/on_idle/run`收敛、ESPHome离线提醒保护窗、待激活本地提示/激活码窗口。
- `xz_volume`软件主音量/静音与DLNA/Sendspin/AirPlay共用，不直接改mas流增益，避免双重量化。
- `/api/status.device.bt_audio`上报enabled/running/playing/ducking/pid/frames/pushes/received_frames/silent_frames/restarts/buffer_ms/name/last_error。Web总览与运行状态显示。

## 真机验证（新机 JYZ24290，0.13.0）

- 助手启动日志：`bt_audio_helper starting name=小智音箱-158CDE` → `on_off(1)=0, set_name=0, sink_enable(1)=0, set_cd(1,1,0)=0`。
- 用户手机连接**新名称**并播放，听音确认“新机有声音”。
- 助手日志：`BTMW_A2DP_STREAM_CONFIG fs=44100 ch=2 → sink_start() ret=0 -> ALSA bridge FIFO`，手机地址仅出现在原厂栈日志。
- 进程只有`xiaozhi_aarch64 + bt_audio_helper + btservice`，无`masd`；核心持pcm0p。
- 桥接统计：`playing=true`，3秒新增133,504帧≈44100Hz的1.01倍（实时限速正常），buffer约17–72ms，无restarts/错误。
- Web音量/静音实测：设置为30、静音on/off均由核心日志确认；静音期间蓝牙收到帧仍增长，恢复后正常，最后复位音量52、未静音。
- 首次音频测试后，曾发现同步OTA阻塞导致唤醒延迟数秒至十余秒；已将首次查询和激活轮询全部移后台、本地监听提前启动，仍保留“无网络不播猜测码、只播服务未连接”的规则（见ACTIVATION-WAKE.md）。
- 三路并发（最终核心PID26792）：手机蓝牙音乐 + DLNA在线MP3 + AirPlay同时处于`playing=true`。稳定阶段连续采样DLNA已推时间按实时增长，队列`min/avg/max≈394/415/441ms`，空档0、声卡欠载0；AirPlay缓冲34–54ms，蓝牙缓冲78–92ms，均无错误。CPU总占用约108%，核心两主要线程约51%+41%，btservice约5%，未CPU跑满。
- 并发测试中途（路由器刚重启后）出现过一次WiFi延迟尖峰、DLNA读取超时；待链路稳定后相同三路同时播放持续稳定，用户确认“现在稳定，没有之前断音了”。该现象属于网络/无线链路瞬态，不应误判为音频总线只允许单源。
- 最终进程实测唤醒：三路播放中用户确认“天猫精灵”“小智小智”均即时回应/播报，提示正确，音乐先压低后恢复；核心日志记录`bt_audio: 会话中 -> 蓝牙音乐压到 20%（不暂停）`。小智播本次官方码，天猫精灵播本地离线提醒。

## 已知边界

- 手机端AVRCP绝对音量未单独建模；电话侧音量按键与mas/btservice原生行为可能仍存在，设备主音量/静音/duck统一由融合总线控制。
- 蓝牙功放/辅助音频输出（AUX）是不同通路，本模块不改AUX/混响/灯效。
