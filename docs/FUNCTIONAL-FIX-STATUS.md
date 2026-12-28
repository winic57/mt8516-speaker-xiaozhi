# 功能修复实施与复核记录

基线：`6659c97`。每批均先读调用链、最小修改、检查完整diff、编译、真机验证后独立提交。

## 已完成并提交

### 9a3884e — 未激活HA语音独立（4B，用户指定优先）

- `esphome::start`在official联网/激活前启动；待机服务驱动`tick`，任何早退由RAII停止。
- 待机采集线程直接复用6麦BeamSum+HighPass形成16k/mono上行，经`esphome::feed_uplink`发给HA；不依赖`Session::start`、云ws或小智绑定。
- 本地“天猫精灵”命中且HA已订阅时发起真正HA轮次；HA未运行/未订阅才回退原离线提醒。Web“与HA对话”待机也可用。
- 即使激活提示音素材不可用，只要`esphome=1`仍启动采集/唤醒供HA使用；HA活跃时统一duck媒体。
- **代码复核发现并修正**：最初只把激活素材成功作为启动监听条件，复核后放宽为esphome开启即启动；DOA日志改为实际路由值。
- **验证**：交叉编译通过；JYZ6543真机（official未绑定、esphome=1）日志确认API/mDNS独立就绪；用`tools/fake_ha_va.py`模拟HA，通过Web触发收到上行3200B、TTS 25600/16000/12800B、`announce_finished=[true]`、无错误。未用真人喊话或真实HA完整语音内容验收。

### 38662c7 — 并发/音频/蓝牙/DLNA/UI一批

- 音量静音：`xz_volume`状态修改+apply由同一互斥串行化，消除旧目标后写覆盖。
- AEC：删除第二套全局暖机计数，bypass/warming_up统一看线性AEC仅在有效参考块递增、reset归零的`warmup_`。
- 蓝牙恢复：助手用`waitpid(WNOHANG)`回收；运行期原厂栈死亡后助手以code3退出，由核心已有监督线程2秒后fork全新助手，避免同进程在死RPC上反复初始化失败。
- `audio_out`分路记账补BtAudio，数组与边界统一`kSrcCount=5`。
- 全局忽略SIGPIPE；Sendspin socket写加MSG_NOSIGNAL、EINTR重试，recv硬错误标记断连，发送失败标记失效。
- DLNA chunked：头同包预读body进入`recv_raw`预读队列，经`fetch`统一解块；`hist_`只保留payload。
- Sendspin默认UI改真实默认开；配对码恢复上报Web并在ESPHome启动时注入HA API setter。
- **代码复核发现并修正**：首次编译`err_`是`const char*`不能拼动态strerror，改固定错误标识后编译通过；蓝牙第一版试图助手内原地重启，真机发现专有RPC持续-5/pty EIO，改为退出交核心监督重启。最终真机kill btservice后：核心日志助手PID28200退出code3→2秒后新助手28372→gap/a2dp/on_off/sink_enable成功“BT speaker enabled”；最终第三批重启后助手29515/btservice29521存活。
- **验证**：核心与glibc助手交叉编译通过；JYZ6543实际运行，DLNA/Sendspin/AirPlay/蓝牙全部启动并连接MA；Web静态app.js确认新默认文案；配对码字段非空且SP:开头；Web设volume68/mute1再恢复52/mute0，日志按顺序应用，最终状态52%/未静音。AEC暖机与DLNA chunked仅编译/代码复核，尚无专项声学或chunked源实测。

### 4490131 — Sendspin时钟与增益

- 每条新`serve()`连接清空offset/delay/samples/bestRTT/prev/playtime/sched/skip计数，旧MA基准不遗传。
- 连续21块迟到不再只重置playtime：按当前error反推修正offset，清空测量状态重新测时，并让当前块走正常入队，之后由可信`server/time`重新基准；期间短暂直通。
- 正增益按实际系数乘并饱和；非有限增益回退1.0；只有接近1才直通。
- **验证**：编译通过；JYZ6543新核心启动后MA自动反连，日志显示新连接`时钟同步 #1(基准)`及后续差分，HA语音回归成功（探针确认已订阅后）。正增益配置、极端offset/丢块模拟未在真机注入。

### ec2db1a — 双助手独立唤醒提示音、Web自定义唤醒词与分域校验

- 用户真机复测反馈：喊“天猫精灵”进入HA时没有唤醒提示音。根因是旧`start_esp_route`直接`begin_voice`从未调用任何play_wake；待机独立路线同样直接发请求。
- `prompt`新增独立ESPHome/HA槽位：默认内置短“叮”，与小智默认WAV“在呢”天然不同；HA可选默认人声/跟随小智/目录内任意WAV/内置音，小智继续独立选择原提示音。
- 待机独立HA路线和正常激活模式都改为：本地播HA提示音→等标称时长+至少180ms守卫+120ms余量→再发VoiceAssistantRequest/上行，避免提示音进HA STT。重复唤醒在提示音/守卫期间忽略；HA失败只补offline不重播提示音。
- WebUI“双助手路由与名称”新增两个独立下拉框，支持厂商离线模型六词：小智小智、天猫精灵、小美小美、小秘书、小管家、你好天猫；明确不是任意自由文本。选词冲突时页面自动调整另一方，Web保存后端相同词返回400，核心加载时验证词名存在且不相等并纠正手改旧配置。
- **复核/验证**：核心与WebUI重新编译；Node `--check app.js`通过；部署JYZ6543核心11769、WebUI11635重新启动；真机日志确认`prompt: ESPHome唤醒音=(内置合成音)`、小智默认WAV不变；新Web `/api/config`含独立`esphome_wake_prompt_wav`字段；向`/api/config`提交两助手同词返回HTTP400且设备配置保持默认两词不变。实物听感（喊话+录听两声不同）及激活后模式真人回归仍需下轮人工确认；没有把自动调整/静态验证冒充实听验证。

### c1534d5 + 后续util修正 — P1首批：提示音可清空、严格校验（已真机验收）

