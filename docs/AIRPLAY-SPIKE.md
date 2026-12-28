# AirPlay2 容量与运行性 spike（2026-12-26）

## 目的

只读评估 `<upstream-x1>\x1-airplay` 的已验证 AirPlay2 资产能否在叮咚 mini2 上复用，不修改参考目录、不改分区、不把未验证服务写入 `/data` 或开机自启。

## 关键发现：X1 发布二进制带完整调试信息

只读 `x1-airplay/build/out/x1-airplay-0.1.4-dev/bin/shairport-sync` 是 aarch64 ELF 动态可执行文件，`NEEDED` 仅 `libasound/libm/libc/libpthread/libdl/librt`；它带 `.debug_info/.debug_abbrev/.debug_line/.debug_str/.debug_loc/...` 与完整 symtab，所以原始 25,347,616 B 不是实际运行必需体积。

在工作区 `artifacts/raw/airplay-spike/` 副本上使用项目既有 musl 交叉 strip 工具 `--strip-all`（不触碰参考文件），结果：

| 组件 | 原体积 | strip --strip-all 后 | zlib level9 压缩 |
|---|---:|---:|---:|
| shairport-sync 5.6.2 AirPlay2 | 25,347,616 B | 5,448,952 B | 2,484,642 B |
| avahi-daemon 0.8 | 3,121,520 B | 654,400 B | 281,007 B |
| dbus-daemon 1.14.10 | 2,614,272 B | 576,032 B | 248,558 B |
| nqptp | 114,448 B | 27,312 B | 13,048 B |
| **合计** | 约31.2 MB | **6,706,696 B** | **3,027,255 B** |

## 设备只读/临时验证

- 设备 `/usr/lib64` 有 `libasound.so.2`、glibc `libc/libm/libpthread/librt/libdl`，满足动态依赖。
- 将 strip 后四个文件仅 `adb push` 到 `/tmp/xz-airplay-spike`（tmpfs），执行版本探测均成功：
  - `shairport-sync -V` → `5.6.2-AirPlay2-smi11-Hammerton-OpenSSL-Avahi-ALSA-dummy-pipe-sysconfdir:/data/x1-airplay/etc`
  - `avahi-daemon --version` → `avahi-daemon 0.8`
  - `dbus-daemon --version` → `D-Bus Message Bus Daemon 1.14.10`
  - nqptp 可执行文件能加载运行并对其不认识的 `--help` 正常报 unknown option（未作为守护进程启动）。
- 验证后已 `rm -rf /tmp/xz-airplay-spike`，`/data` 未写入 AirPlay 资产，当前核心/WebUI 未停止。

## 容量结论

- 原样持久化需约6.7 MB stripped，仍超过 `/data` 约5.57 MiB 空闲。
- 若发布包压缩保存，四组件共约3.03 MB，可放入 `/data`，启动/首次使用时解压到 `/tmp`（tmpfs空闲约114 MB）；此路线**无需回收系统槽**。仍需保留第三方许可证/源码提供义务，并做解压完整性、失败回滚、tmpfs耗尽测试。
- 也可由主机按需临时推送；但那不是断电自启产品方案。

## 真机独占 spike 运行结果（2026-12-26）

在明确停掉正式 `xiaozhi_aarch64`、确认 `/proc/asound/card0/pcm0p/sub0/status=closed` 后，将裁剪后组件与独立配置仅放入 `/tmp/xz-airplay-run` 启动（未写 `/data`）：

- 系统原有 `/usr/bin/dbus-daemon` PID203 保留不动；spike 使用自己的 `/tmp/xz-airplay-run/dbus_socket` 与独立 dbus 配置。
- 成功运行：dbus PID8485（RSS1,624kB）、avahi PID8492（RSS1,780kB）、nqptp PID8541（RSS1,188kB，创建 `/dev/shm/nqptp`）、shairport-sync PID8586（RSS4,688kB，6线程），四进程用户态 RSS 合计约9.3MB。
- `/proc/net/tcp` 确认 `0.0.0.0:7000` 监听；主机 TCP 连接 `<lan-ip>:7000` 成功。
- 主机直接向设备 UDP5353 查询，收到：
  - `_airplay._tcp.local` PTR → `dingdong-airplay-00a4ab._airplay._tcp.local`，SRV port7000，A → `<lan-ip>`，TXT 347字节。
  - `_raop._tcp.local` PTR → `3C427E00A4AB@dingdong-airplay-00a4ab._raop._tcp.local`，SRV port7000，A → `<lan-ip>`，TXT 170字节。
  - `_services._dns-sd._udp.local` 同时列出 `_airplay._tcp.local` 与 `_raop._tcp.local`。
