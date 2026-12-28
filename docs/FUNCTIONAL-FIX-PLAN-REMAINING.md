# 剩余功能问题修复方案（待批准，不执行）

基线：`ec2db1a`。范围仅限功能可靠性与正常使用体验；认证/TLS/CSRF/恶意输入不纳入本批。

## 0. 原则与批次

- 每批单独提交，可单独回退；先修用户日常能感知、根因清楚的项，再做高风险并发改造。
- 任何涉及线程/持久化的改造先写状态所有权与锁顺序，再改代码；禁止持锁做网络/解码/长计算或 join。
- 每项流程：读调用链→小改→完整diff自审→交叉编译→针对性测试→真机回归→提交。
- 真机只操作JYZ6543；先备份配置/二进制，配置测试使用可还原的最小字段，不覆盖用户自定义。

## 第一批：日常最容易感知的功能缺陷

### P1. Web提示音恢复默认/清空配置 + 前端配置一致性

**根因**
- `saveConfig`把“hidden且value为空”的控件当未修改跳过，导致`wake_prompt_wav`与新增`esphome_wake_prompt_wav`从WAV切回默认/内置音时根本不提交清空值。
- Web保留行内注释/引号原文，核心解码后使用；重复键核心last-wins、Web first-wins；缺失配置文件Web报500；范围/NaN校验不一致。

**方案**
1. 保存收集逻辑只跳过没有`name`的内部隐藏控件；有name的配置字段即使空也提交，让后端显式写入空值。区分“未修改”和“清空”用已有`changedCfgKeys`，不靠value是否为空。
2. `ConfFile`分离raw与decoded value：解码规则与核心`strip_comment/unquote`一致；set保留原行尾注释，只替换值的部分；避免保存先进把合法值变0。
3. 写盘前规范化验证：`F_STR`拒绝CR/LF/NUL等控制字符并按字节上限校验；`parse_double`与核心均`isfinite`并完整消费；整数严格解析。范围与核心统一：`listen_voice_rms`按核心100..5000；其他字符串按实际上限或明确返回“将截断”。
4. 重复键载入时统一以最后一项为有效值，编辑最后有效项并清理/规范化重复；缺失文件ENOENT视为空配置可新建；读时剥UTF-8 BOM；保存用临时文件+fsync/rename并检查错误。
5. custom模式用与核心一致的URL解析校验（至少合法ws/wss、host/port）；`bt_speaker/bt_proxy`冲突保存前拒绝并说明，不再保存后静默降级。仍保留`bt_proxy`依赖esphome。
6. 前端轮询加单飞/序号防旧响应覆盖；保存时锁定表单或记录编辑代次，不吞保存期间的新草稿；这些可与配置校验同批但分开提交，便于回退。

**验收**：核心/WebUI编译、Node语法检查；API取配置→模板默认/内置音/WAV间切换实际落盘；无效NaN/换行/URL/冲突返回400且原文件哈希不变；带注释volume值和重复键测试；真机保存后恢复默认音效并重启确认日志加载的是内置音、不是旧WAV。

### P2. DLNA暂停/停止/静音尾音与Seek体验

**根因**
- Pause/Stop/SetMute只停止后续push，不清已排队Media ring、不关总线输出门；已写入ALSA的块仍会播。
- SOAP Seek立即回200/更新位置，worker失败只记错误；AAC SBR拖动按1024样本错误估算。

**方案**
1. player所有控制入口串行化：一把生命周期/控制锁保护open/stop/resume/seek；`open`调用内部`stop_locked`防递归；阻塞join不放着工作线程需要的g_mu，先通知再join。HTTP处理线程可等待控制锁，但不持锁访问其它全局。
2. 引入明确的DLNA输出门：状态为Pause/Stop/静音/切换中时，将Media路增益关闭并清空未播放ring；恢复Playing时按duck与用户音量重新打开。ALSA已混合的当前块无法撤回，目标是去掉0.4～0.8s排队尾音，保留不可避免的硬件缓冲尾约0.14s并在报告如实说明。Voice路不受影响。
3. `dlna_player::seek`改为可确认结果（带超时的完成回执）：worker在安全点执行，成功后才提交位置/重启时钟；失败/超时恢复原位置，SOAP返回Fault；状态事件不得先报成功。
4. AAC seek改为按实际输出采样率累计PCM输出样本；用解码后累计到目标，遇EOF/坏帧未达目标返回false；HE-AAC 2048输出与LC1024都测试。
5. 未知总长MP3：显式记录自然EOF，重播从0；有Xing/Info仍按容器总长。