- 前端不再跳过有name但值为空的隐藏提示音字段，可选回默认/内置音后显式提交清空；后端原已支持已有键写空。
- F_STR拒绝换行/制表符等控制字符并按max_v执行字符串上限；`listen_voice_rms` Web范围收拢到核心100..5000；解析double拒绝NaN/Inf；核心整数/浮点要求完整消费且finite。
- custom模式ws_url要求ws/wss及非空主机；bt_proxy与bt_speaker同时开、或bt_proxy不配esphome时返回400；唤醒词仍校验不同。跨字段校验先按核心规则剥注释/引号，避免误拒手写合法引用值。
- 核心aec/dlna非法数值回默认不再静默关闭；dlna非法布尔归1。
- **验证边界**：核心/WebUI交叉编译通过，Node `--check`通过，`git diff --check`无错误。设备重连后序列为`JYZ22473`（同一MT8167、原数据/版本时间戳一致），已部署并真机验收。首轮发现NaN仍返回200：原因是补丁误加了`isfinite(long)`到parse_long而非strtod；立即恢复配置哈希并修正double分支后重测，NaN/Inf/垃圾整数/编码换行/坏URL/蓝牙冲突/超65字节area全部HTTP400，配置哈希保持不变。设置HA提示音为WAV路径再提交空值成功写入`esphome_wake_prompt_wav=`，测试后恢复原配置并核对SHA-256。原始白名单F_STR误报、注释值显示、重复键/缺失文件/BOM与前端轮询重入尚未全部完成，不标已修。

### 7bc4d52 — P2a：DLNA控制互斥与停止/暂停/静音清排队尾音

- `dlna_player`新增控制锁，open/stop的join和`g_thr`赋值串行；open内部使用`stop_locked`避免递归锁。工作线程不反向取控制锁。
- Pause、完整Stop、SOAP SetMute(true)时清空Media总线尚未消费的ring；`stop_music`与`player.stop`双保险清尾。已送入ALSA硬件缓冲的当前块无法单独撤回，不宣称物理瞬时静音。
- **复核/验证**：补充audio_out头后交叉编译通过，diff自查无锁递归。部署到`JYZ22473`；首次重启新进程启动时旧进程仍占8090导致DLNA自身降级，确认端口释放后再次重启，14:37:50核心4686日志确认DLNA 8090、SendSpin 8928、蓝牙助手4697、ESPHome独立服务全部启动；API状态音量52/未静音。未进行真人听感尾音测量，Seek回执/AAC/损坏流尚未实施。

### P2b首批 — DLNA失败回执与未知总长重播

- `xz_dlna::play_url`不再接受本身不支持的https；调用方会在起流前收到false，而不是先成功再由线程异步失败。
- 无总长MP3自然结束后再次Play：worker已退出、transport stopped、位置非零且无错误时从0起流；错误中断保留位置和错误用于重试，手工Stop已归零不受影响。
- SOAP Seek在“应播放但worker已退出”时先尝试open(ms)，失败直接返回711且不提前改写位置/发成功事件；成功后不再重复写seek原子。活跃/暂停worker仍走原seek异步入口，因此百分百确认回执和AAC SBR修正仍未完成，未夸大。
- 编译并复核diff通过；部署`JYZ22473`新核心7858、助手7870；15:48:20日志确认DLNA8090、ESPHome独立启动，蓝牙助手正常。未进行针对性未知MP3/Seek真机媒体样本回归。

### 34625f6 — P3a：声纹写盘事务化与数据库边界

- 后台Enroll先在独立候选快照追加特征、先用背景UBM建候选模型，再写库；只有模型训练和fsync/rename全部成功才在g_mu下交换g_spks/g_models/g_ubm并置可用。训练/写盘失败保留旧成员和旧模型可继续识别，不再先改在线库。
- Delete/Clear也只改候选快照；写盘失败保留旧状态。全清/删最后成员允许空库并清模型；非空但特征不足则与旧逻辑一致明确报告模型暂不可用。Rename原已成功才改内存名；test::enroll_pcm也改成功后才提交。
- db_save检查fwrite/fflush/fsync/fclose/rename，失败清临时文件；rename后对父目录fsync（失败不强回滚已提交库）。
- db_load读取fstat总大小，校验成员≤32、帧数1..1500、每段字节不超过文件剩余；任何截断/非法整库忽略不部分加载，防止超大nf分配。运行库只有ubm.bin，尚无用户voiceprints.dat；未损坏真实数据。
- **复核/验证**：首次编译发现目录fsync的局部变量作用域错误，修正后交叉编译通过。已部署`JYZ22473`核心9370/助手9381，15:51:11日志确认启动、DLNA/ESPHome正常。未做注入写失败/损坏库文件的真机测试，不宣称已实测这些故障路径。

### f93a4b4 — MCP严格整数与legacy兼容

- `get_int`只接受有限、整值、int范围内的JSON数；50.9/-0.4/1e300等不再截断或UB，返回-1由现有范围检查拒绝，不执行错误音量/颜色。
- `_meta`只含progressToken等扩展键时按legacy处理；只有出现新版protocolVersion键才进入modern强制校验，修复旧客户端带进度令牌被-32602拒绝。
- 交叉编译及diff复核通过；未单独搭建MCP客户端做真机协议回归。

### dd13d21 — P5 AEC统计并发

- 跨线程可见的in/out/silent/speech/base能量由小互斥保护；run_block写入，take/peek在锁内生成一致快照/清零。reset/clamp计数改原子exchange/load。
- 不改AEC滤波公式、NN或增益；锁不覆盖xlog之外的阻塞IO。编译通过；与MCP修复合并部署，15:54:11新核心10965/助手10975，日志确认DLNA8090、蓝牙、ESPHome全部启动。尚无真机ERLE统计对照数值，不宣称声学指标已测。

### 44cf43f — Sendspin增益状态串行与音频重启重放

- mute/duck状态变更与目标计算、set_gain放进同一`g_gain_mu`，`g_last_target`改锁内普通整数，消除两个线程交错使旧ramp覆盖新状态的窗口。
- 新增`xz_sendspin::reapply_gain`：音频输出重建后由`xz_volume::reapply`调用，清除上次目标缓存，重新应用静音/duck仲裁层；新增`ss_player::reapply_base_gain`以ramp0重新应用播放器软静音和MA用户音量，避免重启后静音/MA音量丢失。
- 锁顺序为xz_volume g_apply_mu→xz_sendspin g_gain_mu→audio_bus，无反向调用；编译通过。未做真机MA重启音频输出/MA滑块重放实测。