- 证据保存在主机 `artifacts/raw/airplay-spike/` 的 `sp3.log/avahi3.log/nqptp2.log` 等；设备 `/tmp/xz-airplay-run` 与 spike 日志随后全部清除。
- **恢复已验证**：停止仅匹配命令行路径 `/tmp/xz-airplay-run/` 的四个进程，系统 dbus PID203 与 WebUI PID7617保留；重新启动 `/data/xiaozhi/xiaozhi_aarch64` 后新 PID8888 重新持有声卡 `RUNNING`，真实 HA `connected=true/subscribed=true`，Sendspin `connected=true/playing=false/last_error=""`，ESPHome 探针4实体通过，音量52%。设备未停留在语音离线状态。

本次从 adb 非交互 shell 启动时，简单后台 `&` 的 nqptp/shairport 会随父会话退出；最终用持续前台会话分别运行 nqptp 与 shairport 完成验证。产品化 supervisor 必须正确 daemonize/托管子进程，不能照搬临时脚本的后台方式。

## 尚不能宣称完成的部分

- 版本探测与独占 spike 证明二进制能在当前叮咚 rootfs/glibc 上实际运行并发布双 mDNS 服务、监听 RTSP，不等于已与叮咚宿主融合。
- X1 成品使用 avahi + dbus + nqptp + shairport-sync 的独立 supervisor，配置/脚本里仍写 `/data/x1-airplay`；需要按叮咚路径、身份/名称派生、日志限长、崩溃自愈重写适配。
- **最大阻塞是音频归属**：该成品走 ALSA `hw:0,0` 直连，叮咚当前宿主已经持有声卡/AEC/混音。不能直接启动抢卡；必须二选一实现：①显式独占模式，先完整停掉小智/ESPHome/DLNA/Sendspin 并释放声卡，退出后安全恢复；或②改造 shairport 输出到 `Src::AirPlay` 的 PCM/pipe 进统一 `audio_bus`（X1 文档注明目标2集成尚未做）。
- 音量/LED/按键钩子需映射叮咚统一状态；AirPlay 的 HomeKit 配对表仅内存、无状态文件等上游限制仍存在。真实 iPhone 发现/配对/播放/多房间和与语音 duck/互斥尚未实测。
- spike 只验证了发现/监听/资源占用/退出恢复；没有 Apple 设备在此次会话中实际点击播放，因此音频解码出声、AirPlay 音量回推、配对 PIN、长时间播放、PTP 锁定与多房间同步仍未验收。运行期间的 avahi host name 仍是系统默认 `aud…local`，产品化时需按 MAC 派生唯一名称。

## 建议下一步

先实现显式独占的 AirPlay spike：压缩资产入 `/data`、解压到 `/tmp`，只读确认没有现存核心占用后按互斥协议停宿主声卡并启动四进程，真实 iPhone 播放验收后退出并恢复宿主；再决定是否投入改造成统一 audio_bus 输出。任何系统槽回收都留到压缩方案证明确实不够时，且仍须执行方案中的只读布局确认/全量备份安全门。

## 持久化资产 + WebUI 控制的独占模式（2026-12-26 后续落地）

