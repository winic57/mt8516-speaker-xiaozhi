# 功能优先缺陷修复方案（基线6659c97）

依据：`artifacts/review-2026-12-27-functional-priority-final.md`。可信局域网使用，不把认证/TLS/CSRF作为本批主线。

## 原则

1. 每项先读调用链和线程归属，再小步改；先确认根因，不用延时/重试掩盖。
2. 共享状态用明确的所有权/锁或局部队列；不在持锁路径做阻塞IO/长计算。
3. 每批修改后：`git diff --check`→审diff→构建核心/WebUI→针对性测试→真机回归→提交。
4. 不删除已有真机验证成功的特性。未知硬件路径先保留fallback。

## 批次A：低风险、根因明确的高影响修复

### A1 音量/静音串行化（F-02）
- `xz_volume.cpp`增加互斥保护“修改状态+apply全部副作用”；读接口继续原子读取给热路径/UI。
- 防锁顺序：持有音量锁时只调用audio_out/audio_bus/xz_sendspin，不反向调用xz_volume；核对无重入路径。
- 测试：新增host单测/并发切换（不依赖真机）确认最终设备增益/静音与最后状态一致；真机互斥操作回归。

### A2 AEC单一有效参考暖机计数（F-04）
- 删除第二套`g_blocks_since_start`；bypass和`warming_up()`直接读线性AEC在有效参考块递增/在reset归零的`warmup_`。
- 静音块保留线性运行/窗连续，但不消耗2秒暖机；发散reset/gap reset自动重新暖机。
- 测试：增加可观察测试或模拟有效参考计数，确认静音>2s不结束bypass，250个有效块后退出。

### A3 蓝牙助手可靠回收（F-03）
- helper用`waitpid(WNOHANG)`判定/回收直接子进程；超时强杀同样回收；避免`kill(pid,0)`把僵尸当活。
- 助手主循环发现退出后停止旧栈并重建；保留SIGTERM优雅清理。
- 测试：host模拟子进程退出→立即被回收并触发重建；真机kill btservice观察助手日志/自动恢复。

### A4 `audio_out`第五路完整记账（F-13）
- `Src`同一枚举来源，数组大小用`audio_bus::kSrcCount`；增加BtAudio计数/队列/busy分支，边界检查到kSrcCount。
- 保留Voice/Media行为；测试`busy(AirPlay/BtAudio)`尾音与清除。

## 批次B：媒体恢复与数据一致性

### B1 Sendspin断线/信号/时钟（F-07~09）
- 启动最外层忽略SIGPIPE；ss_ws全部send加MSG_NOSIGNAL、EINTR重试；recv仅EAGAIN/EWOULDBLOCK为空闲，RST等硬错误致命；检查client/time发送结果。
- 读头/帧使用总deadline+可中断；首期至少限制升级/单帧读总时并检查g_run，不重写协议。
- 时钟状态封装reset，在每条新`serve()`开始清零；连续丢块重锚时清offset重新测时/允许当前流恢复（优先不静默循环）。
- `sendspin_gain_db>0`按公式乘并饱和；只g==1直通；校验stream/start仅接受协商PCM tuple且active时处理。
- `xz_sendspin`目标应用改互斥（状态+目标+set_gain整体），stop/start重放；stop清ring。
- 测试：host WS EOF/RST/header timeout、时钟reset/丢块模拟；真机MA播放/重启。

### B2 声纹与AEC统计一致性（F-05、F-10）
- Enroll/Delete/Clear在副本构建并先落盘成功，后提交成员/模型；失败保持原模型并清错误；数据库读取校验文件剩余长度/nf/总预算。
- worker识别取不可变快照或锁外计算，feed不等待长GMM；先做最小安全重构并测并发。
- AEC统计普通double/int改互斥保护快照或atomic；先保证无数据竞争，可容忍跨字段非同一时刻但状态一致。
- 命令clear/delete统一busy检查。

### B3 DLNA（F-06、F-12）
- 先修chunked：解析头后把预读body送统一解块路径，hist只存payload；加多chunk分包测试。
- player open/stop/pause控制串行化（专用mutex，避免持锁等worker退出导致死锁）；stop取消初始open；Pause/Stop/Mute及时清Media ring/抑制输出。
- Seek失败可回滚/返回失败；解码read区分错误/EOF；未知总长MP3重播从0；拒绝极低采样率/动态声道变化。
- GENA过期清理/队列上限/慢回调不拖死；AirPlay stop/start重放duck。

## 批次C：配置/Web/辅助功能

- C1 Sendspin默认值统一为真实1；页面显示/保存不再反向关闭。配对码恢复为受控状态/API并接通HA setter（可信LAN前提）。
- C2 蓝牙代理冲突：保存时拒绝冲突返回明确错误，或规范化并上报有效状态；前端显示真实状态。
- C3 自定义ws_url格式校验；字符串拒绝CR/LF/控制字符并限制长度；浮点isfinite；数值严格解析；范围与核心一致；修复默认提示音清空、重复键/注释解析。Web添加测试或至少API静态/运行时验证。
- C4 声学校准/voiceprint/HA激活：ESPHome API/mDNS与BLE在official未激活可先独立启动；HA语音抽取本地采集→AEC/编码→tick管线不依赖云Session，待机主循环驱动。该条架构风险高，先完成纯API/BLE解耦并评估语音租约，再单独提交。
- C5 闹钟写错误/过去once、BLE代理环/退订/重试、MCP整数/legacy。
- C6 部署uart备份改hash、停止等待一致。

## 每批验收与回滚

- git每批独立提交，可逐批回退。
- 编译前核对diff与锁顺序；无未审改动混入。
- 核心先保留既有正常通话/媒体/蓝牙回归，再引入影响面较大的B2/B3。
- 真机只在明确目标序列执行；不碰另一台旧机。每次部署前记录设备身份/备份配置，部署后核对进程、版本、日志、API状态和对应功能。

## 不在本批主线

- TLS证书、Web token/CSRF、ESPHome Noise认证、SSRF/恶意OOM。它们保留在安全加固附录，不与功能可靠性修复混淆。