### 9f5cea1 — 蓝牙模块stop与reader重启登记竞态

- 新增g_life_mu串行start/stop；reader的“检查g_run→fork→登记g_child”受g_spawn_mu保护。
- stop先在life锁下清g_run/g_enabled，再持spawn锁取最终PID并SIGTERM，释放spawn后join reader，避免持spawn锁等待reader造成死锁。若reader已在stop前fork，stop会等其登记完并杀新PID；stop后reader只看到false不会重启。仍保留7秒优雅等待后SIGKILL。
- 编译、diff复核通过；部署JYZ22473核心12910/助手12921，15:57:47日志确认DLNA、蓝牙助手、ESPHome启动正常。快速stop撞自动重启压力和真实蓝牙断开/重连尚未实测，仅验证正常启动。

### ecdb514 — P6 ALSA非阻塞必须成功与写总deadline

- `PcmOut::open`不再把`snd_pcm_nonblock`失败当可忽略警告：关闭句柄、填错误并返回false，避免已打开的阻塞PCM在DMA异常时永久卡住唯一writer；上层沿用重开逻辑。
- `write`加入steady_clock单调1000ms总deadline；EAGAIN/零写入/recover循环共用同一期限，`snd_pcm_wait`切片取剩余时间（不超过200ms）。超时或wait返回错误都转-2由现有连续停滞软恢复/重开处理，不再能靠“再等200ms”无限续期。
- 不改混音、PCM参数协商、underrun计数或正常批量写入。编译及diff复核通过；部署真机新核心13833、助手13843，日志显示`speaker ready: hw:0,0 44100/2ch/S32 (1024 frames x 6 periods)`，SendSpin时钟差分级、API订阅正常；未做DMA冻结故障注入，未改协商拒绝策略，不宣称ALSA全项完成。

### 30d93db — 部署uart内容哈希保护与停服窗口

- deploy.ps1不再用“文件大小是否等于模板”判断当前uart是否原厂：通过ADB拉回主机计算SHA-256，与模板不同就备份；备份后再拉回核对哈希一致才允许替换；安装后再核对最终哈希。设备无需sha256sum，临时文件清理，不改现有原厂备份。
- 首次PowerShell5语法解析失败，定位为补丁混合LF/CRLF导致（规范化换行后0错误），规范脚本换行且git仅显示实际代码差异；`sh -n xiaozhi-stop.sh`通过。
- 停服脚本优雅等待由5秒增至12秒，使核心回收蓝牙助手（可能最多7秒）有窗口，再超时才SIGKILL。仅静态语法/差异验证；未执行会改设备boot钩子的deploy boot模式，未改设备当前uart/启动脚本。

### c796b89 — 闹钟过去时间、写入原子性与失败回滚

- Web新增单次闹钟先严格验证HH:MM，再用mktime校验真实日历日期（2030-02-31拒绝）且目标必须晚于当前时刻；仅一次选择已过时间时，页面明确顺延到明天并在成功后提示。核心apply_line也独立校验日历/未来，防止其他命令入口绕过。
- 闹钟保存检查fwrite/fflush/fsync/fclose/chmod/rename，失败清tmp并保留旧文件；添加/删除/启用切换失败回滚内存，不再出现界面排队成功、内存变了磁盘没变的假保存。响铃后的last_fire写盘失败仍先保证当次响铃并记录警告，没有事务式重试，不夸大为完全事务。
- **复核/验证**：核心、WebUI编译及Node语法检查通过；部署JYZ22473核心17046、WebUI16942、助手17057。部署中曾发现手工覆盖核心未保留+x导致启动脚本报missing executable，立即chmod755并核对启动日志正常，非程序缺陷但部署命令今后必须先chmod再mv。真机API验证非法时间、25:00、过去日期、不存在日期、今日已过时刻全部HTTP400，`alarms.conf`前后SHA-256一致；未新增真实响铃或修改现有计划，真人响铃未测。

### d240d4f — Sendspin WebSocket慢头/慢帧总deadline

- `ss_ws::recv`拆为：帧头共用调用方空闲超时；帧头完整后，扩展长度、掩码、负载共用同一个单调frame_deadline，不能靠逐字节缓慢到达反复续期。
- `read_exact_deadline`每次`recv`按剩余预算重设SO_RCVTIMEO，总预算耗尽EAGAIN区分干净帧边界空闲与半帧超时；EINTR仍重试但受同一deadline约束，硬错误/ FIN仍走原有peer_closed重连。
- 编译及diff复核通过；部署JYZ22473核心18498/助手18510，16:07:36后日志确认ESPHome/DLNA启动，MA Sentinel握手成功并建立时钟同步基准。未进行恶意慢滴流自动化测试，也未执行stream/start格式严格拒绝（无可验证的真实MA字段样本，贸然拒绝可能破坏正常播放）；保持未完成。

### 165339e — BLE广播环形缓冲并发与满策略

- `ble_proxy`的MTK回调与fake_source可能同时生产，原“无锁SPSC+生产者满时推进tail”不成立。改短互斥保护入队/批量出队（每项仅拷贝≤62字节结构）；满时保留读者未取样本、丢弃新样本并计数。默认关闭/扫描占空比/注册重试逻辑未改。
- 编译、diff复核通过；仅随核心部署烟雾确认其他服务正常。BLE代理默认关闭且无HA BLE现场，未启用实验功能做压力或端到端验证；BLE/GATT完整代理不在本次范围。

### 16fec7a — Sendspin统计字段原子化

- `g_skipped_chunks`、`g_clock_best_rtt`改原子，serve写/日志与stats跨线程读不再数据竞争；printf显式load。首次编译因原子类型直接传可变参数失败，改为显式load后通过；不改排期、时钟校准或音频数学。
- 部署JYZ22473核心19837/助手19851/WebUI16942，16:09:56启动日志确认DLNA、蓝牙、ESPHome正常；16:09:58 MA握手成功并出现新时钟基准/差分样本。未做播放中统计压力或真人试听。