- 新增主机打包工具 `tools/make_airplay_bundle.py`：把已 strip 四组件与 `deploy/airplay/*.conf` 打成确定性 USTAR+gzip（mtime/uid/gid 固定）。两次生成 SHA-256 相同，输出 `artifacts/airplay-bundle.tar.gz`，大小 **3,027,915 B**，SHA-256 `487b5cae5608f66bbaefd764a95d6939831345c02d57287dccb93391f297e65e`。
- 资产与 supervisor 已部署到 `/data/xiaozhi/airplay/airplay-bundle.tar.gz`、`/data/xiaozhi/airplay/manifest.json`、`/data/xiaozhi/airplay_mode.sh`；`/data` 已用约10.1MB、空闲约2.8MiB（57→约78%），仍无需槽回收。没有向 `/data` 解压常驻二进制；每次进入模式只解压到 `/tmp/xz-airplay-run`，退出清理。
- `airplay_mode.sh start`：先停 `xiaozhi_aarch64` 等声卡释放（超时仅强杀该核心），清旧 spike，校验并解压 bundle，设置独立 dbus 地址，使用 busybox `start-stop-daemon -S -b -m` 真正后台托管 dbus/avahi/nqptp/shairport；四个进程均确认存活才 touch `/tmp/xz-airplay-active`，失败自动 stop spike 并恢复宿主。不触碰系统 dbus PID203/WebUI。
- `airplay_mode.sh stop`：仅按 `/proc/*/cmdline` 含 `/tmp/xz-airplay-run/` 杀四进程，清 `/tmp` 状态，用 `start-stop-daemon` 重启 `/data/xiaozhi/xiaozhi_aarch64`。
- WebUI `0.2.3-dingdong.3` 新增 `GET/POST /api/airplay` 与“进入 AirPlay2 独占模式 / 退出并恢复语音”按钮。POST 在 WebUI 子进程 `setsid` 后异步执行 supervisor，HTTP 立即返回排队与预计耗时；GET 读 active 标记。
- 真机验收：
  - adb 直接执行 `airplay_mode.sh start` → `active`，PID：WebUI7617、系统dbus203、spike dbus9463/avahi9469/nqptp9473/shairport9484；TCP7000 open；`stop` → 核心PID9731恢复，`pcm0p RUNNING owner_pid=9731`。
  - WebUI `/api/health` 返回版本 `0.2.3-dingdong.3`、PID9897；`GET /api/airplay` 初始 `{"active":false,"mode":"host"}`；`POST action=start` → `{"queued":true,"eta_s":14}`；16秒后 `GET` 返回 `active:true, mode:"airplay_exclusive"`，进程 WebUI9897/系统dbus203/新 spike dbus10131、avahi10137、nqptp10141、shairport10152；TCP7000 open。
  - Web `POST action=stop` →12秒后 `active:false, mode:"host"`；核心新PID10387，`pcm0p RUNNING owner_pid=10387`，`/api/status` live `idle`、音量52%、ESPHome connected/subscribed、Sendspin connected/not playing/last_error空、alarms=0；`/tmp` 回到56KiB，系统dbus203与WebUI9897保留。
- 这是可回滚的显式独占产品路径，不是统一 audio_bus 融合：AirPlay 播放期间语音/媒体宿主不可用，退出需手动点按钮或调 API；尚无崩溃自动恢复/开机自启/真实 Apple 播放听感。仍未做真实 iPhone 配对播放验收。

## 架构修正：统一 audio_bus 第四路（最终方向，已真机验证 PCM 通路）

用户明确要求 AirPlay 必须统一 `audio_bus` 输出，不能停在“停宿主独占”。后续已实施并替代上面的独占启动脚本：

- `audio_bus` 从3路扩为4路 `Src::AirPlay`（默认3秒 ring），`audio_out` 对第四路同步按源记账；所有路继续共享 `device_gain` 主音量/静音，AirPlay 独立增益可被会话 duck。mix 改为按源通用求和并 clamp。
- `xz_airplay` 在正式宿主内常驻：创建 `/tmp/xz-airplay-unified/airplay.pcm` FIFO，非阻塞 poll 读取 shairport `pipe` 输出 S32_LE/44100/2ch，按8字节帧对齐推入 `audio_bus::Src::AirPlay`；保留一个自持写端避免无 Apple 流时 EOF 忙循环；退出可 join。它是内存通路，不打开 ALSA，不增加独立音频进程。
- `deploy/airplay/shairport-sync.conf` 改为 `output_backend="pipe"`，`pipe={name="/tmp/xz-airplay-unified/airplay.pcm";output_rate=44100;output_format="S32_LE";output_channels=2;}`；`dbus-system.conf` 的独立 socket 改 `/tmp/xz-airplay-unified/run/dbus_socket`；`avahi-daemon.conf` 设 `host-name=dingdong-airplay-00a4ab` 按 MAC 后缀唯一命名。
- `airplay_mode.sh` 统一版：启动前确保宿主活着并等待宿主 FIFO；仅解压/托管 dbus、avahi、nqptp、shairport 子进程，**不再 kill 小智宿主或重启宿主**；退出仅清理接收子进程与 `/tmp` run 目录，宿主/FIFO 保留。失败不影响语音/其他媒体。WebUI 0.2.3-dingdong.4 文案和 API mode 更新为 `airplay_unified`。
- 真机验收（2026-12-26）：
  - Web POST start → `active:true, mode:"airplay_unified"`；宿主 PID13404、WebUI PID13397 从启动前到停止后始终未变；spike 子进程 PID dbus13680、avahi13687、nqptp13690、shairport13700；TCP7000 open，`_airplay._tcp`/`_raop._tcp` PTR/TXT/SRV/A 均应答。
  - 宿主日志 `airplay: 统一音频接收已启动 …`、`统一输入 FIFO 就绪 …（S32_LE/44100/2ch -> audio_bus::Src::AirPlay）`；`/api/status.device.airplay` 初始 `running=true, frames=0`。
  - 将1秒 S32 合成测试音（352,800 B）写入 FIFO：宿主统计 `frames=44100,pushes=50,buffer_ms=0,last_error=""`，说明 pipe PCM 被常驻 reader 全部消费并进入第四路/统一声卡输出；期间核心仍 `idle`，真实 HA/ESPHome `connected=true,subscribed=true`、Sendspin connected/not playing、声纹启用。
  - Web POST stop → `active:false,mode:"host"`；核心仍 PID13404，真实 HA/Sendspin/DLNA状态正常，`/tmp/xz-airplay-unified/run` 清理，`/tmp`回到约32KiB；`/data`空闲约2.63MiB。
