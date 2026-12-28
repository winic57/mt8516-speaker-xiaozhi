// xz_opus.h —— Opus 编解码封装（静态链接 / dlopen 双路径）
//
// 默认：静态链接 third_party/opus-1.4（Makefile 编译）。
// 定义 XZ_USE_SYSTEM_OPUS=1：dlopen 设备上的 libopus.so.0/.so.1/.so。
//
// 编码参数（小智上行）：VOIP / 16k / mono / 60ms / 24kbps / complexity 5 / VBR / FEC。
#pragma once

#include <cstddef>
#include <cstdint>

namespace xz_opus {

bool available();
const char *last_error();

class Encoder {
 public:
  ~Encoder();
  Encoder() = default;
  Encoder(const Encoder &) = delete;
  Encoder &operator=(const Encoder &) = delete;

  bool init(int sample_rate = 16000, int channels = 1, int bitrate = 24000,
            int complexity = 5);
  void destroy();
  bool ready() const { return enc_ != nullptr; }

  // 返回编码字节数；<0 失败
  int encode(const int16_t *pcm, int frame_samples, uint8_t *out, int out_cap);

 private:
  void *enc_ = nullptr;
};

class Decoder {
 public:
  ~Decoder();
  Decoder() = default;
  Decoder(const Decoder &) = delete;
  Decoder &operator=(const Decoder &) = delete;

  bool init(int sample_rate, int channels = 1);
  void destroy();
  bool ready() const { return dec_ != nullptr; }

  // 返回解码样本数（每声道）；<0 失败
  int decode(const uint8_t *data, int len, int16_t *pcm, int max_samples);
  // 丢包隐藏：生成 frame_samples 个样本
  int decode_plc(int16_t *pcm, int frame_samples);

 private:
  void *dec_ = nullptr;
};

}  // namespace xz_opus