### 2b87f48 — P3b声纹锁外不可变快照评分

- 模型提交（初始化/录入/删除清空/改名/测试录入）在锁内构建`shared_ptr<const Recognizer>`，保存models、ubm、names与阈值；worker的Turn、TurnLive、Test及test API仅锁内取指针，特征提取和整段GMM打分全部移出g_mu，feed上行不再等待评分/训练读锁。
- g_model_gen随模型/名称提交递增；Turn结果回锁时校验generation与turn_gen，旧模型迟到结果丢弃，不覆盖新模型或说话人；Test遇模型更新则清结果并提示重新试识别。阈值、打分算法、特征和反馈逻辑未变。
- 编译及完整diff复核通过。部署遇到`/data`仅余约2.2MB、stripped新核心2.437MB无法推送.new；旧进程/旧文件保持正常，本地备份旧核心后停止进程并原地写入/tmp已验证的新文件，核对设备最终大小一致。手工启动与看门狗几乎同时拉起产生两个实例，立即保留自动实例21764、杀掉手工21766，确认最终单核心21764/助手21962；后续部署不得在kill后盲目再手工启动，应先查进程。新核心成功与MA握手并出现时钟基准。设备目前无voiceprints.dat真实成员，无法实测多成员延迟/识别一致性和迟到generation场景，不宣称性能数值已验证。

### 61a62d0 — Sendspin stream/start严格格式校验与音频帧门控

- 真机新核心日志首次给出明确协商证据：MA server `codecs=pcm:1 flac:1 opus:1`，本地client/hello声明2声道/44100Hz/16bit。以此为依据，`stream/start`必须同时满足codec字符串忽略大小写等于`pcm`、有限数值sample_rate=g_cfg.sample_rate(44100)、channels=2、bit_depth=16，否则记录可读错误、清Sendspin ring、g_playing=false、返回关闭会话等待重协商；不会先清旧流缓冲并假装开播。
- 二进制type4音频帧仅在g_playing为真（通过校验的stream/start之后）才交给handle_audio；stream/end/clear既有逻辑不变。未改握手声明或音频数学。
- 编译、diff复核通过。部署前将设备轮转旧日志暂存到/tmp释放/data空间，成功推.new并原子替换；仅kill旧核心由看门狗拉起单实例22838/助手22849，16:15:03后日志确认DLNA/ESPHome启动、16:15:05 MA握手和时钟基准正常。未触发真实MA播放，合法PCM实际开播与拒绝FLAC/Opus/异采样率收到真实stream/start的现场回归仍待用户播放时验证，不宣称真人播放测试完成。

### 452b482 — P2b DLNA同步Seek回执、AAC实际输出帧定位与致命解码错误

- `dlna_player::seek(ms,timeout)`改同步回执：请求带递增id；worker接手后在锁外调用解码器seek，成功才清旧Media队列、重置ToBus/帧时钟并登记完成；失败登记false。SOAP仅收到true才更新dlna_state位置/发事件，活跃或暂停worker失败返回711；STOPPED无worker仍只记录下次Play起点，保持原语义。
- 超时仅在请求尚未被worker接手时撤回，返回失败后不会迟到执行；已被接手则等待明确完成，避免超时后音频又跳导致状态错位。重叠Seek直接拒绝；worker退出/stop清pending并唤醒等待者；锁内复查active防止向已退出线程投递白等。
- AAC seek不再用固定1024样本；有时长时按容器总输出样本/样本数估算实际帧率（HE-AAC约2048）并预留2样本回退，逐实际解码PCM帧丢弃到目标；无可靠时长从0精确解码到目标，宁可慢不错误外推。EOF/致命错误未到目标返回false。
- AAC中途声道数变化改为致命格式错误，停止拷贝并上报具体错误；文件索引偏移超出实际数据标为截断/索引损坏；worker状态与日志透出解码器错误。普通坏AAC帧的有限容忍策略未改。
- **验证边界**：三轮编译全部通过，最终diff检查无错误。部署前暂存轮转日志释放/data，原子替换后由看门狗拉起；首启因旧进程刚强杀后8090短暂占用DLNA降级，再次单实例重启后DLNA已监听`0.0.0.0:8090`，16:19:37日志确认DLNA/蓝牙/ESPHome正常，最终核心25324/助手25335，配置哈希未变。未用真实MP3/FLAC/WAV/HE-AAC媒体做Seek成功/失败真机听感回归，也未完成其余格式的EOF/错误码彻底分类；不将编译和启动冒充实测定位精度。

### 35e40e9 — 其余DLNA解码器IO错误传播与ALSA协商采样率拒绝

- MP3/FLAC/WAV解码器保存Stream指针；底层dr库读到0帧时，若Stream结束原因为kError（连接断/读超时等），返回-1并透出“网络读取错误”，不再让worker当正常EOF；真正Content-Length结束/FIN且无错误仍按原EOF/提前结束判定。AAC既有slurp/致命错误路径沿用。dr_mp3/dr_flac/dr_wav内部纯码流损坏若无错误API仍可能返回0，未宣称所有码流损坏均可识别。
- ALSA `config_pcm`遇到`hw_params_set_rate_near`实际采样率与请求不同直接失败，不再注释为可继续；上层时钟/帧计算固定按请求率，设备实际协商成别的率应拒绝启动。周期/缓冲实际值未增加getter校验，保持未完成。
- 编译及diff复核通过；部署JYZ22473前暂存轮转旧日志，单实例自动拉起核心26554/助手26565，16:21:47日志确认DLNA监听`0.0.0.0:8090`、蓝牙/ESPHome启动、16:21:48 MA握手成功，stdout确认声卡`44100/2ch/S32 (1024 frames x 6 periods)`就绪。未做断网/超时真机媒体测试或非44100硬件协商故障注入。

### cb1f6e3 — P1剩余：Web配置解码与核心一致、保存保留注释/引号、重复键与缺失文件