- **仍未验收**：没有 Apple 设备实际把配对/ALAC 流送入 shairport，因此真实 AirPlay 配对/PIN、解码后 PCM 完整性、PTP 锁定、iPhone 音量回推、长时播放、多房间以及 AirPlay 与 Sendspin 同时播放仲裁尚未实测。合成的 S32 FIFO 注入验证的是叮咚侧统一接收/混音通路，不等价于真实 Apple 端到端验收。产品级还需崩溃自愈、日志轮转与可选开机自启，目前由 Web 手动开启/关闭，默认不启动 AirPlay。

## 统一接收看门狗与耦合组自愈（真机通过）

- `airplay_mode.sh start` 成功后由 `start-stop-daemon` 托管独立 `/tmp/xz-airplay-unified/watchdog.pid`，仅 `/tmp/xz-airplay-active` 存在时每5秒检查宿主、自有 dbus pidfile、avahi、nqptp、shairport；不触碰系统 dbus PID203/WebUI。停止模式先杀看门狗再清理子进程。
- 看门狗在 nqptp 退出时按耦合组重启 nqptp 和 shairport（先杀旧 shairport 再启动新实例），avahi/dbus 退出时重启对应服务并重启 shairport；宿主意外退出则用 `start_core` 恢复再重启 shairport；运行日志超过256KB清空（日志实际位于 `/tmp` tmpfs，不写 `/data`）。
- 真机故障注入：
  - 强杀 shairport PID15073 → 看门狗日志 `看门狗: 重启 shairport-sync`，新 PID15181，`/api/airplay active=true`、TCP7000 open，宿主仍PID13404。
  - 首次测试 nqptp 强杀暴露“旧 shairport 仍存活导致重启跳过”的问题；修复为时钟组重启先停旧 shairport。重新启动后 PID：核心13404、WebUI13397、自有dbus15775、系统dbus203、avahi15787、nqptp15791、shairport15801、看门狗15817；强杀 nqptp15791 → 日志 `nqptp 退出，重启时钟组` / `重启 shairport-sync`，新 nqptp15875、新 shairport15888，旧进程消失，active=true、TCP7000 open，真实HA connected/subscribed、Sendspin connected/not playing。
  - Web stop → `active=false,mode=host`，看门狗与四子进程全部退出，仅核心PID13404/WebUI13397/系统dbus203保留；`/tmp/xz-airplay-unified`只留常驻FIFO与空watchdog日志，tmpfs约28KiB，`/data`空闲约2.63MiB。
- 仍未做：开机自动启用（当前默认关闭，需 Web 开启）、真实 Apple 流下断线恢复后的配对/播放恢复、PTP 真锁定/多房间、audible输出听感、AirPlay与Sendspin同时播放仲裁。

## 可选开机自启开关（默认关闭）

