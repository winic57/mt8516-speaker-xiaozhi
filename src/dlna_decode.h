// dlna_decode.h —— 容器嗅探 + 解码器接口（统一输出 int16 交织）
//
// 嗅探的依据是实测：**不能只看 URL 后缀**。同一首歌在不同 CDN 上可能是
// xxx.mp3 / xxx.flac / 甚至无后缀，靠后缀判断会把 flac 当 mp3 解，表现为
// "有声音但全是噪音"或直接静音。所以顺序是：Content-Type → 首 4KB 魔数。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace dlna_stream {
class Stream;
}

namespace dlna_decode {

enum class Codec { kUnknown, kMp3, kFlac, kWav, kAac };

// why 回填"为什么判成这个"，日志与排障都要
Codec sniff(const std::string &content_type, const uint8_t *head, size_t n,
            std::string *why);

const char *codec_name(Codec c);

// 解码器统一接口。实现把 Stream 当 pUserData 交给 dr_mp3/dr_wav，
// 自己不持有、也不负责关闭它。
class Decoder {
 public:
  virtual ~Decoder() {}
  virtual int rate() const = 0;
  virtual int channels() const = 0;
  // 总帧数；未知返回 -1
  virtual int64_t total_frames() = 0;
  // 读最多 frames 帧到 out（int16 交织）。返回实际帧数，0 = EOF，-1 = 错误
  virtual int read(int16_t *out, size_t frames) = 0;
  // 跳到第 frame 帧；不支持返回 false（调用方别假装成功）
  virtual bool seek(int64_t frame) = 0;
  virtual const char *name() const = 0;
  virtual const char *last_error() const { return ""; }
};

// 按 codec 创建。失败返回 nullptr 并填 err。
Decoder *create(Codec c, dlna_stream::Stream *s, std::string *err);
void destroy(Decoder *d);

}  // namespace dlna_decode
