# 待激活唤醒与HA离线本地反馈（0.12.7）

## 交互规则

待激活时不再自动循环播报激活码，也不静默丢弃其他唤醒：

- **保持安静待机**：HTTP/WebUI和日志照常显示激活码；不连接小智服务器、不上传音频。
- **“小智小智”唤醒**：仅本地唤醒引擎命中后播报一轮“激活码+6位数字”；播放期间/尾音保护窗内的重复回调不叠加。再次明确唤醒可在结束后再播一轮。
- **“天猫精灵”唤醒**：这是配置给ESPHome语音助手路由的词。未激活时ESPHome/HA服务不可用，对齐X1VA既有本地反馈设定：先播本地唤醒回应“在呢”，再排队播X1原始离线提示`offline.wav`。已激活但HA未连接/未订阅时同样本地提醒，不回落小智。
- 静音时不播报、不强制解除静音；音量键/静音键继续生效。
- 绑定成功后停止待机采集线程、丢弃边界旧事件，复用已初始化会话继续正常联网。播放“绑定成功”的既有行为保留。

## 实现

- `Session::start_wake_monitor()`：仅启动采集线程喂厂商唤醒引擎，不启动编码/网络线程；`stop_wake_monitor()`停止并join采集，保留唤醒引擎供后续正常会话复用。
- `main_xz.cpp`待激活循环消费唤醒事件，按`wake_words.conf`里的中文名解析拼音区分路由：小智词→`xz_activate_voice::play_round()`一轮；ESP词→`prompt::play_wake()+prompt::play_offline()`。
- `xz_session.cpp`正常会话的`start_esp_route()`在`esphome::begin_voice()`失败时，不再只记warning，也播放同样的本地提醒。
- `deploy/prompts/offline.wav`直接使用`<upstream-x1>\x1-voice-assistant\assets\offline.wav`原资源（85,326B，SHA-256 `0DFDB58E2EB26B41B6F4909980F8F8D4F00452F04F92CCCCCEC1C8C669689B63`，24kHz单声道PCM，约1.78秒），未自行合成替换；`deploy.ps1 -Mode assets/all`会部署。
- 版本`0.12.7-dingdong.1`。

## 真机验证（新机，MAC <device-mac>）

修复前日志证明引擎识别到了“天猫精灵”（score 0.752/0.738/0.606），是旧过滤器静默丢弃；同时未激活时ESPHome后端未启动。

修复后实测核心日志：

```text
activation: 唤醒监听已启动：小智小智(xiao zhi xiao zhi)播激活码；天猫精灵(tian mao jing ling)播服务未连接提醒；不联网不上传
activation: HA离线提示音 offline.wav 就绪（1775 ms）
22:30:50 activation: tian mao jing ling唤醒命中 score=0.778；ESPHome/HA未激活服务不可用 -> 本地提醒（在呢874ms + offline.wav 1775ms）
22:31:01 activation: tian mao jing ling唤醒命中 score=0.888；...本地提醒...
22:31:11 activation: 小智唤醒命中 word=xiao zhi xiao zhi score=0.684 -> 播报激活码1次
22:31:11 activation: 已播报1次激活码（本轮不再重复；再次唤醒可重播）
22:31:21 activation: tian mao jing ling唤醒命中 score=0.752；...本地提醒...
```

用户听音确认：天猫精灵先回应，再播服务未连接提示；小智唤醒播报激活码一次。日志未出现自动循环播报。

边界：已激活且HA在线的ESPHome路由成功路径未改动；已激活但HA离线分支已接线/编译，新机尚未激活，后续绑定后仍需在HA断开场景实测。

## 0.13.0：网络等待不再阻塞本地反馈

- 首次`xz_ota::query()`与待激活`xz_ota::activate()`都放后台线程；主循环从初始化后立即服务本地唤醒、duck、闹钟、声纹、声学校准和LED。重试退避10秒也不再用阻塞`sleep(10)`。
- 本地监听在首次OTA查询前启动，待机提示音与激活素材提前加载；首次上报`connecting`，官方确认未绑定后上报`waiting + 本次激活码`。OTA确认已绑定则停止待机监听、丢弃边界旧事件，正常会话复用同一个已初始化的`Session`。
- **不缓存、不猜测激活码**。网络/OTA尚未返回本次结果时，小智词也只能播本地“服务未连接”提醒；只有本次官方返回激活码后才播6位码。绑定成功清理状态，不存在离线码文件。
- 待激活提示音（激活码或ESP离线提醒）期间调用`xz_bt_audio::set_duck(true)`，同样压低DLNA/Sendspin/AirPlay；提示播完且Voice队列清空后恢复。正常会话的ESP离线提醒用`prompt_duck_until_ms_`保护窗维持duck。
- 2026-12-26真机：同MAC旧机同时在线导致DNS失败时，新核心仍即时响应；路由器重启/旧机离线后官方恢复返回`<activation-code>`。最终0.13.0进程下，蓝牙+其他媒体播放时用户确认“天猫精灵”“小智小智”均即时回应、提示正确、音乐先压低再恢复；日志见`bt_audio: 会话中 -> 蓝牙音乐压到 20%（不暂停）`。
