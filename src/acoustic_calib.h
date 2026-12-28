// acoustic_calib.h —— 叮咚声学校准（移植自 x1va v0.9.0，read-only upstream）
//
// 流程：Web/HA请求 → 仅Idle/无播放/未静音时播2秒200Hz→4kHz扫频（Voice路）→
//       采集线程直接送原始8ch S16 → 分析各麦RMS/相对增益/相关/削顶、麦间整数时延、
//       ch7回采相对已知扫频的环路延时/相关 → 原子写 /data/xiaozhi/acoustic_calib.json。
// 边界：本模块只测量与展示，不自动修改BeamSum/AEC系数。分析在独立worker线程，
//       采集期间Session向厂商唤醒引擎喂静音，避免校准声音触发唤醒；不修改厂商库。
#ifndef XIAOZHI_ACOUSTIC_CALIB_H
#define XIAOZHI_ACOUSTIC_CALIB_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace acoustic_calib {

struct Config {
  bool enabled = false;
  std::string out_path = "/data/xiaozhi/acoustic_calib.json";
};

struct Snapshot {
  bool enabled = false;
  bool busy = false;
  bool has_result = false;
  std::string status;
  int frames = 0;
  int active_blocks = 0;
  double mic_rms[6] = {};
  double mic_rel_db[6] = {};
  int mic_lag[6] = {};
  long long clip[6] = {};
  double corr_min = 0.0;
  double corr_max = 0.0;
  int ref_delay_samples = -1;
  double ref_delay_ms = -1.0;
  double ref_corr = 0.0;
};

bool start(const Config &cfg);
void stop();
bool enabled();

// 采集线程每20ms原样调用：8ch交织S16，frames=320。仅在采集中时缓存。
void feed_raw(const int16_t *pcm8ch, size_t frames);

// Session校验完Idle/未静音/无播放后调用：原子切换到采集中并返回扫频PCM。
bool begin(std::vector<int16_t> *sweep_out);
// 任一控制面（Web report命令、HA button）请求一次校准；Session::run串行消费。
void request();
bool take_request();
bool busy();
bool collecting();
// Session判定不满足Idle/无播放/未静音等条件时写回可见状态。
void reject(const std::string &reason);
// 扫频入队失败或采集过程中外部播放/会话介入时取消本次校准。
void abort(const std::string &reason);
bool take_status(std::string *status);
std::string status_text();
Snapshot snapshot();
void tick();

// 主机单测/离线分析用的纯分析入口；成功返回true并填充Snapshot（不含status/enabled/busy）。
bool analyze_pcm_for_test(const int16_t *pcm8ch, size_t frames, Snapshot *out);

}  // namespace acoustic_calib

#endif  // XIAOZHI_ACOUSTIC_CALIB_H