- `ConfFile`按核心规则仅在空白后的`#`截断行内注释，trim后去成对单双引号并trim；`get`取最后一个重复键（核心last-wins），不再显示已失效首项。
- `set`编辑最后一个有效项，保留该行原始缩进、等号后空白/值后空白、行尾注释；其它重复项原样保留。读取剥UTF-8 BOM；ENOENT视为空配置可GET/保存新建，其它IO错误仍报错。API跨字段校验已直接使用解码值，保留原逻辑。
- **真机验收**：WebUI增量编译部署PID27523；临时推送带BOM、引号、中文值、行内注释、重复volume的合成配置，GET正确返回`server_mode=official / volume=50（末项）/ dlna_name=测试 名称 / dlna_duck=0.2`；POST `volume=55`只改末项并保留原注释/空白/首项/中文引号。临时移走配置后GET返回HTTP200、52字段且volume present=false；测试后恢复真实配置，SHA-256回到基线`D303889C...C60653E205`，未持久修改用户配置。核心继续原内存配置运行。前端status轮询经核对不重绘配置，未改轮询代码。

## 尚未实施（继续按已批准方案）

### 8b0f4a3 — P6补全：ALSA提交后实际rate/channels/period/buffer回读

- 动态绑定`hw_params_get_rate/channels/period_size/buffer_size`（可选符号，缺失不阻断旧libasound）；hw_params提交后校验实际采样率=请求、声道=请求、period>0、buffer≥请求写入帧数且period≤buffer，不符拒绝打开；stderr记录实际协商值。
- **真机证据**：部署JYZ22473单核心29888/助手29898，启动日志全服务正常；stdout实际输出`[alsa] negotiated 44100hz/2ch format=10 period=1024 buffer=6144 frames`及对应`[aout] speaker ready`，捕获路径也输出`[alsa] negotiated 16000hz/8ch format=10 period=320 buffer=1280 frames`。回读值与此前固定声明一致；真实非44100播放/异常周期硬件故障注入仍未做。

### 9a2dbd9 — P2a补全：worker推入与清队列互斥

- 新增`g_push_mu`只覆盖“检查run/暂停/静音→push_s32→推进out_frames”与清Media队列，不覆盖解码/网络。pause先置paused再持锁清队列；SOAP SetMute(true)先置静音再调`dlna_player::flush_output()`持锁清；stop join后持锁清。清队列后刚解码完的迟到块不能再次进入ring。
- 暂停瞬间已经解出的块不推总线、不推进out_frames；正常播放/静音照常消费推进位置，音频算法未改。锁顺序独立于g_mu/g_ctl_mu/g_seek_mu，不持push锁等待其他锁。
- 编译、diff复核通过；部署JYZ22473核心30754/助手30765。真机以临时3秒/16kHz/单声道/16bit WAV回归：`wav 16000Hz 1ch 总长3000ms`、真实解码播放、暂停后位置保持00:00:00、恢复播放后暂停位置00:00:01、Stop后STOPPED；结束统计已推2.6s、声卡欠载累计0、无push/解码错误。临时WAV已删除、配置哈希不变。该测试验证重采样/暂停恢复无回归，不宣称录听到尾音毫秒级差异。

### b11be85 — BLE退订/停服清残留广播及API停止释放订阅

- 复核确认API层原先已有多订阅fd集合、单连接断开只移除自己、最后一个离开才停扫描、广播逐订阅者单播；纠正此前笼统称“每连接订阅未做”的记录。
- 补上残留：`ApiServer::stop`清空`ble_sub_fds_`并在仍订阅时调ble_proxy取消，避免留下已关闭fd；`ble_proxy::clear_pending`在代理关闭、HA退订、stop_agent持环锁清零head/tail，防止重订阅先收到上一轮缓冲旧广播。
- 编译、diff通过；部署JYZ22473核心31774/助手31786/WebUI27523，16:31:09日志确认DLNA/ESPHome/MA正常。BLE仍默认关闭，未启用实验功能做真实HA多订阅/断连压力回归。

### 0f31216 — Sendspin工作线程早退监督重启

- `ss_player::start`改为启动supervised_run：g_run表示监督服务仍活着；run_connect/run_listen因身份文件不可读、非法URL等致命错误提前返回时，监督线程复位g_connected/g_playing、保留具体错误（无错误则填监督提示）、打警告并每100ms检查停止标志共2秒后重建，不再留下“running=true但线程已死”的僵尸状态。stop清g_run后监督线程退出，最多等约2秒；不修改协议/时钟/音频数学。
- 编译及diff复核通过；部署JYZ22473新核心成功握手MA、时钟基准/差分样本继续正常。部署重启首次再遇8090短暂占用DLNA降级；确认dlna_http原本已用SO_REUSEADDR，不是缺复用选项；单独重启后16:34:16核心1147/助手1157，DLNA实际监听0.0.0.0:8090、ESPHome正常、16:34:17 MA握手成功。未注入非法凭据强制worker早退来验证重启日志次数，监督路径目前编译/代码复核，正常路径已真机运行。

### 46074b2 — P9收尾：Sendspin停播/断连/停止清已排队尾音

- 复核发现g_playing清零后ring里已排期样本仍可继续播；现在stream/end、connect/listen两种会话断开后、监督线程早退及显式stop均`audio_bus::clear(Sendspin)`；无效stream/start原有清理保持。仅清Sendspin路，不影响Voice/Media/BT/AirPlay。
- 编译、diff复核通过。部署JYZ22473首次重启同样出现旧进程尚未完全释放时DLNA降级，再次单实例重启后16:36:07核心2224/助手2234，实际监听0.0.0.0:8090，ESPHome/MA正常且16:36:08建立时钟基准，配置哈希未变。未做真实MA播放中强断/stream end的真人听感尾音测量，不将编译冒充实听。

### 343c052 — AirPlay偶发卡顿/爆破：接收预缓冲与静音时间线修复

