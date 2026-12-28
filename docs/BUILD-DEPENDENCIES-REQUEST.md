# GitHub Actions 自动构建所需资料清单

> 发给项目作者确认：MT8516 Speaker Xiaozhi

## 当前状态

- 工作流：.github/workflows/build.yml
- 仓库：https://github.com/winic57/mt8516-speaker-xiaozhi
- WebUI AArch64 已构建成功。
- 主核心 xiaozhi_aarch64、蓝牙助手 bt_audio_helper 尚未接入公共自动构建。

## 主核心缺少的资料

build.sh 强制要求：

    TFLM_SRC=/path/to/tflite-micro
    TFLM_VENDOR=/path/to/tflm-vendor

当前仓库只有 third_party/tflm/LICENSE 和 third_party/tflm/libtensorflow-microlite.a，尚未锁定：

1. tflite-micro 上游地址、精确 commit/tag；
2. 与 libtensorflow-microlite.a 对应的源码版本；
3. 是否有本地修改及完整 patch；
4. third_party/ruy；
5. FlatBuffers headers；
6. gemmlowp；
7. 其他 TFLM 编译依赖及其许可证/NOTICE。

请提供固定 commit 的依赖准备脚本，并对下载内容做 SHA-256 校验。不要使用 main、master 或未锁定的最新版。

## TFLM 静态库需要说明

请确认 third_party/tflm/libtensorflow-microlite.a 的：

- 源码 commit；
- 工具链和版本；
- 完整编译命令；
- SHA-256；
- Apache-2.0 LICENSE/NOTICE；
- 与当前主核心的对应关系。

## 主核心 CI 命令参考

    set -euo pipefail
    export ZIG=zig
    export TFLM_SRC=$GITHUB_WORKSPACE/.deps/tflite-micro
    export TFLM_VENDOR=$GITHUB_WORKSPACE/.deps/tflm-vendor
    export JOBS=2
    sh build.sh clean
    test -x build/xiaozhi_aarch64
    file build/xiaozhi_aarch64
    sha256sum build/xiaozhi_aarch64

成功后上传 build/xiaozhi_aarch64，并同时生成 build-metadata.txt，记录源码 commit、TFLM commit、工具链、参数和 SHA-256。

## 蓝牙助手构建资料

bt/build_helper.sh 需要：

    DINGDONG_SYSroot=/path/to/device-libs

请确认变量名称，并提供目标设备兼容的 sysroot、glibc 版本、动态链接器路径、ALSA/蓝牙厂商库版本、aarch64 工具链版本及每个第三方库的再分发许可。

如果 sysroot 含厂商专有库，不要放入公共仓库或公共 artifact。应使用私有 artifact、私有注入，或作者自己的 self-hosted runner。

## AirPlay 后端（可选）

tools/build_airplay_dingdong_backend.sh 需要：

    X1_AIRPLAY_DIR=/path/to/x1-airplay
    X1_AIRPLAY_BUILD_CACHE=/path/to/cache

还需要 shairport-sync 精确版本/commit、patch、Avahi/D-Bus/NQPTP 版本、工具链、完整源码和许可证材料。未完成许可审查前，不应自动生成或发布 AirPlay bundle。

## 许可证与发布确认

请作者确认：

1. 项目自有代码是否使用 MIT；
2. FAAD2 GPLv2 是否仍静态链接到主核心；
3. FAAD2 采用 GPLv2 完成义务、取得非 GPL 商业授权，或移除/替换后重新构建；
4. DTLN 模型和 deploy/prompts/ 音频是否具备公开再分发授权；
5. TFLM、noise-c、Opus、dr_libs、minimp4 的版本、NOTICE 和许可证是否完整。

## 建议 CI 产物

    xiaozhi_aarch64
    dingdong_webui
    bt_audio_helper（仅在合法 sysroot 可用时）
    SHA256SUMS
    build-metadata.txt
    third-party-build-info.md

## 最小资料包

若只先打通主核心 CI，至少需要：

1. TFLM 精确源码 commit；
2. 匹配的 ruy、FlatBuffers、gemmlowp；
3. 依赖许可证/NOTICE；
4. libtensorflow-microlite.a 构建来源和 SHA-256；
5. 干净 Ubuntu runner 上可复现的依赖准备命令；
6. FAAD2、DTLN、提示音的公开再分发确认，或明确排除清单。

## 安全边界

- 不要把 PAT、SSH 私钥、设备 PSK、Wi-Fi 密码或厂商凭据放进仓库；
- 不要上传真实设备 sysroot、备份、日志和配对文件；
- 依赖必须固定版本并校验哈希；
- Actions 使用最小权限 contents: read；
- 授权和来源确认前，只构建和上传 WebUI，不自动发布主核心或 AirPlay bundle。
