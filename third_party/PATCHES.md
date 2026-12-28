# 第三方代码与补丁记录

本文件补充 `third_party/dlna/PATCHES.md`。补丁记录不改变上游许可证，也不把第三方代码变成 MIT。

## FAAD2

- 位置：`third_party/dlna/faad2-master/`；版本、来源和两处本地改动见 `third_party/dlna/PATCHES.md`。
- 许可证：随附 `COPYING`，GPL-2.0，并明确非 GPL 使用限制。
- 结论：包含 FAAD2 静态链接代码的二进制不能仅以根级 MIT 许可证发布；必须移除/替换、按 GPL-2.0 履行义务，或取得有效非 GPL 授权。

## TFLM、noise-c、模型与提示音

- TFLM 静态库有 Apache-2.0 文本，但准确版本、源码/NOTICE/归属和二进制对应关系尚未核验。
- noise-c 的准确许可证、版本、修改和链接关系尚未完成独立记录。
- `deploy/aec/dtln_aec_128_1.tflite` 与 `deploy/prompts/` 必须逐项记录来源、版权和再分发许可；无证据时不得通过 MIT 覆盖。

每次更新第三方代码、静态库、模型或提示音时，应同步更新本文件、相关上游补丁记录、`THIRD-PARTY-NOTICES.md` 和校验和。