- **现场证据（旧核心2224）**：用户在AirPlay播放中报告偶尔卡顿/爆破；状态采样期间`buffer_ms`仅12/13/24/41ms，远低于声明的3秒ring容量，也小于ALSA缓冲的~139ms；收帧按小块（约8ms级）实时到达，旧逻辑收到即push。`received_frames`与`frames`差`silent_frames`约16.4万帧（~3.7s）说明纯数字静音被直接丢弃。旧核心stdout无write失败/DMA停滞/重开记录，但这些printf缓冲及缺少总线欠载暴露不能单独排除短时抽空。
- **根因机制**：① pipe后端实时供数，ring只有十几到几十毫秒，调度/网络抖动即抽空，audio_out补零后再突响形成断续/边界爆音；② 旧代码把含纯数字静音的整块丢弃，采样时间线被压缩，曲目静音段/恢复或暂停续播时硬切；低电平淡入还可能先被阈值滤掉后突然越过阈值。两机制均可独立产生偶发卡顿/爆破，修复针对接收端明确缺陷，不宣称仅凭现场采样已量化每一声的来源。
- **修复**：新流或欠载恢复先在reader本地攒160ms再送入ring；活跃播放期间所有帧（含数字静音）原样进入总线，仅连续1.2s空载静音后停止喂入。若活跃流ring低于~10ms水位，判定已断粮，下一次有信号时重新预缓冲，避免持续贴空ring连续爆音。多增加约160ms接收延迟，内存上限约目标+单次读块；未改shairport解码/插值、audio_bus混音公式、ALSA参数或其他媒体路径。
- **验证**：交叉编译、diff检查通过。16:51:03部署新核心10005/助手10016/WebUI27523，DLNA/ESPHome/MA正常。USB重启使手机自动断开（计数器冻结、buffer0、playing=false），不能冒充真人续播验收；用2秒、低电平、已知440Hz的S32LE/44100/2ch原始PCM直接写FIFO演练：`received`增加88200帧、输出`frames`同步增加88200（无丢帧）、`silent_frames`不增加，ring从0升至1651ms（整段突发灌入）随后653→0ms平稳排空，最后信号停止后playing=false，无错误。真实手机实时播放160ms预缓冲稳定性与听感仍需用户重连验证。

### AirPlay多设备不同步 — dingdong可补偿输出后端（核心+shairport bundle修复）

- **问题基线**：用户确认两台设备（叮咚`<lan-ip>`与myna`<lan-ip>`）昨晚已出现不同步，先于343c052；本轮不把根因归于预缓冲修复。保持myna设备只读，未改其代码/配置/进程。
- **根因复核**：myna采用自编译`output_backend="myna"`，自定义后端上报delay/stats并实现flush；本轮只读快照显示其`state.shm` magic `MYNA`、active=1、flush=3/3，上报下游延迟约194.4ms（另一快照207.3ms，均含FIFO等动态积压），S16/44.1再SINC到48k。叮咚原bundle只有上游普通`audio_pipe.c`：无delay/stats/flush，核心之后160ms预缓冲、audio_bus和ALSA延迟从不反馈；两设备虽都有nqptp但下游延迟模型不同，无法用PTP共同时刻抵消各自积压。343c052额外160ms只可能扩大偏差，不是起源。
- **修复实现**：
  - 新增[airplay_sync.h](../src/airplay_sync.h)：核心/shairport共享4096字节`DING`状态，seqlock发布CLOCK_MONOTONIC_RAW时刻和44.1k帧域真实下游延迟，另含S32字节读写计数与flush epoch/ack。
  - [alsa_io.cpp](../src/alsa_io.cpp)只从独占PCM的writer调用`snd_pcm_delay`；[audio_out.cpp](../src/audio_out.cpp)用seqlock发布延迟快照，读者按CLOCK_MONOTONIC_RAW外推。不跨线程碰PCM句柄，不改ALSA参数/混音公式。
  - [xz_airplay.cpp](../src/xz_airplay.cpp)在每次FIFO读取后发布`pending预缓冲 + AirPlay ring + 外推ALSA未播 + FIFO未读`；发现flush epoch变化则清预缓冲、ring并排空FIFO残留后ack。保留160ms预缓冲和活跃流静音时间线。
  - 新增[audio_dingdong.c](../deploy/airplay/shim/audio_dingdong.c)并编入新的aarch64 shairport-sync：S32_LE/44100/2ch，`audio_backend_buffer_desired_length=0.3`，实现delay/stats/frames_sent/flush，写FIFO失败/EPIPE安全重开；更新[shairport-sync.conf](../deploy/airplay/shairport-sync.conf)为`output_backend="dingdong"`及stanza。核心仍独占唯一ALSA，不恢复shairport直连ALSA。来源/重建见[shim说明](../deploy/airplay/shim/README.md)、[构建脚本](../tools/build_airplay_dingdong_backend.sh)。
- **构建/部署复核**：交叉编译新shairport成功并strip为5,455,624字节，sha256 `54ec868e5fffe3302447f72f8bd2847fc90398c1e569dee4460f3743f774d6cf`，动态依赖仅libasound/libm/libc/libpthread/libdl/librt；新bundle3,032,206字节，sha256 `1e784463c521adcfe56d54a023c52738c9cae34da7006d4bb1e59dd7078fa921`。原始bundle/manifest备份于未跟踪`artifacts/deploy-backup/`。17:05部署核心17776、蓝牙助手17812、shairport18083，运行时拉回二进制哈希与构建物一致；DLNA监听、ESPHome、Sendspin正常，配置哈希沿用基线。
- **合成链路演练**：向FIFO注入2秒低电平S32（不经过新后端，仅验核心发布/清理）：共享magic实际`0x44494e47`，末次快照2115.5ms=2秒ring/预缓冲+ALSA积压；稍后ALSA外推至0。写入flush_epoch=1后核心`ack_epoch=1`、ring从高位归零；清后首帧快照127.9ms为已混入ALSA、无法只删AirPlay路的尾段（与设计的边界一致）。演练使本机实例`in_bytes_read`含合成字节，不能用于判断真实FIFO净在途；重新初始化后计数器从0开始。
- **真实播放证据**：手机已连回新后端并实际播放。17:07–17:08只读采样：叮咚核心`playing=true`，AirPlay输出计数由约146万增至383万帧，真实ring水位约158–380ms（健康、未贴空）；shairport日志文件因原supervisor重定向到/dev/null不可读（不是同步证据），但共享内存显示`active=1`、`flush_epoch=ack_epoch=2`、后端写出字节持续增长，说明prepare/play/flush回调真实被调用。原始延迟快照随ring深度由约301–330ms变到约509–518ms，动态覆盖预缓冲/ring/ALSA；同期myna也`playing=true`、frames约5045万、active=1、上报延迟约194ms。两端现均把真实下游延迟纳入shairport反馈闭环。未做麦克风/录音级双机声学时延测量，不宣称具体残余毫秒数或真人听感已验收；需实际多房间播放复核。

