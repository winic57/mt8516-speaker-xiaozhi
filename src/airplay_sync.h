// AirPlay同步：叮咚shairport-sync自定义dingdong后端与核心共享的延迟/清空状态。
// 两进程只共享这一个固定4096字节文件，所有A/V同步数据均为数值，不含凭据。
#ifndef DINGDONG_AIRPLAY_SYNC_H
#define DINGDONG_AIRPLAY_SYNC_H
#include <stdint.h>

#define DINGDONG_AP_SHM_SIZE 4096
#define DINGDONG_AP_SHM_MAGIC 0x44494e47u /* 'DING' */

typedef struct {
  volatile uint32_t magic;
  // seqlock: {stamp_raw_ns, delay_frames} 由核心写、shairport后端读。
  volatile uint32_t seq;
  volatile uint64_t stamp_raw_ns;   // CLOCK_MONOTONIC_RAW at snapshot
  volatile uint64_t delay_frames;   // 44.1k域：FIFO+预缓冲+audio_bus+ALSA
  volatile uint64_t in_bytes_written; // S32_LE/2ch => 8 bytes/frame
  volatile uint64_t in_bytes_read;
  volatile uint32_t flush_epoch;    // 后端递增，核心清下游后回ack
  volatile uint32_t ack_epoch;
  volatile uint32_t active;
  volatile uint32_t reserved;
} dingdong_airplay_shm_t;

#endif
