# 叮咚 mini2 部署、备份与回滚

## 1. 改机前基线

- 设备原 `/data` 完整备份：`backup/ddingdong-new-20261221/data/`，149 个普通文件，约 15.36 MB（含原厂 m4a、旧 ESPHome 资产、WiFi/蓝牙/NVRAM 配置）。
- 校验清单：`backup/device-data-before.sha256`；另有 `backup/ps-before.txt`、`df-before.txt`、`adb-devices-before.txt`。
- **备份含设备凭据，仓库只适合本地保存，不要推到公开远程。**

## 2. 已执行的清理（释放空间）

清理前 `/data`：12956 KiB 总量，已用 6940，余 6016 KiB。只删除以下已备份内容：

1. `/data/esphomevoice/`（旧 ESPHome 静态助手/模型/提示音/日志）与 `/data/esphome_sat.conf*`。
2. `/data/audio/`（旧方案 musl aplay、诊断工具、脚本、测试音/旧日志；旧 V9 守护进程常驻内存，重启后由新 `uart` 接管）。
3. `/data/dingdong/vbox/ring/woman/*.m4a`（用户授权的原厂提示音，约 1.86 MiB）。保留 `/data/dingdong/vbox/ivw`、factory 备份、NVRAM、WiFi/蓝牙配置。

清理后余约 11.48 MiB；部署核心+提示音+唤醒库/模型+AEC 模型+WebUI 后余约 **5.78 MiB**（`df -k /data` 实测 5916–6192 KiB 随日志小幅变动），日志轮转 256 KB，stdout 进 `/tmp`。

## 3. 部署内容

| 设备路径 | 内容 |
|---|---|
| `/data/xiaozhi/xiaozhi_aarch64` | stripped 核心，2,069,200 B（未 strip 20,389,512 B 留作符号） |
| `/data/xiaozhi/vendor/` | `libwakeup_sync_api.so` 1,400,632 B；`wakeup.v5.0.5.0715.bin.x1` 2,113,479 B |
| `/data/xiaozhi/aec/dtln_aec_128_1.tflite` | 1,996,600 B；模型2未使用不部署 |
| `/data/xiaozhi/prompts/` | 音量/唤醒音 + activation 12 个 WAV |
| `/data/xiaozhi/wake_words.conf` | 6 个唤醒词 |
| `/data/xiaozhi/xiaozhi.conf` | 模板+设备配置；最终机 `full_duplex=1 sendspin=1 dlna=1 aec=1 webui_url=http://127.0.0.1:8080` |
| `/data/xiaozhi/webui/` | `dingdong_webui` stripped 266,680 B、www 3 文件、`webui.conf` |
| `/data/xiaozhi/boot_init.sh` 等 | 开机初始化 + 启停脚本 |
| `/data/dingdong/factory/uart` | 新 `xz-uart`；旧 V9 保存为同目录 `uart.before-xiaozhi` |

小备份 `/data/xiaozhi/xiaozhi.conf.bak-pre-sendspin`、`.bak-pre-full`、`.bak-pre-webui` 为单键修改前备份，保留。

## 4. 部署脚本

`deploy\deploy.ps1` 仅用 Windows PowerShell + `D:\adb\adb.exe`，默认不指定序列号（重启后变化）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File deploy\deploy.ps1 -Mode runtime   # 原子更新 strip 核心
powershell -NoProfile -ExecutionPolicy Bypass -File deploy\deploy.ps1 -Mode assets    # 提示音/库/模型/词表；已有配置不覆盖
powershell -NoProfile -ExecutionPolicy Bypass -File deploy\deploy.ps1 -Mode webui     # 更新控制台二进制/www/首次 conf
powershell -NoProfile -ExecutionPolicy Bypass -File deploy\deploy.ps1 -Mode boot      # 更新启停脚本和 uart 钩子，不自动重启
```

每个文件按字节数核对；脚本不删除原厂音频，不整份覆盖设备已有配置。`-Reboot` 才会重启。

## 5. 开机链

1. 原厂 `production_test.sh` 在出厂分支启动 `/data/dingdong/factory/uart`（新 `xz-uart`，3596 B）。
2. 先清 `test_factory_dingdong.bin`，再后台执行 `/data/xiaozhi/boot_init.sh`，同时 `xz-uart` 重连 WiFi、守护 adbd。
3. `boot_init.sh`：停 appmainprog → PPC 初始化（`ppccli` 偶发不返回，10 s 强杀但复位已下发）→ 7 条路由 → 读回 7/7 → 等网络 → 启动 `dingdong_webui` → 启动 `xiaozhi_aarch64` → 存活确认 → 写 `.boot_ready`。
4. 冷启动实测约 uptime 45 s 两者就绪；`/data/healer.log` 记录 `xz-uart`、`xz-boot`；业务日志 `/data/xiaozhi/xiaozhi.log`；原生 stdout `/tmp/xiaozhi-stdout.log`、`/tmp/webui-stdout.log`。

## 6. WebUI 使用

浏览器打开 **http://<lan-ip>:8080/**（设备 IP 可从 `adb shell ifconfig wlan0` 或路由器获取；仅内网，无鉴权）。
`/api/health`、`/api/status`（`alive/age_ms/device`）、`/api/config` GET/POST、`/api/volume`、`/api/restart`、`/api/wavs`；**无 `/api/mode`**。
重启按钮调用 `/data/xiaozhi/xiaozhi-restart.sh`；改配置保存后需重启小智。

## 7. 回滚

- **仅回滚 WebUI 更新/停用**：`adb shell 'killall dingdong_webui'`，新 `boot_init` 下次仍会启动它；要永久停用可在确认小智正常后改名 `/data/xiaozhi/webui/dingdong_webui`，并在 `xiaozhi.conf` 将 `webui_url=` 留空（不删其它文件）。
- **回到移植前旧 ESPHome 环境**：先 `adb shell 'killall xiaozhi_aarch64 dingdong_webui'`；把主机 `backup/ddingdong-new-20261221/data/` 里的 `audio/`、`esphomevoice/`、`esphome_sat.conf*`、`dingdong/vbox/ring/woman/*.m4a` 推回 `/data` 原相对路径；用 `/data/dingdong/factory/uart.before-xiaozhi` 覆盖 `uart`（或推回备份里的 `uart`），恢复权限 777、`sync`、重启。备份内 V9 会重新执行旧 `/data/audio/boot_init.sh`。
- **回滚这次部署到仅保留已移植小智**：删除 `/data/xiaozhi` 即可停止更新后的服务；`uart` 若仍为新版会找不到 `boot_init.sh` 不再拉起助手，ADB/WiFi 守护仍在（旧版 uart 可用 `.before-xiaozhi` 恢复）。
- 不改 rootfs，所以任何回滚都无需刷固件/分区。

## 8. 现场日志

`adb shell 'tail -n 50 /data/healer.log'`、`adb pull /data/xiaozhi/xiaozhi.log`、`adb shell 'tail -n 30 /tmp/xiaozhi-stdout.log'`、`adb shell 'tail -n 20 /tmp/webui-stdout.log'`。
重启后序列号会变（本次观察 JYZ30996 → JYZ45 → JYZ14157），统一用 `adb devices` 动态发现。