### 投放名称规则 — 叮咚DLNA/MA/AirPlay分别标识协议（仅改叮咚）

- 规则：`<基础名>-DLNA`、`<基础名>-MA`（Sendspin，即MA列表显示的入口）、`<基础名>-AirPlay`。基础名仍按设备MAC后六位自动生成或沿用用户手工基础名；蓝牙不属三种投放协议，仍显示基础名，不带协议后缀。用户明确要求不改myna项目/设备，本次只修改、构建、部署叮咚`JYZ22473`。
- [xz_config.cpp](../src/xz_config.cpp)finalize：空`dlna_name`派生`-DLNA`、空`sendspin_name`派生`-MA`，手工协议名保持原样；`bt_name`继续取未加后缀的基础名。[xz_sendspin.cpp](../src/xz_sendspin.cpp)使用finalize后的名称；[shairport-sync.conf](../deploy/airplay/shairport-sync.conf)广播名改为`小智音箱-158CDE-AirPlay`。未修改任何用户conf、设备ID/PSK/配对凭据、音频/同步逻辑或myna侧文件。
- 构建与部署：核心及bundle重新构建成功，新bundle 3,032,320字节、sha256 `c82381a76931e36a944544939176447a1ee6e687915f5e8940480fc476d791fb`。17:24:38新核心28118、蓝牙助手28153、shairport28428、WebUI27523；真实用户配置哈希仍为基线`D303889C…C60653E205`。
- 实际生效值：核心启动日志与DLNA设备描述`rootDesc.xml`的UTF-8字节确认`小智音箱-158CDE-DLNA`；状态接口Sendspin已连接且名称为`小智音箱-158CDE-MA`；运行时拉回的shairport配置名称为`小智音箱-158CDE-AirPlay`。蓝牙日志仍为`小智音箱-158CDE`。DLNA实际监听8090、AirPlay统一接收和MA握手正常。MA/手机若缓存旧广播名，可能需要重新扫描或刷新播放器列表才显示新名字；未改MA数据库或界面。

### 离线/断网唤醒提醒修复（仅叮咚JYZ22473；myna项目/设备未动）

- **旧行为真机复现**：临时清空`/data/etc/wpa_supplicant.conf`并断`wlan0`（先备份，USB ADB保持）。旧核心状态下`net=False`但ESPHome仍残留`connected=true/subscribed=true`；喊“小智小智”播激活码，喊“天猫精灵”仅播310ms“叮”后等待HA response 10s超时，不播`offline.wav`。旧OTA在离线约100s十次失败后退出，由AirPlay看门狗重启。
- **实现**：
  - 新增[xz_net.h](../src/xz_net.h)/[xz_net.cpp](../src/xz_net.cpp)：只读内核`/proc/net/route`+接口UP/RUNNING+IPv4，判断本地链路在线，不做DNS/公网阻塞探测。
  - [api_server.cpp](../src/api_server.cpp)记录真实入站时间；[esphome_backend.cpp](../src/esphome_backend.cpp)`voice_ready`要求running/connected/subscribed/API audio且最近入站≤90s（在线实测HA ping使age在约37s内刷新）。`begin_voice`拒绝不新鲜会话；`tick`发现本地断网立即结束当前轮；`RoundResult`只对断网或等HA响应10s超时标记补播，TTS正常完成/取消不补播。状态接口增加`voice_ready/last_rx_age_ms/round_seq/round_fallback`仅诊断。
  - [main_xz.cpp](../src/main_xz.cpp)待机/激活路径：确认本地断网或HA不新鲜时，两种唤醒词都走既有本地回应+`offline.wav`（小智回应874ms；天猫精灵内置叮310ms；offline均1775ms），完全不发HA请求/不等10s。小智仅当网络在线且官方轮询近期返回待激活时才播码；单次轮询失败即暂停播码并每30s限频记录原因；网络/官方恢复后自动恢复。轮询结果按轮次seq补播一次，静音/取消不补播。
  - [xz_session.cpp](../src/xz_session.cpp)正常会话路径：本地断网时小智本地回应+offline；云端连接失败/会话中途掉线只补offline一次；天猫精灵提示音后再次检查网络与HA新鲜度，不满足即补offline；请求中断/超时由轮次结果只补一次并恢复duck。离线提醒后保留**2200ms**尾音/声学余量，避免设备自己播出的提醒声被麦克风再次识别形成循环；重复提醒入口有保护窗/队列检查。
  - OTA重试十次不再退出进程，改为继续10秒退避，避免离线时周期性服务空窗；`kFatal`仍退出。未修改音频同步/混音/配置。
- **真机验证（TTS经本地扬声器回放给麦克风；日志+时长+状态核对）**：
  - 离线新核心：17:47:23“天猫精灵”score0.854 -> `本地网络已断开 -> 本地提醒（回应310ms + offline.wav 1775ms）`；17:47:26“小智小智”score0.341 -> `本地网络已断开 -> 本地提醒（回应874ms + offline.wav 1775ms）`；17:47:30天猫再次命中仍走同一离线路径。没有激活码/HA请求/10s超时分支。
  - 运行中仅`ip link set wlan0 down`（保留旧IP但无UP/RUNNING）：17:53:41小智命中 -> 离线提醒874+1775ms；继续观察到17:53:59无自触发重复提醒，`airplay.ducking`由true恢复false，核心PID10931未重启。尾音保护2200ms由此实测定下（原800ms在自回放场景会重复触发）。
  - 在线恢复后用户实际唤醒：17:55:40小智在官方刚确认待激活的新鲜窗口内仍播报激活码1次；17:55:47天猫精灵进入HA，pipeline accepted、收到167040字节TTS并正常播完，`round_seq=1/round_fallback=false`、duck恢复false。合成TTS在线测试也验证先叮、HA开始上行/TTS完成，不走离线补播。
  - 17:55:44官方`activate`轮询真实失败`HTTP 0：读响应状态行失败`，所以随后小智播“服务未连接”是云端/官方服务不可达提醒，不是Wi‑Fi或HA断开；当时Wi‑Fi/HA/Sendspin均正常。后续官方轮询仍间歇失败，设备保持官方待激活，尚未验证真正绑定后的正常小智会话。
