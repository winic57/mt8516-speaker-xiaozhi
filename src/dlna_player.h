// dlna_player.h —— 媒体拉流/解码/播放（P3 才填真实现）
//
// 为什么先定接口：SOAP 层的 Play/Pause/Stop/Seek 必须调它，而 P2 阶段还不该
// 有解码器。所以这里先给一个"记账 + 改状态"的空实现，P3 只替换本文件的实现，
// 上层（soap/state/ssdp/http）一行不用改。
#pragma once

#include <cstdint>
#include <string>

namespace dlna_player {

// 起一个拉流线程处理 uri。protocol_info 来自 DIDL 的 res@protocolInfo，
// 是判断容器/编码的第一依据（Content-Type 与魔数是运行时的交叉校验）。
// 失败返回 false；失败原因写 dlna_state::set_error。
// start_ms >= 0：从这个位置开始（曲终后重放 / Stop 后再 Play / 拖进度后起播）；
// -1 = 从头。位置必须在起线程之前写好 —— worker 第一件事就是取它，
// 晚一步会先推一块 0 位置的音频再跳。
bool open(const std::string &uri, const std::string &protocol_info,
          int64_t start_ms = -1);

void play();
void pause();
void stop();

// 同步请求worker跳到媒体内某位置。返回true表示解码器已成功定位且输出时钟已重置；
// 失败/超时返回false且不更新状态。timeout只取消尚未被worker接手的请求；
// 已接手的底层解码/网络定位会等到明确结果，避免“调用方报失败但稍后音频又跳了”。
bool seek(int64_t ms, int timeout_ms = 8000);

// 是否有活动的播放会话（含暂停）
bool active();
// 与worker入总线互斥地清空Media软件队列：暂停/停止/投放端静音使用，避免清完后又落入迟到块。
void flush_output();

// 模块级启停（解码器初始化/释放）
void start();
void stop_all();

}  // namespace dlna_player