**风险**：锁顺序和控制线程停止条件易死锁；增益门需与duck统一计算，不能出现暂停后恢复仍静音或覆盖用户静音。为此先加状态/锁注释与测试，再改行为。
**验收**：本地HTTP chunked/Range测试源：播放中Pause/Stop/Mute后测量尾音；Seek成功与拒绝路径；HE-AAC样本；正常DLNA连续播放/切歌、duck/静音/解除不回归。

### P3. DLNA解码错误分类与异常输入边界

**方案**
1. 解码器契约明确：`>0`帧、`0`正常EOF、`<0`解码/IO错误，并暴露错误文本；MP3/FLAC/WAV/AAC分别检查底层错误码，不能把坏帧统一当0。
2. AAC允许有限连续坏帧后按错误结束，worker进入error状态，绝不将损坏/截断流静默标记为播完；正常试听片段/总长高报逻辑保留。
3. AAC输出声道或采样率动态变化：首选拒绝变化并报格式不支持，绝不在原分配尺寸上写新跨度；FLAC/WAV在分配前限制合理采样率（如8k..96k）与1/2声道，异常头返回可读错误，避免数百MiB分配或bad_alloc终止。
4. 保留极短/损坏本地WAV错误返回，不在提示音加载中抛出未捕获异常。

**验收**：用仓库/生成的无害损坏样本测截断MP3/AAC、坏CRC/坏头、声道变化工具样本（不依赖网络恶意源）；正常MP3/FLAC/WAV/AAC相等性回归。

## 第二批：持久化数据与诊断正确性

### P4. 声纹事务式持久化与实时路径

**方案**
1. `Enroll/Delete/Clear`全部在独立候选快照上操作：候选成员、候选特征库；保存函数写同目录临时文件、检查write/fsync/close/rename错误并原子替换。
2. 只有保存成功才在g_mu下交换成员/模型/UBM/flags；任何失败保留旧成员和旧模型，识别继续用原模型，界面明确报IO错误。进程崩溃时旧库或完整新库二选一。
3. 读取数据库先校验文件大小/头/每成员nf/g_total上限，再分配；损坏库只禁用声纹并报原因，不影响核心启动。
4. 模型用不可变快照共享：worker锁内取快照，锁外GMM打分，回锁按generation发布识别结果；feed只写独立有界缓冲。若完整重构风险偏高，先提交事务修复，再将性能重构作为独立commit，便于定位回归。
5. 命令文件clear/delete统一走busy检查。

**验收**：独立host测试或临时db_path测试：正常Enroll/Delete/Clear；模拟只读/写失败/短写/rename失败，内存与旧文件哈希不变；损坏nf不分配；多成员识别期间编码feed延迟对比。真机测试前备份voiceprints.dat。

### P5. AEC诊断统计数据竞争

**方案**：编码线程写的`g_in_energy/g_out_energy/g_out_silent/g_out_speech/g_out_base/g_reset_count/g_weight_clamps`统一纳入小锁或atomic；多字段take/peek在锁下生成一致快照后清零。仅编码线程内部使用的ratio/warmup等不改锁，避免无谓热路径开销。检查take/peek全部调用点，保持“take清零、peek只读”语义与日志不丢计数。
**验收**：编译+状态/日志并发压力，ERLE/复位计数不异常；正常TTS后ERLE统计仍有效；不改AEC算法输出。

## 第三批：卡死/生命周期风险

### P6. ALSA总deadline与协商结果

