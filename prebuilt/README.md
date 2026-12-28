# 预生成二进制

`bin/` 下均为 Linux aarch64 部署版（已 strip）：

- `xiaozhi_aarch64`：主核心，版本 `0.13.0-dingdong.1`。构建于原项目的最终核心源码快照；`src/` 此后未再变更。依赖目标机原有固件、ALSA、蓝牙服务及用户自行取得的厂商运行库/模型。
- `bt_audio_helper`：A2DP SINK 助手，对应 `bt/bt_audio_helper.c`。
- `dingdong_webui`：WebUI `0.2.7-dingdong.1`，由本发布副本脱敏后的 `webui/` 源码重新构建并 strip。

这些二进制没有经过通用 Linux 发行版/其他硬件验证。不要将预编译厂商标识资源、用户配置或测试日志一并公开。主核心静态含第三方库，分发前阅读根目录 `LICENSE-NOTE.md` 与 `THIRD-PARTY-NOTICES.md`。

AirPlay 第三方 bundle 未预置；仅提供 `deploy/airplay/shim/` 自定义后端源码。