- `deploy/boot/boot_init.sh` 在正常启动宿主成功并写 READY 后检查 `/data/xiaozhi/airplay/autostart`；仅该文件存在时用 `start-stop-daemon -S -b` 后台执行 `/data/xiaozhi/airplay_mode.sh start`。它不改变宿主先启动的顺序，不自动启用 AirPlay；无文件时行为与原版一致。开机钩子已备份旧设备版本于 `artifacts/raw/boot_init-device-before-autostart.sh`，新脚本已部署且 bash 语法检查通过。
- WebUI `0.2.3-dingdong.5`：`GET /api/airplay` 增加 `autostart`；`POST action=autostart&enabled=1|0` 原子写/删 `/data/xiaozhi/airplay/autostart`，页面新增“开机自动接收：开/关”按钮并二次确认。
- 真机 API 实测：初始 `{"active":false,"mode":"host","autostart":false}`；enable → `{"ok":true,"autostart":true}`、文件内容 `enabled`、GET `autostart:true`、核心/WebUI仍13404/16340且没有启动AirPlay子进程；disable → `{"ok":true,"autostart":false}`、文件不存在、GET `autostart:false`。最终保持默认关闭，`/data`空闲约2.69MiB。
- **整机冷启动已实际验收（两次，第二次修复后通过）**：
  - 第一次冷启动：WebUI约28秒恢复、宿主/WebUI/真实HA/Sendspin正常，但 boot_init 里的 `start-stop-daemon -x /bin/sh` 未让后台自启脚本真正运行，`active=false`、无模式日志。定位为自启分支实现问题。
  - 修复：boot_init 改用与已验证 WebUI/宿主相同的 `nohup "$DIR/airplay_mode.sh" start >/tmp/xiaozhi-airplay-boot.log 2>&1 &`；脚本内部仍用 start-stop-daemon 托管守护进程。
  - 第二次整机重启（ADB序列变为JYZ2771）：WebUI约28秒恢复；`/data/healer.log` 记录 `小智存活确认: pid=642`、`==== 完成 ====`、`AirPlay 统一接收自启已启用，后台启动`；约12秒后 `/tmp/xiaozhi-airplay-mode.log` 记录 `AirPlay2 统一混音接收已就绪（宿主保持运行，pipe -> audio_bus::AirPlay）`、`看门狗启动 pid=944`。
  - 冷启动最终进程：小智642、WebUI629、AirPlay自有dbus892、系统dbus203、avahi898、nqptp905、shairport917、看门狗944；`GET /api/airplay` → `{"active":true,"mode":"airplay_unified","autostart":true}`；`/api/status` live age约31ms、核心idle、音量52%、真实HA/ESPHome connected+subscribed、Sendspin connected/not playing、声纹启用、`airplay.running=true,frames=0,last_error=""`。证据 `artifacts/coldboot-autostart-healer.log`、`artifacts/coldboot-autostart-mode.log`。
  - 验收后经 Web POST `autostart enabled=0` 删除持久文件，再 POST stop：`{"active":false,"mode":"host","autostart":false}`；仅保留宿主642、WebUI629、系统dbus203，AirPlay子进程/看门狗清理，其他服务保持在线。设备最终恢复默认关闭状态，`/data`空闲约2.71MiB、`/tmp`约24KiB。
- 真实 Apple 端到端仍未验收；冷启动已验证的是自动启动/看门狗/宿主与后端恢复，不代表真实 AirPlay 播放听感通过。

## 宿主崩溃自愈闭环（真机强杀通过）

- WebUI 融合状态卡新增 `AirPlay2` 行，读取宿主上报 `/api/status.device.airplay` 显示统一接收就绪/播放中、duck、缓冲毫秒、累计接收秒数与错误；仅在静态前端补渲染，宿主版本不变。
- 第一轮强杀宿主暴露看门狗 `core_restarted` 变量未参与 shairport 重启条件：旧 shairport 因没有真实 Apple 流写入而存活，宿主自动拉起后旧 FIFO 写端仍可复用，但未达到确定性“宿主换新→shairport 也换新”设计。已修复为 `restart_sp || core_restarted || shairport不在` 时先停旧 shairport 再拉新。
- 最终真机故障注入：统一模式进程核心1636、WebUI629、自有dbus2200、系统dbus203、avahi2205、nqptp2217、shairport2226、watchdog2244。`kill -9 1636` 后日志：
  - `看门狗: 宿主不在，自动恢复`
  - `看门狗: 重启 shairport-sync`
  - 新宿主 PID2301、新 shairport PID2334；WebUI629/自有dbus2200/avahi2205/nqptp2217/看门狗2244保持不变，旧宿主1636/旧shairport2226消失。
  - `/api/airplay` 仍 `active=true,mode=airplay_unified`；恢复后 `/api/status` live `idle`、音量52%、真实HA/ESPHome connected+subscribed、Sendspin connected/not playing、声纹启用/空闲、AirPlay reader running/frames0；声卡 `RUNNING owner_pid=2301`。
  - 在新宿主+新 shairport 上再向 FIFO 注入1秒 S32 测试音：`frames=44100,pushes=87,buffer_ms=0,last_error=""`，证明自愈后统一 PCM 路仍实际可用。证据 `artifacts/airplay-watchdog-host-recovery.log`。
- 随后 Web POST stop：`active=false,mode=host,autostart=false`；最终仅宿主2301、WebUI629、系统dbus203保留。`/data`空闲约2.57MiB、`/tmp`约52KiB。仍然没有真实 Apple 设备输入验证；崩溃恢复验证覆盖合成 PCM 通路。

## 软件发送端 pyatv 实际握手尝试（未进入音频，不计端到端通过）

