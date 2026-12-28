# 叮咚 mini2 新机单脚本交付工具

入口只有一个：[flash_dingdong.py](flash_dingdong.py)。设备侧阶段、工具 B 重洗、应用部署和验收都在这个脚本内部，不需要操作者再运行第二个部署脚本。

> 状态：**2026-12-27 最终单入口脚本实机交付成功，`FINAL_STATE=DELIVERED`**。第二次运行 `004-20261227-202003-3e1b32621852`，run_id `3e1b32621852`：从批量工具原始 `004.bin` 整片恢复并回读哈希一致 → 单入口脚本备份/裸写 → **设备端自动完成内核 `ubiupdatevol` 重洗** → `kernel-base 3e1b32621852` → 40 文件校验 → 两次冷启动通过。主机在重启瞬间读日志遇到 `device not found` 误判退出，之后人工仅续跑健康验证、部署、冷启动，未重复裸刷；该竞态已修复并有回归测试。随后部署无 Wi-Fi 快速启动版，第三次冷启动实测重启到核心/WebUI 就绪 **49.1 秒**（旧版空等90秒）。
>
> 首次实机（run_id `e905804417b2`）失败在旧版强制 `ubiupd` 的卷占用，未交付；原始整片备份和失败报告保留。第一次成功 run `livefix5a6b7c` 由人工现场验证了正常卸载/用户态清理并续跑，相关步骤已固化。最终设备审计：`upd_marker=0`、坏块/损坏/ECC=0、原厂 MAC 保留、活动 SN 为空、VAD 哈希正确且 `vad_vendor=1`、无 `/data/etc/wpa_supplicant.conf`。
>
> 实机证据与复盘见 [evidence/004-livefix5a6b7c-delivery.md](evidence/004-livefix5a6b7c-delivery.md) 和 [evidence/004-3e1b32621852-delivery.md](evidence/004-3e1b32621852-delivery.md)。
>
> **零参数入口全自动交付通过**：2026-12-27 21:11（+0800），MAC `<device-mac>`，run_id `2eb406ca6c09`。操作者只输入 `python flash_dingdong.py`，无任何参数、无人工接管、无旧备份兜底，约4分29秒后进程退出码0、`DELIVERED`；报告记录重启断连竞态也已自动正确处理。证据见 [evidence/device-2eb406ca6c09-delivery.md](evidence/device-2eb406ca6c09-delivery.md)。
>
> **第二台真机全自动复验通过**：MAC `<device-mac>`，run_id `59ba3e0be586`。从 BROM 开始只运行一次 `flash_dingdong.py --label test2 --execute --yes`，无人工接管、无旧备份兜底，自动备份/裸写/内核重洗/部署/两次冷启动，约 4 分 15 秒后退出码 0、`DELIVERED`。记录见 [evidence/test2-59ba3e0be586-delivery.md](evidence/test2-59ba3e0be586-delivery.md)。
>
> **第三台 006 新固件已交付并补齐兼容**：MAC `<device-mac>`，run_id `6f6e2dee14da`。006 是不同签名固件、活动槽 B、rootfs 自带 `/usr/bin/adbd` 且无 `id`/`sha256sum` 软链，原始裸写 USRDATA 还出现真实 ECC 错误。已增加独立 `PROFILE_006_SLOTB`（不放宽004门禁）、按 `/proc` 检测 root、adbd 安全条件改为“可执行文件不在 `/data`”、部署 busybox 哈希回退与幂等解压。最终经内核重写恢复并两次冷启动 `DELIVERED`；详见 [evidence/device-6f6e2dee14da-delivery.md](evidence/device-6f6e2dee14da-delivery.md)。006 的交付经过兼容修复后人工续跑，不是一次无人值守完成。

## 固定路线

```text
补丁 LK 整片只读备份
  → 生成该设备自己的去 SN NVRAM
  → 工具 A：补丁 LK 裸写 NVRAM + 临时引导 USRDATA
  → 重启，按本次 run_id 找到新 ADB
  → 工具 B：强制由设备内核 UBI 重洗 /data（路线 A 或 B）
  → 干净 kernel-base 底座重启
  → ADB 通过正常挂载的 UBIFS 部署 new-xiaozhi
  → 两次冷启动验收
```

裸刷引导只用于“顶出 ADB”，报告中的 `RAW_WRITTEN` **不是交付成功**。只有看到 `KERNEL_BASE_BOOTED → APP_DEPLOYED → COLD_BOOT_OK ×2 → DELIVERED` 才算完成。

