# 叮咚AirPlay同步后端

`audio_dingdong.c`是shairport-sync 5.6.2的可选输出后端，适配自本机另一项目
`<sibling-project>\airplay\shim\audio_myna.c`（myna提交`0d24291`）的
delay/stats/flush共享内存设计，按叮咚链路做了以下调整：

- 输出固定S32_LE/44100/2ch，每帧8字节，与叮咚`xz_airplay`直接进44.1k总线一致；
- 不做重采样，因此延迟不含myna的SINC前瞻；
- 共享协议见`src/airplay_sync.h`，magic为`DING`，固定路径
  `/tmp/xz-airplay-unified/airplay_state.shm`；
- `config.audio_backend_buffer_desired_length = 0.3`，稳态实际延迟由核心持续测量。

核心在`src/xz_airplay.cpp`中报告FIFO未读字节、160ms本地预缓冲、audio_bus队列及
writer线程用`snd_pcm_delay`采样的ALSA未播帧。shairport用`delay()`动态补偿下游延迟，
用`stats()`校正输出速率；暂停/切歌时`flush()`递增epoch，核心清空预缓冲/AirPlay ring/
FIFO残留并回ack。ALSA中已经混入的少量旧样本不能只删AirPlay一路，不在flush中强清。

## 重建

在WSL中运行`tools/build_airplay_dingdong_backend.sh`，复用现有x1-airplay aarch64
工具链/依赖缓存，仅替换shairport工作副本；成功产物在
`~/dingdong-airplay-sync-build/shairport-sync.dingdong`（已strip）。
把它复制为`artifacts/raw/airplay-spike/shairport-sync`后运行
`python tools/make_airplay_bundle.py`重建bundle。不要把旧的标准pipe二进制与
`output_backend="dingdong"`配置混用。
