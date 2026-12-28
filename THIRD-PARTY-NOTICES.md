# 第三方组件、模型与素材声明

本文件不是完整法律审计或法律意见，也不授予任何额外权利。各上游组件版权归原作者所有。**根级 `LICENSE` 的 MIT 许可不覆盖下表第三方内容，除非相应权利人另有明确许可。**

| 组件/资产 | 位置 | 可见许可/来源信息 | 发布处理 |
|---|---|---|---|
| Opus 1.4 | `third_party/opus-1.4/`, `opus-1.4.tar.gz` | BSD 风格三条款许可，保留 `COPYING`、`AUTHORS` | 随源码保留；主核心静态编入 Opus |
| FAAD2 | `third_party/dlna/faad2-master/`, `faad2.tar.gz` | GPL v2；`COPYING` 注明禁止非 GPL 使用 | 保留源码及声明；**会影响项目许可证/二进制分发选择** |
| noise-c | 构建引用/相关第三方文件（当前树须逐项核对） | 当前材料不足以完成准确的许可证、版本和修改记录核验 | **待核验。** 在核验前不得把 noise-c 或合并产物表述为 MIT |
| dr_libs（dr_flac/dr_mp3/dr_wav） | `third_party/dlna/dr_*.h` | 文件头/尾部：Public Domain 或 MIT-0 双选 | 保留原文件许可声明 |
| minimp4 | `third_party/dlna/minimp4.h` | 文件头声明 public domain | 保留原文件声明 |
| TensorFlow Lite Micro 静态库 | `third_party/tflm/libtensorflow-microlite.a` | 随包 `third_party/tflm/LICENSE` 为 Apache-2.0 | **待核验。** 需确认准确源码版本、NOTICE/归属、构建输入和二进制对应关系；不是 MIT |
| DTLN AEC 模型 | `deploy/aec/dtln_aec_128_1.tflite` | 来源/许可需确认 | **待核验。** 如无法确认再分发权，必须移除或替换 |
| 提示音/激活码语音 | `deploy/prompts/` | 未建立逐文件来源、版权和许可记录 | **待核验。** 无证明则移除或替换；不能推定可再分发 |
| ESPHome / Home Assistant 协议与名称 | 源码/文档引用 | 各自上游项目 | 本项目为兼容/模拟实现，非官方产品；不包含其官方源码副本 |
| 叮咚自定义 AirPlay 后端 | `deploy/airplay/shim/audio_dingdong.c`, `tools/build_airplay_dingdong_backend.sh` | 项目自有适配代码，参考同机另一项目设计；依赖 GPL shairport-sync 接口 | 只公开源码与构建参考，不包含 shairport-sync 完整源码或预编译 bundle |
| shairport-sync / Avahi / D-Bus / NQPTP ELF | 原工作区 bundle，不在包内 | 多个第三方 GPL/LGPL/其他许可 | 已排除；需用对应源码和许可材料自行重建 |
| 思必驰/Vendor 唤醒库、VAD 库与模型 | 原 `deploy/vendor/`，不在包内 | 第三方专有 SDK/模型，未见公开再分发许可 | **已排除**；用户从合法授权来源自行部署 |
| MTK/LK/UBI 厂商刷机工具与二进制 | 原 `tools/provision/vendor/`，不在包内 | 厂商/第三方工具，再分发权未核实 | **已排除** |
| 工厂烧录证据/日志/完整设备备份 | 原 `backup/`, `artifacts/`, `tools/provision/evidence/` | 含个人设备资料、日志或潜在凭据 | **已排除，且不进入发布 ZIP** |

## 发布者检查清单

- 确认每个随包资产的所有权或再分发许可；无依据的私有素材不要公开上传。
- 确认根级 MIT 仅覆盖项目自有代码，**不覆盖第三方组件**。
- 处理 FAAD2：移除/替换、完成 GPL-2.0 对应义务，或取得有效非 GPL 授权。包含 FAAD2 静态链接代码的二进制不得仅按 MIT 发布。
- 核验 DTLN 模型、prompts、TFLM 和 noise-c 的来源、许可与再分发权。
- 为 TFLM/Opus/noise-c 等二进制保留许可证/版权声明；必要时提供对应源码或书面要约（以实际许可证要求为准）。
- 注意项目名称、ESPHome、Home Assistant、Apple AirPlay、Music Assistant 等是各权利人的名称/商标；描述兼容性时避免暗示官方认证。
- 不要把原仓库 `.git` 历史、本机 `backup/`、测试日志或用户凭据上传到公共仓库。

## 发布包脱敏处理

发布副本只做了机械式隐私清理：移除备份/日志/证据与厂商二进制，将部分开发机绝对路径改为占位符，将网页默认 HA 示例地址改为 `homeassistant.local`，并替换示例中的私人局域网地址、设备 MAC/激活码。源码行为不因这些文档/默认值替换而改变。发布前仍建议维护者人工复核文档和示例配置。