## 为什么这样设计

本地路线利用原厂分支：

- `daemon.bin` 读取 `/data/nvram/APCFG/APRDEB/PRODUCT_INFO`；
- SN/FLAG/KEY 为空时，不启动原厂 `dingdong`，而执行 `production_test.sh`；
- 它执行 `/data/dingdong/factory/uart`，这里由我们的自愈启动器接管。

补丁 LK 裸写解决“原始新机怎样先得到 ADB”的引导问题；设备内核 UBI 解决最终数据可靠落盘问题。两者缺一不可，也不能互相替代。

## 操作者只需一条命令

在脚本目录下只需输入这一条，**不加任何参数**：

```powershell
cd <repo>\tools\provision
python flash_dingdong.py
```

入口会自动切换到带 pyusb/libusb/pyserial/ubireader/zstandard 的 venv Python，自动开启无缓冲实时输出，自动生成运行标签、run_id 和输出目录。即使系统 `python` 没有 libusb 也不会卡住；无需 `-u`、`--label`、`--execute`、`--yes` 或 MAC。其他路径下可用 `python <repo>\tools\provision\flash_dingdong.py`，同样不加参数。

脚本先显示等待提示。此时才把目标机断电，按住音量+插数据线。

**刷机脚本不接收、不生成、不写入任何 Wi-Fi 凭据。** 设备交付给不同用户，Wi-Fi 由最终用户自行配置；底板里没有 `/data/etc/wpa_supplicant.conf`。没有 Wi-Fi 时自愈启动器跳过联网重试，USB ADB 和本地部署验收不依赖网络。

脚本自动用本次备份校验 GPT、UBOOT 硬件/RSA 前缀、活动槽签名底座和本机 NVRAM 格式；重启后按随机 `run_id` 标记识别目标，不靠会变化的 `JYZ...` ADB 序列号。操作时只需保证目标机处于 BROM，其他设备不要同时在线。

开发者如需只打印计划、不接触硬件，可显式加 `--plan-only`；正常操作不需要。

```powershell
python flash_dingdong.py --plan-only
```

## 镜像与身份细节

每次运行随机生成 `run_id`，并只根据**本次新读出的本机整片备份**生成镜像：

- `bootstrap_full.ubi`：补齐到 `0x1320000` 的临时裸刷引导；
- `base.ubifs`：路线 A 内核卷更新用的干净底座；
- `base.ubi`：路线 B 内核 `ubiformat` 重建用的干净底座。

镜像里只保留目标机自己的 NVRAM/射频校准、蓝牙配置、原厂 adbd 二进制字节和新应用。旧 `/data/xiaozhi`、旧助手、日志、令牌、声纹和配对凭据不进入底板。

adbd 采用 tmpfs 运行包装：`/data/usr/bin/adbd.real` 保存原始 adbd 字节，`/data/usr/bin/adbd` 是包装脚本，把 real 复制到 `/tmp/adbd` 后 `exec`。这样 adbd 不会用可执行映射钉住 `/data`，内核重洗期间 ADB 和主机日志仍保持可用。若误用旧引导镜像（adbd 直接从 `/data` 执行），重洗脚本会 `GUARD_FAIL`，不会停 ADB 或尝试覆盖。

SN 修改是双保险：

1. 裸 NVRAM 副本只把 `0x2026A..0x202E8` 的 126 字节清零，其余 1,048,450 字节不变，MAC/蓝牙地址/频偏保留；
2. 底板的活动 `PRODUCT_INFO` 只把偏移 `0x68` 起的 126 字节清零；
3. 底板不放真正的 `test_factory_dingdong.bin`，只放立即退出的空壳，防止 `WriteProductInfo` 把 SN 写回来。

原始整片备份里的 SN 不会写入报告；报告只记录设备 MAC、哈希和修改范围。

## 强制内核重洗

ADB 出来后，先做**临时健康探测**，只用于判断是否具备重洗条件，绝不作为交付依据：

- 核对 `raw-bootstrap <run_id>`、root、`ubi1_0 on /data` 是否为 UBIFS 且 rw；
- 读取 `upd_marker`、`bad_peb_count`、`corrupted_peb_count`、`reserved_for_bad`、`mtd10/ecc_failures`；
- 确认 `/proc/<adbd>/exe` 位于 `/tmp/adbd`；
- 在 `/data` 写 128 KiB 随机探针，`sync` 后经 `/tmp` 对照读回，再删除。