**方案**：nonblock设置失败不再假装成功；write/wait/recover每个阶段用单调时钟总deadline；wait<0/EINTR区分处理，持续EAGAIN到上限返回可恢复错误交writer现有reopen；检查period/buffer near与采样率实际值，协商不符拒绝或记录实际；underruns改atomic。保持ALSA句柄单writer所有权。
**验收**：正常连续播放/TTS/三路混音/重启音频；host模拟API故障无法完整替代真机，至少用故障注入/mock验证EAGAIN循环不会无限卡，真机长稳观察。

### P7. 蓝牙模块stop与监督竞态

**方案**：统一蓝牙音频模块状态锁，stop先禁重启、唤醒条件变量、join reader，再取最终child PID优雅终止；reader退出不能直接return留下running误报，需通知监管状态和清error；spawn后先登记PID再允许stop抢走。保留已验证的“原厂栈死→helper退出→核心监督spawn新helper”。
**验收**：正常开启/停止/重启核心多次；快速stop撞自动重启压力（可重复10次）；确保btservice/助手无孤儿、再次启动可播放；不破坏已通过的kill btservice自动恢复。

### P8. 实验BLE代理与MCP/闹钟/部署收尾

- BLE环改真正SPSC或自旋锁保护满覆盖，生产者不倒退tail；register_app失败进入可重试态；Conn分别记录VA/BLE/states订阅，所有应答单播；ApiServer stop退订清ring/状态。默认仍关闭，避免影响蓝牙音箱。
- MCP数值检查finite/整数/范围；带_meta的legacy请求只有存在新版protocolVersion才走modern校验。
- 闹钟检查write/fsync/rename错误并回传；单次(past)禁止或明确顺延，不能假成功；seq零填充或数值排序。
- deploy uart用SHA-256/己方内容标记，不能按大小判断；停脚本等待核心给蓝牙至少完整清理窗口，仅在超时后强杀。
**验收**：代码走查、编译、针对性最小测试和重复启停；部署脚本改动先只备份校验/不实际运行破坏性boot。

## 第四批：Sendspin剩余恢复边界

### P9. Sendspin读期限、格式、增益重放、监督与统计

1. `ss_ws`每帧读入带总deadline，仍允许大帧正常传输但不得无限续期；超时/stop标志可中断，关闭fd让recv返回；不得把半帧当空闲。
2. `stream/start`校验codec为协商PCM、rate/channels/bitdepth匹配；只接受active流内S16 PCM，其他报协议错误并断开重协商；升/降PCM完整测试。
3. `xz_sendspin`把状态、目标gain、总线apply放同一锁；`audio_out` restart显式按g_muted/g_ducking/base重新下发；stop join后清Sendspin ring，push前复查run；worker早退复位running并通知supervisor。统计字段改atomic。
4. 保留按连接重置clock与已修正的迟到重锚；不改变已验证的PCM正常播放数学。
**验收**：host协议测试EOF/RST/半帧/超时/非法格式；真机MA播放、暂停/恢复、duck、静音、MA重启；不把单元测试冒充完整MA回归。

## 执行顺序与停点

1. P1→P2→P3：最能改善日常体验，先完成并真机验收。
2. P4→P5：数据一致性；声纹先备份数据，分开“事务修复”和“锁外性能”。
3. P6→P7→P8：低频高风险及独立实验项，小步提交。
4. P9最后收Sendspin边缘。

每批完成后汇报：实际改动、diff复核发现、编译/测试结果、真机证据、未验证边界；若某项改动触及架构且验证条件不足，只提交已验证的独立部分并明确暂停项，不堆未经验证的大补丁。

## 方案自审

- **锁顺序**：DLNA控制锁→通知g_mu→join；worker不反向取控制锁。BLE/MCP/声纹避免持锁网络或回调。实施前再逐函数核对。
- **回滚**：每批/高风险子项独立commit；配置测试用备份哈希核对；声纹/部署操作先备份。
- **不过度承诺**：ALSA DMA冻结、真人听感、真实HA/MA现场只能部分自动模拟，报告区分代码级/测试/真机实测。
- **不重复已修项**：Sendspin SIGPIPE/基础错误、时钟重置、DLNA chunked、音量互斥、AEC暖机、蓝牙恢复、双提示音/唤醒词不在本计划重复。
