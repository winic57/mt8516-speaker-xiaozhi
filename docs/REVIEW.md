# 复核与版本管理记录

遵循 X1 项目的硬规矩：**改 → 全面复核（语法/逻辑/功能证据/契约/一致性/错误路径/回归）→ 有改动立即重新全量复核 → 完整一轮零改动才构建/部署**。结论分档：实测 / 证据 / 推断 / 未闭环。

## 提交历史（新仓库独立 Git）

1. `c4461b2`（后经 reword）— 改机前 `/data` 全量备份基线。
2. `0b5900f` — 导入 X1 小智源码、提示音、唤醒/AEC 资产作为移植基线（不含构建缓存/日志）。
3. `034e3a4` — 独立唤醒探针与真机试验日志；证明库可加载及真声回调。
4. `85d4073` — 叮咚硬件适配第一批：软件主音量层、LED `/dev/leds_control`、双输入设备按键、配置/启动脚本、构建适配。
5. `9c28834` — strip 与 PowerShell ADB 部署工具。
6. `f225bc3` — 物理键语义纠正：237 唤醒、249 静音；增加 `Session::wake_by_key` 原子请求，移除错配的橙色播放禁用设计。
7. 后续 WebUI/文档提交见 `git log`。

## 复核轮次（实质检查与修正）

- **构建工具复核**：原 X1 `build.sh` 仅适配 Git Bash `/d`，复制后 WSL 下 `zig.exe` 后台子进程静默失败、生成脚本退回不存在的 python。修正：识别 `/mnt/d` 与 `/d`；JOBS=1 走前台；最终统一用 WorkBuddy 自带 PortableGit 的 Git Bash 原生并行构建。另发现首次导入时 `opus.c` 未实际落盘，从只读上游补回；后续 `git ls-files -d` 清零。基线编译成功后才改硬件层。
- **硬件代码第1轮**：核 `audio_bus` 初始化/复位/混音 ramp、`xz_volume` 与 `audio_out` 静音及 Sendspin 三路契约、`led_policy` 锁顺序、`keys` 原始 event 尺寸（24字节）。发现并修正：`reapply` 漏恢复输出状态、注释把 Voice/Media 写错及旧语义残留。第2轮差异检查/静态语法/Shell `-n` 零新增改动后提交构建。
- **运行期缺陷修正**：旧实例日志显示 249 只改了 `xz_volume`，`led_policy` 仍打 `unmuted`，橙灯未同步；修正 main 同步调用并给 stdout 加行缓冲。随后用户指正唤醒键错配，遂撤回整个输出禁用/橙灯分支而非在其上打补丁，恢复 `led_policy/xz_sendspin` 简洁逻辑；重新全量检查残留引用为0、diff check通过、Shell 语法通过，再构建部署。
- **按键纠正专项复核**：逐行核对 `wake_by_key` 只写 atomic、仅 `run()` 消费并调用 `on_wake`；静音/播放中/聆听中/未初始化四种状态复用原 wake 路径；`led_policy` 与本轮无关代码已完全回退；部署脚本在真机验证日志；冷启动后实测237、249与全双工。
- **部署脚本复核**：PowerShell AST 解析发现 `"$Remote:"` 变量冒号错误，改 `${Remote}`；Windows PowerShell 5 把 adb push 的 stderr 当终止错误，改局部 Continue 只看退出码；实测发现复合 `if;cp;mv` 的 uart 安装没生效且脚本未验，拆成独立命令并回读字节数/备份存在性，重装成功并两次冷启动验证。
- **WebUI 选型复核**：用户提醒不要用最新运行模式版后，检查只读上游 `git log`：`/api/mode` 仅由 `7840d01`（0.3.0）引入，最后纯小智版为父提交 `df65b5d`（0.2.3）。丢弃误拷的 0.3.0 工作树，重新 `git archive df65b5d`；适配后确认无 `api/mode/rmode/RUN_MODES` 引用，健康/状态/配置/音量/重启/冷启动真机全过。
- **最终文档/配置复核**：模板与代码默认端口/路径一致；设备单键修改前有 `.bak-pre-*`；最终 git status 干净、产物由 HEAD 源码构建；未对只读 X1 两目录写入。交付时核对：`x1-webui` 工作树干净；`x1-xiaozhi` **无任何已跟踪文件改动**，仅列出 15 个原先已存在、未被跟踪的 `aec_spike/` 实验文件（本次未创建或修改它们），本仓库构建输出不指向这两个目录。

## 证据入口

主机证据目录 `artifacts/`（raw 日志在 `.gitignore` 中）：`wake-live3.log`（已入库）、`coldboot.log`、`coldboot2.log`、`coldboot-stdout.log`、`webui-coldboot.log`、`build.log`。可复现探测工具在 `tools/`、`scripts/`、`deploy/`。