- **最终状态**：重启恢复原厂Wi‑Fi服务；Wi‑Fi配置SHA-256与测试前备份一致`CA24F1A8…458A908`，用户配置仍为基线`D303889C…C60653E205`。17:57最终核心1774、shairport1872、蓝牙助手1784、WebUI647（重启后原Web PID保持647）；wlan0有192.168.1.175/24及默认路由，HA connected/subscribed/voice_ready=true、Sendspin已连接`小智音箱-158CDE-MA`、duck=false。临时TTS PCM仅在本地`artifacts/deploy-backup/`未跟踪。
- **未验证边界**：局域网正常但仅公网断开、HA仅断WAN仍可达的物理场景未单独制造；已进入HA等待后在数百毫秒内主动断网的竞态由代码路径/编译复核，实际HA响应快，未做精确注入；HA无响应10s超时的补播路径编译/代码复核，实际离线命中在发请求前已被新鲜度/网络检查拦截；未完成新版本持续离线超过100s的长时间浸泡（旧版本退出已复现，新循环代码已复核）。不把日志/合成回放等同于真人听感；实际设备出声、时长与状态已核对，未做录音转写。

### Round14真机DLNA回归证据（不改源码）

- 测试源：主机Python Range服务器被Windows入站防火墙阻挡，设备日志明确打开失败（4秒超时）；改用设备本机WebUI临时托管低音量4秒/44100Hz/双声道/16bit真实WAV（705,644字节，无Range），未改Web代码或用户配置。主机服务器已停止，设备临时WAV已删除，Web目录恢复仅app.js/index.html/style.css，配置SHA-256仍为基线。
- SetAVTransportURI→Play：DLNA日志识别RIFF/WAVE、wav init完成、`wav 44100Hz 2ch 总长4000ms`、真实开播；暂停成功，GetPositionInfo RelTime=00:00:01。
- 暂停中Seek前进到2秒返回HTTP200，worker日志`seek 到 2000ms 成功`，位置回读00:00:02；恢复播放、暂停后Seek回0成功，位置回读00:00:00（无Range流通过缓冲/重连回退）。
- 从0恢复播放后活跃播放中Seek到3秒返回HTTP200，worker确认`seek 到 3000ms 成功`，位置回读00:00:03；随后Pause→Stop，GetTransportInfo=STOPPED、位置00:00:00。Stop后再次Play日志显示重新起流、WAV重新初始化、seek0成功，播放位置从00:00:00重新开始。
- 播放统计日志：队列空档累计0、声卡欠载累计0。该测试实际覆盖WAV真实播放、暂停/停止、活跃与暂停Seek、无Range回退、Stop后重播及硬件输出启动；没有录听量化尾音毫秒数，也没有真实MP3/FLAC/AAC/HE-AAC样本，因此这些格式和真人听感仍不宣称已测。

### Round18真机MP3/AAC解码与自然结束/重播回归（不改源码）

- 使用仓库已有真实`sample.mp3`（ID3v2、32000Hz 2ch、无Xing总长→未知长度）和`sample.m4a`（AAC-LC OTI=64、44100Hz 1ch、17.043s）临时放入设备Web目录，经DLNA真实播放后全部删除；Web目录恢复三文件，配置哈希未变，核心31774/助手31786单实例。
- MP3：日志`容器判定=mp3 / mp3 init完成 / 32000Hz 2ch 总长0ms（长度未知）`，真实播放并Pause/Resume/Stop成功，停止前统计已推2.6s、欠载0。重新SetURI后自然播到EOF显示`到末尾，播放结束 / 播放完毕回STOPPED`，GetTransportState=STOPPED、位置00:00:02；随后再次Play实际触发`重新起流（播放线程已退出，从00:00:00开始）`和`seek到0ms成功`，状态PLAYING、位置回00:00:00，验证未知总长MP3自然结束后重播从0开始。
- AAC：日志`aac init完成 / aac 44100Hz 1ch 367个样本 751616帧 OTI=64 / 总长17043ms`，真实PLAYING且控制器TrackDuration=00:00:17；活跃播放中Seek到1000ms同步返回HTTP200，worker `seek到1000ms成功`，位置回读00:00:01，随后Stop成功；结束统计已推2.0s、欠载0。该样本是AAC-LC单声道，不覆盖HE-AAC实际2048帧/SBR样本或坏帧/声道切换畸形样本；FLAC真实样本仍无。

- Sendspin：慢头/慢帧总deadline、`stream/start`格式严格校验、`xz_sendspin`增益应用互斥/stop清ring/启动重放、早退监督、统计atomic。
- DLNA：player控制串行/取消open/停止尾音/Seek确认/解码错误分类/未知总长MP3/动态声道与极低采样率/GENA上限。
- 声纹：Enroll/Delete/Clear事务式持久化、nf文件长度校验、GMM锁外计算、忙检查；AEC统计普通全局double/int数据竞争。
- Web/配置：换行与控制字符、NaN、URL格式、注释/引号/重复键/BOM、缺失配置、恢复默认提示音、范围统一、蓝牙代理真实状态；WebUI源码改动目前仅app.js已部署，未重编WebUI二进制。
- ALSA总deadline/协商检查、蓝牙模块stop竞态、BLE代理环/退订/重试、MCP整数/legacy、闹钟、部署uart hash/停时等待。

## 真机与回滚

- 设备仅JYZ6543（MT8167，official待激活，esphome/dlna/sendspin/bt_speaker=1）。
- 部署前旧核心/助手/app.js/配置快照保存在本地`artifacts/deploy-backup/`（未跟踪，不提交；含运行日志/配对码，勿外传）。
- 配置未修改：设备配置mtime仍为Dec26 23:11，部署前本地SHA256 `D303889CF2A8C4C7760E0C50A9B3D673E1C925D8F6D96AA3095131C60653E205`。
- 最终部署核心由提交4490131构建strip；当前真机运行29504、ESPHome独立运行、MA重连、蓝牙助手29515/btservice29521。
