# 叮咚 mini2 · 小智 / ESPHome / 多协议音频融合移植版

> 开源发布快照 · 客户端版本 `0.13.0-dingdong.1` · WebUI `0.2.7-dingdong.1`
> 打包日期：2026-12-27 · 仅包含叮咚 mini2（aarch64 Linux）相关项目；不包含其他设备项目。

这是一个把开源小智语音客户端、Home Assistant ESPHome 语音/API、DLNA、Sendspin（Music Assistant）、
AirPlay 2 接收与蓝牙音频/语音反馈融合到叮咚 mini2 的实验性移植工程。不是天猫、百度或上游项目的官方发行版。
设备部署具有改机/刷机风险；请仅用于你拥有或获授权的设备，并自行备份分区与用户数据。

## 压缩包内容

```text
README.md                  本说明
RELEASE-MANIFEST.json      发布范围、版本、排除项、生成二进制哈希
SHA256SUMS                 包内文件 SHA-256 清单
THIRD-PARTY-NOTICES.md     第三方来源、许可证提示及未包含资产
LICENSE-NOTE.md            项目许可证尚待维护者选定（发布前必读）

src/                       小智/ESPHome/媒体服务/音频总线核心 C++ 源码
webui/                     WebUI C++ 源码、网页资源、构建脚本、配置模板
bt/                        蓝牙音频助手 C 源码与便携构建脚本
deploy/                    部署脚本、配置模板、启动/停止脚本、AEC 模型、提示音、AirPlay自定义后端源码
scripts/                   交叉构建、strip、唤醒探针构建脚本
tools/                     协议探针、测试、音频/声纹辅助工具、可选工厂烧录工具源码
third_party/               随源码保存的 Opus、FAAD2、noise-c、dr_libs、minimp4、TFLM静态库
docs/                      移植、部署、协议、测试与问题排查文档（已脱敏）
prebuilt/bin/              与本次源码快照对应的已 strip aarch64 二进制（见下）
```

### 预生成二进制

| 文件 | 版本/来源 | 说明 |
|---|---|---|
| `prebuilt/bin/xiaozhi_aarch64` | `0.13.0-dingdong.1` | 主核心部署版（stripped）。包含语音、ESPHome/HA、DLNA、Sendspin、AirPlay统一音频接收、蓝牙功能 |
| `prebuilt/bin/dingdong_webui` | `0.2.7-dingdong.1` | WebUI HTTP 服务，stripped；本包中从脱敏后的网页源码重新构建 |
| `prebuilt/bin/bt_audio_helper` | 蓝牙助手 | glibc aarch64 辅助程序，配合设备蓝牙服务与 PCM FIFO |

二进制是 Linux **aarch64**，不能在普通 x86 Windows/Linux 主机直接运行。它们对应本包源码快照，但不是通用发行版：
运行还依赖目标设备原有固件/内核/驱动、ALSA、蓝牙厂商服务以及你自行合法取得的运行资源。
设备上的原始固件、分区备份、用户配置、Wi-Fi 凭据、配对令牌、私钥与日志**没有包含**。

**未随包提供的运行/构建资产：**

- `deploy/vendor/` 中的思必驰/厂商唤醒与 VAD 动态库、模型：属第三方专有资源，发布包主动排除。请从自己设备的合法来源或厂商授权取得，放在设备部署目录；缺失时核心的相关语音功能会降级或无语音识别。
- 完整 AirPlay bundle 中的 shairport-sync、avahi-daemon、dbus-daemon、nqptp 预编译 ELF：含第三方/修改过的 GPL/LGPL 等组件，且本快照未收齐其完整对应源码、构建依赖与许可文件，因此不把预编译 bundle 放进公开包。叮咚自定义 `audio_dingdong.c` 后端源码、配置和构建脚本已包含；请在你的法律/许可审查后用自编组件生成 bundle。
- 工厂烧录工具的设备备份证据、设备专属报告及厂商 LK/UBI 工具二进制：含设备/实验信息或第三方再分发限制，已排除。`tools/provision/` 仅保留项目自有 Python 源码/测试，且需要你自己的备份和合法工具才能使用。
- 运行需要的 TensorFlow Lite Micro 外部头文件树、flatbuffers/gemmlowp、Zig 工具链、strip 工具、x1-airplay 构建缓存不在包内；`third_party/tflm/libtensorflow-microlite.a` 静态库与源码内头文件线索随包保留以便审计。

## 主要功能

- **语音与路由**：本地 Vendor 唤醒引擎；小智小智、天猫精灵唤醒路由；离线/断网本地提醒；AEC、连续对话、物理键、灯效与闹钟。
- **Home Assistant**：本地 ESPHome Native API 模拟、Voice Assistant TCP API audio、HA 实体、状态上报与独立本地服务。它不是运行在 ESP32 上的原版 ESPHome。
- **媒体融合**：统一 `audio_bus` 混音、设备主音量/静音/duck；DLNA/DMR（WAV/MP3/AAC/FLAC 解码、播放控制与 Seek）；Sendspin/Music Assistant 同步播放；AirPlay 2 经自定义 shairport 后端输出到统一总线。
- **WebUI**：核心/WebUI配置、音量、状态、媒体、声纹、校准、闹钟等控制台。
- **蓝牙**：A2DP SINK 蓝牙音箱助手；实验性 ESPHome 被动 BLE 广播代理默认关闭，不外设 GATT 配网。
- **可靠性**：音频线程边界、ALSA deadline/自愈、配置校验、多协议状态/队列/锁、部署脚本和大量真机回归记录。工程仍在演进，详见脱敏后的 docs；历史记录中的“待验证”不会因为打包而自动变成已验证。