- 为尝试在没有 Apple 硬件的情况下验证 shairport 解码→pipe→统一bus，在主机工作区 `artifacts/raw/pydeps`（ignored）安装开源 `pyatv 0.18.0`。其最新依赖 `srptools 2.0.0` 与 pyatv 构造 API 不兼容，测试目录降级 `srptools 1.0.0` 后可继续。
- 用实际 mDNS `_raop._tcp` TXT/SRV（端口7000、ShairportSync、UDP、ft/vs/pk 等）构造手工 RAOP 配置。默认协商选择 AirPlay2：`CONNECTED Protocol: RAOP, Port:7000`，真实 HAP 加密配对流程推进到 RTSP SETUP，但 shairport 回复 `RTSP/1.0 method SETUP failed with code 501: Not Implemented`，设备 `airplay.frames=0`。
- 将 pyatv 的 RAOP `protocol_version` 强制为 AirPlay v1 并重启接收栈后重试：pyatv 与 shairport 的 RTSP OPTIONS/配对握手有响应，pyatv 发出 ANNOUNCE（L16/44100/2, SDP），但约5秒无响应并 `TimeoutError: no response to ANNOUNCE`；shairport 本身仍存活，独立 OPTIONS 返回 `RTSP/1.0 200 OK / Server: AirTunes/366.0`，看门狗/宿主正常。全过程 `frames=0,pushes=0,last_error=""`，没有音频数据进入统一 Bus。
- 结论：pyatv 软件客户端当前与该 shairport-sync AirPlay2+pipe 配置不兼容，未完成真实协议音频/ALAC 解码验收；没有为迎合该客户端改动 shairport 二进制或关闭必要校验。日志 `artifacts/raw/pyatv-stream.log`（最终重试被下一次重定向覆盖时保留的 v1 超时日志为 `artifacts/raw/pyatv-raop-attempt-final.log`）。仍需要真实 Apple/iPhone 验证配对、播放、音量、PTP 和听感。

## 失败握手后的静音填充风险与能量门修复（真机验证）

- 后续用独立 `artifacts/raw/pydeps016` 测试 `pyatv 0.16.1`（仍需在测试目录降级 srptools 1.0.0 才能导入）。日志同样显示配对后 `TimeoutError: no response to ANNOUNCE`、客户端 `EXIT=1`，并未成功推流；但设备随后出现 `frames` 以约44100帧/秒持续增长、`playing=true`、`buffer_ms≈850`，直到 Web stop 才停止，累计达到2,030,210帧（约46秒）。因当时尚未记录PCM峰值，不能事后证明每帧数值全为零；现象与 shairport pipe 后端在异常/空载后持续写数字填充一致，绝不能直接算作真实音频播放。
- 修复 `xz_airplay` reader：每块 S32_LE 2ch PCM 先计算绝对峰值，只有存在 `|sample| > 32`（相对S32满幅极低阈值）才推入 `audio_bus::Src::AirPlay`、累加有效 `frames/pushes` 并刷新最后信号时间；全静音块计入 `silent_frames` 并丢弃，不占用共享 ring、不会让 `playing` 变真。状态新增 `received_frames`、`silent_frames`；`frames` 现在明确定义为有效信号帧，`playing` 依据最近真实非静音输入。WebUI AirPlay 行显示“有效音频/已丢弃静音填充”。
- 部署后在新接收栈再次运行 pyatv0.16 失败握手：本次 `received_frames=0,silent_frames=0,frames=0`，未再观察到持续输出（该异常并非每次可复现）；期间真实 HA/ESPHome、Sendspin仍在线，核心由用户真实对话驱动 listening/speaking/idle，未把该失败尝试计为音频验收。
- 直接用统一 FIFO 做门控真机单测：写入1秒全零 S32（352,800 B）→ `received_frames=44100,silent_frames=44100,frames=0,pushes=0,playing=false,buffer_ms=0`；再写1秒峰值1800的非零测试音 → `received_frames=88200,silent_frames=44100,frames=44100,pushes=65,playing=false(采样时已过500ms活跃窗),buffer_ms=0,last_error=""`。证明静音填充被丢弃、正常小信号仍进入统一混音，累计计数语义正确。随后 Web stop：`active=false,mode=host,autostart=false`；最终仅宿主7165/WebUI629/系统dbus203，真实HA `va_active=false`、AirPlay `ducking=false`，`/data`空闲约2.54MiB、`/tmp`约40KiB。
- 此修复提高了对异常/静音pipe输出的鲁棒性，但仍没有真实 Apple 音频验收；pyatv0.16 的 ANNOUNCE 超时仍未解决，不能据先前帧增长声称真实AirPlay播放通过。
- **阈值收紧复测**：初版阈值32相对S32满幅过低，也可能放过数字低位抖动；随后提升到 `kSignalPeak=65536`（约-90dBFS），真实音频电平远高于此。重新部署后用三种1秒S32_LE/2ch输入实测：①全零 → `received=44100,silent=44100,frames=0,pushes=0`；②峰1000的微噪声（低于阈值）→累计 `received=88200,silent=88200,frames=0,pushes=0`；③峰约1.18e8的440Hz真实S32幅度测试音（约-25dBFS）→累计 `received=132300,silent=88200,frames=44100,pushes=87,buffer_ms=0,last_error=""`。零及微噪声均不进入AirPlay路，正常幅度信号通过。随后Web stop回默认host：`active=false,autostart=false`，仅宿主8088/WebUI629/系统dbus203，HA `va_active=false`、AirPlay `ducking=false`，`/data`空闲约2.52MiB、`/tmp`约32KiB。核心哈希与部署一致。
- **更早pyatv 0.14.5仍不兼容**：在独立 `artifacts/raw/pydeps014` 安装并降级srptools 1.0后，手工RAOP连接成功、POST /pair-setup多次有响应，但 `stream_file` 仍在发出ANNOUNCE后超时（`TimeoutError: no response to ANNOUNCE ...`，EXIT=1）。启用新能量门后的设备统计保持 `frames=44100,pushes=87,received_frames=132300,silent_frames=88200`，与测试前完全相同，没有任何新帧进入；随后stop回host。软件发送端0.14.5/0.16.1/0.18均未跑通，不再沿该替代验收路径耗时，真实Apple硬件仍是必须的最终验收条件。

