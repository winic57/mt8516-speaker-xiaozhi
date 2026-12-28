# 叮咚 mini2 小智控制台（WebUI）

本目录是 **x1-webui 0.2.3（上游 commit `df65b5d`）** 的叮咚移植版，即引入 0.3.0
“三模式切换（x1va / xiaozhi / airplay）”之前的最后一个纯小智配套版本。

- 看状态：会话状态、音量/静音、网络、AEC、最近 STT/TTS（小智每秒 `POST /api/report`）
- 激活码展示、实时音量/静音控制
- 页面上直接改 `/data/xiaozhi/xiaozhi.conf`（按行改、保留注释、自动备份 `.bak`）
- 重启小智（调用 `/data/xiaozhi/xiaozhi-restart.sh`）
- DLNA / Sendspin 状态卡与配置项、Sendspin 配对码

## 叮咚适配点

- 构建产物改名 `build/dingdong_webui`，版本 `0.2.3-dingdong.1`。
- 默认路径统一到 `/data/xiaozhi/webui/`；重启日志看 `/tmp/xiaozhi-stdout.log`。
- 页面副标题改“叮咚 mini2”；无 X1 的 x1va/airplay 运行模式卡片和 `/api/mode` 接口。
- 端口 8080，不依赖第三方库，静态页面在 `www/`。

## 构建（主机 Git Bash，工作区根目录）

```sh
cd webui && sh build.sh
```

产物 `webui/build/dingdong_webui`，再由根目录 `scripts/strip.sh` 统一 strip 并部署。
部署和开机自启见项目根目录的 `docs/DEPLOY.md`。