## 从源码构建（Linux / WSL / Git Bash）

构建脚本是为主机交叉编译设计的，设备本身不包含编译器。需要安装 Zig `0.17.1`；推荐通过 `ZIG=/path/to/zig` 指定可执行文件（或保证 `zig` 在 PATH 中）。

### 1. 主核心

```sh
export ZIG=/path/to/zig
export TFLM_SRC=/path/to/tflite-micro        # 需含 third_party/ruy 等兼容头文件
export TFLM_VENDOR=/path/to/tflm-vendor      # 需含 flatbuffers-src/include、gemmlowp
JOBS=4 sh build.sh
```

产物：`build/xiaozhi_aarch64`。交叉目标为 `aarch64-linux-gnu.2.23`。构建脚本只读引用 vendored 的 Opus/FAAD2/noise-c 等源码并生成对象/版本头到本目录 `build/`。
如果外部 TFLM 头文件不可得，可参考随包 `prebuilt/bin/xiaozhi_aarch64`，但不要把它当作可复现证明。

### 2. WebUI

```sh
cd webui
ZIG=/path/to/zig sh build.sh
```

产物：`webui/build/dingdong_webui`。仅需 Zig 与随仓库 C++ 源码，网页资源由构建过程嵌入/读取，详见 `webui/README.md` 与构建脚本。

### 3. strip 部署版

```sh
STRIP=/path/to/aarch64-linux-musl-strip sh scripts/strip.sh
```

默认取 PATH 里的 `aarch64-linux-musl-strip`。生成的 stripped 二进制更适合部署到小容量 `/data`；未 strip 文件可留作调试。

### 4. 蓝牙助手（可选）

需要 `aarch64-linux-gnu-gcc`、`aarch64-linux-gnu-strip/readelf`，以及兼容叮咚 glibc 的设备动态库根：

```sh
DINGDONG_SYSROOT=/path/to/device-libs bash bt/build_helper.sh
```

### 5. AirPlay 自定义后端（可选，需要外部 x1-airplay 构建环境）

`deploy/airplay/shim/audio_dingdong.c` 是叮咚自定义 shairport-sync 输出后端源码，实现 S32/44.1k FIFO、共享内存 delay/stats/flush。
`tools/build_airplay_dingdong_backend.sh` 为构建参考，需设置 `X1_AIRPLAY_DIR`、`X1_AIRPLAY_BUILD_CACHE` 并与兼容的 shairport-sync 源码/补丁、工具链配套。发布包不含第三方 shairport-sync 完整源码或预编译 bundle；未完成对应第三方许可审查前请勿公开分发自编 bundle。

## 运行部署概要

原始部署脚本面向 Windows ADB + 已授权改机的叮咚设备，设备 root 路径为 `/data/xiaozhi`，运行时目录 `/tmp/xz-airplay-unified` 等。部署前必须备份你的设备原始分区和配置；不要覆盖他人的设备。

- 核心部署文件名 `/data/xiaozhi/xiaozhi_aarch64`（`chmod 755`）。
- WebUI `/data/xiaozhi/webui/dingdong_webui`，静态页面在 `/data/xiaozhi/webui/www/`。
- 蓝牙助手 `/data/xiaozhi/bt/bt_audio_helper`，具体路径/启动以 `deploy/` 脚本为准。
- 配置、声纹库、提示音、设备身份/PSK 等由用户从自己设备或上游合法资源准备；本包不提供任何真实设备凭据。
- 首次上电与不同固件版本可能涉及 root/刷机、UART 启动等高风险操作，相关脚本仅供参考，不构成自动越狱或通用移植承诺。

## 隐私与再分发注意

本包是重新生成的干净发布树，不包含 `.git` 历史、`backup/`、`artifacts/`、开发日志、配对码、PSK、Wi-Fi 配置或设备备份。原工作仓库的 Git 历史中曾跟踪过设备备份/内部资料，**不要直接把原仓库连同历史推到公共平台**；建议以本包为初始提交或重新初始化干净仓库。

根级 `LICENSE` 仅对项目自有且已获授权的代码和文档授予 MIT 许可，不覆盖任何第三方组件、模型、提示音、预编译库或厂商资产。特别是：FAAD2 GPLv2 静态链接代码及包含它的二进制不随 MIT 授权；公开发布前必须移除/替换、按 GPLv2 完成对应义务，或取得有效非 GPL 授权。DTLN 模型、prompts、TFLM 和 noise-c 的许可/来源仍待核验。请先阅读 `LICENSE-NOTE.md`、`THIRD-PARTY-NOTICES.md` 和 `third_party/PATCHES.md`。在所有发布门槛完成前，本包只是合规审计候选/源码快照，不是可直接公开发布的完整 MIT 发行版。

## 参考

- ESPHome 协议和 HA Native API 属于各自上游项目；本仓库的 ESPHome 兼容层为独立实现。
- Shairport-sync / Avahi / D-Bus / NQPTP、Opus、FAAD2、noise-c、dr_libs、TensorFlow Lite Micro、DTLN、思必驰唤醒/VAD 等归各自作者所有。
- 详细技术记录见 `docs/`；脱敏仅替换开发机路径、测试设备地址/MAC/激活码等，不改变技术结论。
- WebUI 默认仅绑定 127.0.0.1；部署前必须设置非空高熵 web_token，部署脚本会拒绝空 token。