## 真实 Apple iPhone 首次音频流通过（2026-12-26 13:28起）

- 用户说明 iPhone 音频输出列表起初看不到设备；检查发现最终冷启动后 `active=false,mode=host,autostart=false`（默认关闭）。通过 Web `POST /api/airplay action=start` 后约10余秒变为 `active=true,mode=airplay_unified,autostart=false`，实际 mDNS 应答 `_airplay._tcp` 实例 `dingdong-airplay-00a4ab._airplay._tcp.local.`，TCP7000开放；宿主仍PID633、WebUI620、真实HA/ESPHome在线。
- 开启后真实 iPhone 立即向设备推流。`/api/status.device.airplay` 在13:28:35已见 `playing=true,frames=114752,pushes=224,received_frames=165977,silent_frames=51225,buffer_ms=9,last_error=""`；这不是主机点火进程（所有pyatv测试早已结束），而是新的真实 Apple 输入。
- 13:29:23–34 连续12次每秒采样（`artifacts/raw/iphone-airplay-real-evidence.txt`）：`playing=true` 全程，有效 `frames` 从1,450,944单调增到1,976,128（约44.81秒非静音信号），`pushes`2700→3686，`received_frames`1,669,017→2,194,201（累计约49.75秒输入），`silent_frames=218073`（约4.945秒被门控丢弃），始终 `received = frames + silent`，`last_error=""`，`buffer_ms`4–46ms波动且有持续消耗。期间真实HA/ESPHome `connected/subscribed=true`、Sendspin connected/not playing、DLNA NO_MEDIA_PRESENT、核心idle。
- 真实流的静音/恢复也被能量门正确区分：13:29:10 `frames=1015872,received=1138553,silent=122681,playing=true`；随后输入增加而有效帧一度停在1,025,024、静音计数增长到218,073、`playing=false,buffer=0`；13:29:13恢复 `frames=1052480,playing=true,buffer=29ms`，之后有效帧持续增长。说明非零Apple PCM通过、静默段没有误报或占用AirPlay ring。
- 同时设备 `/proc/asound/card0/pcm0p/sub0/status` 为 `RUNNING, owner_pid=633`，ALSA延迟约5888帧，证实解码后的AirPlay PCM进入融合宿主唯一声卡输出，而非仅网络统计。iPhone播放期间观察到主音量52→100→4→24变化；进一步核对设备日志证明来源是物理键 `key: volume up/down -> N`（13:29:03–16），**不是 iPhone 音量同步**，先前归因已纠正。这也实测了真实 AirPlay 播放时硬件音量键仍正常控制共享输出；宿主始终 `muted=false`、`ducking=false`。iPhone→设备主音量的远程同步未验证。
- **已通过**：真实 Apple/iPhone 发现（开启后）、网络连接、实际推送、shairport解码出真实非静音PCM、静音门在真实流上正确工作、统一AirPlay路接收并驱动唯一声卡、与HA/ESPHome/Sendspin宿主共存、播放时物理音量键控制共享输出。
- **尚待用户反馈/继续验收**：叮咚喇叭实际听感与音质、是否出现配对码/配对过程、iPhone侧显示名称、真实音乐下说话唤醒的duck听感、长时播放/暂停切歌/断开后重连、多房间/PTP细节。用户正在测试期间不主动stop或改变其播放/音量；autostart仍关闭。
- **持续真实播放资源采样**：流持续超过2.5分钟后（13:31:23）累计有效 `frames=6,752,768`（约153.1秒）、received7,010,617、silent257,849、pushes11,663、buffer27ms、last_error空、playing=true；ALSA仍 `RUNNING owner_pid=633`、delay约5970帧。5秒采样：宿主RSS约29,904KiB、CPU约116.2%（即约1.16个核的5秒平均，A35为双核，唤醒/AEC/音频等仍有余量但并非低占用）；WebUI RSS416KiB CPU采样0%；shairport RSS5060KiB CPU6%；nqptp RSS1240KiB CPU0.8%；avahi RSS1828KiB、自有dbus RSS1580KiB。真实HA/ESPHome、Sendspin仍在线且Sendspin buffer0/gaps0，DLNA NO_MEDIA_PRESENT，`/data`空闲2800KiB、`/tmp`6608KiB。证明真实AirPlay连续推流至少数分钟未出现reader错误、缓冲失控或进程增长异常；更长稳定性/内存泄漏尚需更长时间观察。
- **约3.3分钟延长观察**：13:32:05真实流 `received=8,867,065`（约201.07秒输入）、有效 `frames=8,609,216`（约195.22秒）、silent257,849、buffer26ms、playing=true、last_error空、核心idle/volume24/muted=false；宿主RSS仍29,904KiB、WebUI416KiB、shairport5060KiB，与42秒前基线逐项完全相同，未见该窗口内存增长。HA/ESPHome、Sendspin仍在线，Sendspin未并发播放，DLNA无媒体。用户仍在播放，未主动duck/停止。
- **真实音乐下小智聆听/duck共存通过（13:32:31–40）**：用户真实iPhone音乐仍播放时，通过Web触发小智一轮。日志 `airplay: 会话中 -> AirPlay 压到 20%（不暂停）`、13:32:32 `state=listening`、13:32:40 `8000 ms 无人开口，收尾`、13:32:41采样已 `ducking=false`。采样 `ducking` 在+1.8s已true（进入聆听前），聆听期true，窗口结束立即false；主音量全程保持24、muted=false。有效信号帧从触发前9,714,144单调增长到聆听结束附近10,155,552，完全duck窗口内9,802,144→10,155,552增加353,408帧（约8.01秒实时音频），buffer始终23–47ms、last_error空。结束时累计11,040,128有效帧/19,743 pushes/received11,297,977，真实音乐未暂停或断流；HA/ESPHome connected/subscribed、Sendspin connected未并发播放、核心随后idle。证据 `artifacts/raw/airplay-real-duck-run.log`。
- **AEC真实音乐边界**：上述聆听期间本地AEC心跳首段报告单块8088us（约101%的8ms预算）、ERLE12.6dB、复位1次；下一段7992us（约99%）、ERLE25.4dB、复位0次、上行85帧。`下行0帧`是网络下行计数，**不是本地回采参考计数**；本地AEC参考来自硬件回采ch7，不能把这个0误报为“无参考”。真实音乐下ERLE达到25.4dB且第二段未复位是正面信号，但单块耗时贴近实时预算，比此前合成注入时的约0.4ms高很多，存在CPU实时余量风险；需更长真实音乐+真人近端语音/AEC听感和性能评估，不能凭本次宣称完整双讲/AEC已验收。本次未实际说话，只验证真实音乐下系统仍持续duck与音频不中断。
- **6分钟级延长稳定性**：duck恢复后真实音乐继续，13:34:25累计有效 `frames=14,722,400`（约333.84秒）、received15,010,169（约340.37秒）、silent287,769（约6.525秒）、pushes27,159、buffer29ms、playing=true、ducking=false、last_error空；核心仍idle、PID633，WebUI620、shairport1163/nqptp1152/avahi1145/自有dbus1139与系统dbus202保持。期间主音量当前4、muted=false，未主动改变用户音量。真实iPhone推流持续超过5.5分钟无断流或错误，继续等待自然暂停/断开以验收重连。
- **HA共享状态与真实AirPlay一致**：13:35从真实HA REST读取，`media_player.dingdong_mini2_00a4ab_ding_dong_mini2_zhu_yin_liang` 的 `state=playing`、`volume_level=0.08`、`is_volume_muted=false`、`supported_features=4620`；独立只读传感器 `设备主音量=8.0%`、`当前说话人=未知`、`声纹状态=未录入…`、运行时长约0.15h。与设备 `/api/status` 当前 `vol=8,muted=false,airplay.playing=true,voice_count=0` 一致；有效帧已超过16,533,792。说明真实iPhone/AirPlay播放与物理键音量变化同步反映到真实HA媒体实体/只读传感器，可供自动化/展示；未测试由HA在AirPlay播放时改音量/停止的仲裁行为，未主动操作以免打断用户。
