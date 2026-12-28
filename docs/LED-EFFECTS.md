# 灯环待机灯效与静音红灯修复 — 2026-12-26

## 交付范围

用户要求继续推进未完成的灯效。本轮交付 **Web控制台待机灯效**：12颗RGB常亮、呼吸、旋转流光、环形彩虹、颜色/软件亮度、恢复跟随语音、持久化到设备。不包含HA `light` 实体，也未做音乐频谱/自定义逐灯编程。

- 核心 `0.12.0-dingdong.1`，stripped 2,365,096 B，SHA-256 `B0B4DDA1BB9431337797E8C85B4ECEED61C7614D7BE2574DDA4C2CCFDAD9BF9B`。
- WebUI `0.2.4-dingdong.1`，stripped 303,704 B，SHA-256 `F7215CCC088C022597EF264FEEDD704FE5977756B987EC35D3D67DA5F1E6E9A2`。

## 设计

优先级（高→低）：

1. 静音：红灯，覆盖一切；
2. 语音/会话状态：连接青、聆听蓝、播报绿、错误橙等原有策略；
3. 音量条：按键/调节时临时显示约2秒；
4. 待机灯效：仅在 Idle、未静音时显示。

因此手动灯效不会掩盖静音或语音状态；语音结束/解除静音回到Idle后自动恢复所选灯效。`auto`为原行为：待机全灭。

效果：

- `solid` 常亮：所选RGB按亮度缩放后全环显示。
- `breathe` 呼吸：复用 `led::breathe`，约1.1秒一周期，保留30%底亮避免全灭。
- `spin` 旋转流光：复用 `led::spin`，12颗环上彗星头部+两级渐暗尾迹。
- `rainbow` 环形彩虹：新增 `led::set_colors` 写12颗独立BGR，按HSV每颗间隔30°并逐帧旋转，软件亮度0..100。

核心主循环每约50ms推进动画帧（`led_policy::tick` 同时覆盖激活循环与Session实时循环）。动画是软件逐帧写84字节帧，不是硬件PWM；亮度0..100为RGB缩放。

## Web接口与持久化

- `GET /api/led`：返回 `{ok,effect,r,g,b,brightness,visible}`，来自核心每秒上报的 `device.led`。
- `POST /api/led`：表单 `effect=auto|solid|breathe|spin|rainbow&r=0..255&g=0..255&b=0..255&brightness=0..100`。WebUI校验范围，通过原子小文件 `/tmp/xiaozhi-led.cmd.*` 投递给核心；不向WebUI开放宿主端口。
- 核心 `led_policy` 每150ms轮询命令，设置并持久化 `/data/xiaozhi/led.conf`（约74字节，`effect/r/g/b/brightness`，写临时文件后rename）。
- 启动时 `led_policy::init("/data/xiaozhi/led.conf")` 加载。文件不存在默认auto。用户最终已恢复auto，文件保留为显式默认值。
- Web页面新增“灯环待机灯效”卡片：效果下拉、颜色选择器、亮度滑条、应用灯效、恢复跟随语音、当前设置状态。

## 真机验证（用户目视确认）

1. 核心/WebUI部署并真实冷启动后版本正确，`GET /api/led` 初始 `effect=auto,visible=false`。
2. `POST solid r=255,g=120,b=20, brightness=65` → GET/report `visible=true`、文件effect=solid；用户确认 **12颗橙色常亮、亮度正常**。
3. `POST breathe r=0,g=100,b=255, brightness=100` → 用户确认 **蓝色呼吸正常**。
4. `POST spin r=0,g=255,b=90, brightness=85` → 用户确认 **绿色流光旋转及尾迹正常**。
5. `POST rainbow r=0,g=255,b=90, brightness=80` → 用户确认 **12颗彩虹渐变并整体旋转正常**。
6. 重启持久化：整机冷启动后核心日志 `led: 加载待机灯效 rainbow rgb=0,255,90 brightness=80`，GET `visible=true`；用户确认 **重启后自动恢复彩虹旋转**。同次冷启动AirPlay仍自动运行（`active=true,autostart=true`），`bt_proxy=0`。

### 发现并修复的原有静音灯缺陷

首次Web静音时核心状态 `muted=true,led.visible=false`，但用户看到的是上一帧彩虹残留而非红灯。日志只有`report: webui 设置静音 1`，没有`led: muted (red)`。

根因：`xz_report::apply_command` 直接调用 `xz_volume::set_mute()`，漏掉 `led_policy::refresh()`；HA媒体命令在 `esphome_backend.cpp` 的 MUTE/UNMUTE 也有同样遗漏。物理键和MCP路径原本已调用refresh。

修复：

- Web静音状态变化后调用 `led_policy::refresh()`；
- HA媒体MUTE/UNMUTE后调用 `led_policy::refresh()`；
- 激活阶段强制解除静音后刷新。

重新构建部署并重启复验：

- 保存的彩虹开机自动显示（用户确认）。
- Web静音：日志出现 `led: muted (red)`，GET `visible=false`；用户确认 **灯环变为静音红灯**。
- Web解除静音：日志 `led: unmuted, restore mode=0`，GET `visible=true`；用户确认 **自动恢复彩虹旋转**。

最终已将灯效恢复 `auto`（GET `visible=false`，文件effect=auto），核心idle、vol52、muted=false，真实HA/Sendspin在线，AirPlay `active=true,autostart=true`。

## 尚未完成

- 没有ESPHome/HA原生 `light` 实体；当前灯效通过本机Web控制台管理，HA可读现有语音/音量状态但不能直接设置颜色/灯效。
- 无音乐节拍/频谱联动、速度滑条、逐灯自定义图案或硬件PWM调光。
- HA MUTE/UNMUTE路径已同步修复并编译部署，但未单独用真人目视重复一轮；Web静音与解除已真机目视通过，二者共用同一refresh逻辑。
