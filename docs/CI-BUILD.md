# GitHub Actions 构建说明

`push` / `pull_request` 只运行静态检查与 WebUI 构建；主核心不会因 full-private 包缺少 TFLM 源码头文件而自动拉取依赖。

主核心仅在 `workflow_dispatch` 且 `build_core=run` 时运行。管理员必须配置固定的 `TFLM_ARCHIVE_URL`（HTTPS secret）、`TFLM_ARCHIVE_SHA256`（64 位 SHA-256 secret）和 `TFLM_DEPENDENCY_ID`（repository variable），并在输入框填入同一固定 ID。工作流会校验 URL、ID、下载包 SHA-256、压缩包路径安全，以及 `tflm-src/third_party/ruy`、`tflm-vendor/flatbuffers-src/include`、`tflm-vendor/gemmlowp`。

校验失败会给出明确错误，不会回退到未锁定最新版。TFLM 源码、头文件和 vendor 私有资源不提交；`.ci-tflm` 不上传，只上传核心二进制及构建元数据/SHA-256。没有固定依赖时选择 `build_core=skip`。
