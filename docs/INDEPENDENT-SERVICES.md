# 独立功能与激活/会话解耦审计（0.12.9-dingdong.1）

## 原则

小智官方账号是否已绑定，只应决定小智云服务是否可用；不能阻断本机媒体接收、本地闹钟、Web控制台、按键/LED、声纹管理和声学校准等独立能力。正常会话启动后也不得重复启动这些单例服务。

## 发现的耦合

原`main_xz.cpp`把`xz_dlna::start / xz_sendspin::start / xz_airplay::start`放在`session.start()`之后；未激活时流程停在OTA激活循环，三服务永远不启动。进一步审计发现：

- `xz_alarm::tick()`只在`Session::run()`：未激活时Web能添加/删除，但调度不消费。
- Web声纹命令`/tmp/xiaozhi-vp.cmd.*`只在`esphome::tick()`消费；`voiceprint::tick()`与采集只在正常会话运行。
- 声学校准请求`acoustic_calib::take_request()/tick()`只在`Session::run()`处理；待激活只有原始采集喂入，没有请求调度。

## 修复

- `main_xz.cpp`：三个媒体服务在进入OTA前启动一次；`MediaServicesGuard`保证OTA失败/信号退出也停止后台线程，正常退出仍按Sendspin→AirPlay→DLNA→Session顺序停止。
- 待激活循环每100ms服务本地能力：
  - `esphome::poll_local_commands()`（仅抽出本地Web声纹命令轮询，不代表启动ESPHome后端）；
  - `voiceprint::tick()`；监听采集线程仅在录入/试识别窗口将6个麦克风原始信号降混为16k mono喂声纹，正常待机和播放不跑；校准期间不与声纹争用；
  - `acoustic_calib::tick()`、消费请求，按待机/未静音/无声纹任务/无媒体与提示音的条件启动；采集期间静音或媒体介入则中止；
  - `xz_alarm::tick()`，本地到期响铃与Web计划管理独立运行。
- `sendspin`默认改为启用：`Config`默认1、解析缺省/非法回退1、部署模板`sendspin=1`；DLNA原本默认1，AirPlay自启由`/data/xiaozhi/airplay/autostart`控制，新机已存在并冷启动验证。

## 冷启动真机验证（新机未激活，activation=waiting，code=<activation-code>）

版本`0.12.9-dingdong.1`，整机冷启动与随后核心重启均确认：

| 功能 | 实际证据 |
|---|---|
| WebUI | `0.2.6-dingdong.1` PID691，`<lan-ip>:8080`正常 |
| DLNA | 核心日志`dlna: HTTP 就绪（8090/tcp）`、`SSDP 就绪（1900/udp）`、`已启用`；API `enabled=true,state=NO_MEDIA_PRESENT` |
| Sendspin | `已启用（listen 8928，sync=1）`；API `enabled=true,running=true,connected=true,server=Music Assistant` |
| AirPlay | 核心`统一音频接收已启动`/FIFO就绪；独立dbus/avahi/nqptp/shairport/看门狗进程在；`GET /api/airplay` → `active=true,mode=airplay_unified,autostart=true`；API `running=true,frames`增长 |
| 本地闹钟 | 未激活时通过Web添加`23:59 daily 审计临时`，核心日志`alarm: 已添加 id=1...`，API列表可见；删除后列表/持久文件清空。未专门等待分钟边界做自动响铃测试。 |
| 声纹管理 | 未激活时Web下发`action=test`，核心日志`voiceprint/web: 试识别被拒绝: 还没有录入任何声纹`，证明命令被消费且未创建模板；待激活真实录入/试识别的声学质量尚未做用户听音验收。 |
| 声学校准 | 未激活时Web请求已进入新待机服务；当时AirPlay正在播放，状态返回`校准未开始：正在播放媒体/提示音，请先停止`，证明独立消费且安全门控生效；未在未激活状态完成一次空闲扫频。 |
| 按键/音量/LED/AUX | 原本就在main级/独立守护运行；AUX仓库版冷启动PID664生效，音量/静音/灯效沿用原路径。 |

## 仍存在的边界

- **ESPHome/HA语音助手与BLE代理**：`esphome::start()`及`bt_proxy`仍只在正常`session.start()`之后启动，未激活时不提供HA语音或BLE代理连接。原因是HA语音上行与唤醒/AEC/编码线程共享音频流水线，需要单独的“无小智云会话的本地语音运行模式”才能安全解耦；本轮没有把它伪装成已独立。
- 上述本地管理/校准验证只针对待激活新增服务接线；声纹训练模型质量、校准测量精度和闹钟自动响铃仍以各自原功能文档为准。