即使裸刷后的 `/data` 看起来可挂载、可读写，也仍必须重洗一次。脚本把静态 aarch64 UBI 工具和底座推到 `/tmp`，由设备端脚本执行：

- **路线 A**：`/dev/ubi1_0` 可 attach 时，**不停止 ADB 服务**；`cd /` 后先停自愈器、syslog/socket、journald 和 systemd mount units，再在临时 raw 环境里清掉除 PID1、`/tmp/adbd` 和辅助脚本外的所有原厂用户态进程（udev/logind、连接服务、appmainprog/wpa 等会持内核引用或被 respawn）。随后必须用普通 `/bin/umount /data` 成功返回 0 且 `/proc/mounts` 无 ubi1，**禁止回退到 `umount -l`**；惰性卸载会留下僵尸 UBIFS 实例，使 `UBI_IOCVOLUP` 持续 `EBUSY`。最后用标准 mtd-utils `ubiupdatevol /dev/ubi1_0 base.ubifs` 经内核 UBI 整卷更新，再挂载并核对 `kernel-base <run_id>`。最多重试 3 次，失败时 ADB 和日志保留。旧的易崩溃 `ubiupd` 不再作为写入工具。
- **路线 B**：UBI 无法 attach 时，先卸载占用，确认 `/dev/ubi1_0` 已 detach，再 `ubiformat /dev/mtd10 -y -f base.ubi` → `ubiattach -m 10` → `mount -t ubifs ubi1_0 /data` → 核对标记。任何 `DETACH_BUSY` 都直接失败，不在仍 attach 时强刷。

内核重洗并重启后，重新检查 `kernel-base <run_id>`、rw 挂载、`upd_marker=0`、`mtd10 ecc_failures=0`、无损坏 PEB、坏 PEB 不超过正常预留门槛、adbd 仍从 tmpfs 执行，并再次完成 128 KiB 写入/同步/读回探针。只有全部成立才进入应用部署。

## 应用部署

应用包只由仓库发布件生成：当前版本的核心、WebUI、提示音、唤醒/AEC 资产、AirPlay 包、声纹 UBM、**X1 原厂 VAD 库与 LSTM 模型**等，共 40 个文件。部署走 ADB push 到 `/tmp`、在正常挂载的 `/data` 解压、逐文件校验 SHA-256。启动器 `factory/uart` 已在内核重写底座里，部署时不再覆盖正在执行的它。**不会把开发机的 `state.json`、声纹库、配对码、闹钟、Wi-Fi 配置或日志打进包。**

原厂 VAD 已作为发布资产随仓库保存，配置模板 `vad_vendor=1`：

- `deploy/vendor/libvad_api.so`：791,240 字节，SHA-256 `fe91bce6…cb88ae`
- `deploy/vendor/vad_lstm_2020_0110.bin`：147,691 字节，SHA-256 `a86b4703…eeab27`

两份文件与设备上已部署版本哈希一致，来源为只读的 X1 上游 `x1-voice-assistant/build/poc/vendor`。其他可选专有资产仍可通过打包器 `extra_assets` 提供，但不能来自其他设备的运行状态。

## 失败时怎么做

每次运行目录在 `build/provision/<label>-<时间>-<runid>/`：

- `backup.bin`：原始整片备份，写入失败不会覆盖已有同名备份；
- `nvram.snblank.bin`：本机去 SN 副本；
- `images/`、`app-payload.tar.gz`：本次镜像和应用包；
- `provision-report.json`：每个状态和证据。

### 2026-12-27 实机复盘

- 旧记忆里 `umount -l` 的“成功”不可作为通用释放步骤：本次 raw 引导下 adbd 已迁到 `/tmp/adbd`，但 `/var/log/messages` 的 `syslogd`、`journald` 及原厂驻留服务仍使 UBIFS 不能正常卸载。只做惰性卸载后 `ubiupd/ubiupdatevol/ubidetach` 全部 `EBUSY`，且 `ubiupd`/`ubiupdatevol` 在 EBUSY 后会崩溃打印寄存器，但 `upd_marker` 保持 0，未写入数据。
- 成功路径：在 raw 引导临时环境中停止日志栈和挂载单元，再清理其余原厂用户态进程，普通 `umount /data` 返回 0；`ubiupdatevol` 返回 0；`mount -t ubifs ubi1_0 /data` 后卷内标记为 `kernel-base livefix5a6b7c`；`sync; reboot` 后由新系统验证。
- 重洗后健康证据：`upd_marker=0`、`bad_peb_count=0`、`corrupted=0`、`mtd10/ecc_failures=0`、128 KiB 随机写+sync+读回探针通过、adbd 仍为 `/tmp/adbd`。
- 首次失败恢复用原始备份走补丁 LK 裸恢复 NVRAM/USRDATA；恢复后整片只读比对显示所有签名分区与原备份逐字节一致，仅 USRDATA 有运行期写入差异。恢复脚本 `restore_original.py` 与只读比对 `inspect_recovery.py` 保留作救援工具，不属于正常单入口流程。
- 整片恢复模式：`restore_original.py --backup-file <原始整片.bin> --expected-md5 <md5> --full-restore`。对全部 11 个运行时分区先擦后写，每分区回读一致，最后整片回读 SHA-256/MD5 必须等于源备份。2026-12-27 用批量工具 `backups/004/004.bin` 实机验证 `RESTORE_OK`。
- 若原始系统已经启动并写过 USRDATA，新 raw dump 可能无法被 ubireader 完整解包；此时用 `--base-backup <同机已校验原始备份>` 生成底座，新 dump 仍完整保留作本次审计证据。若从当前驻留的 LK fastboot 续跑，可加 `--attach-existing-fastboot`。
- 已部署应用在 `/data` 仅剩约 4 KB 时不能在运行中原位覆盖整包：先停止旧应用并清理旧 `/data/xiaozhi`，再完整解压新包，避免 UBIFS ENOSPC 造成截断。

如果已经通过 `KERNEL_BASE_BOOTED`，但应用部署或冷启动验收失败，用同一脚本续跑，**不重新裸刷**：

```powershell
& $PY -X utf8 ...\flash_dingdong.py --resume <该次运行目录>
```

如果停在裸刷或内核重洗未确认阶段，脚本拒绝 `--resume`。保留运行目录和原始备份，不要直接对状态不明的设备再次执行完整 `--execute`，否则新备份可能不再是原机状态。

## 离线检查与测试

```powershell
# 只读校验备份（不写设备）
& $PY -X utf8 ...\flash_dingdong.py --inspect-backup D:\叮咚音量批量工具处理\backups\004\004.bin

# 仅用备份造镜像，不接设备
& $PY -X utf8 ...\flash_dingdong.py --build-images-only D:\叮咚音量批量工具处理\backups\004\004.bin `
  --label 004 --out D:\some\fresh\dir

# 离线测试（004 备份存在时全部运行）
& $PY -X utf8 -m unittest discover -s <repo>\tools\provision\tests -v
```

测试覆盖（20 项）：004/006 GPT、多签名基线自动识别、006 不得冒充004、SN 仅改 126 字节、错误身份零写入、裸写回读不一致绝不报成功、内核重洗失败阻断部署、旧式 `/data` adbd 拒绝热重洗、tmpfs 或 rootfs adbd 可安全重洗、设备端清理脚本不得使用惰性卸载且必须普通 umount、重洗成功重启瞬间 adb `device not found` 不误判/明确 FAIL 仍报错、应用失败不重复裸刷、两次冷启动状态机、VAD 资产与原厂哈希、镜像 adbd 从 tmpfs 运行、应用包不含设备状态和 Wi-Fi。

## 实机首次验收边界

离线无法代替真实 NAND/内核，首次实机应逐步看报告：

1. BROM 加载后等待 fastboot 重枚举，不能因第一次探测失败就宣告备份失败；
2. `RAW_WRITTEN` 后确实出现新 ADB，且标记为 `raw-bootstrap <run_id>`；
3. 重洗必须由设备内核完成，重启后标记为 `kernel-base <run_id>`，`upd_marker=0`、`mtd10` ECC=0、无损坏 PEB、同步读写探针通过；
4. 应用部署后两次冷启动核心、WebUI 存活；
5. 真人听声、唤醒词和云端小智绑定另做验收，不伪装为自动测试通过。

自带依赖：`vendor/lk/` 是已验证的补丁 LK v6 及主机端脚本；`vendor/ubi/` 是旧机实测过的 aarch64 静态工具。造镜像需要 WSL Ubuntu 的 `mkfs.ubifs`、`ubinize`。
