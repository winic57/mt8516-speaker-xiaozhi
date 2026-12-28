// dlna_decode.cpp —— MP3 / WAV / AAC(MP4) 解码（dr_mp3 / dr_wav / minimp4+faad2）。
// FLAC 仍未接（P3b 第二步）。
//
// ★ dr_mp3/dr_flac/dr_wav/minimp4 需要"单 TU 定义 IMPLEMENTATION"：
//   放在本文件顶部。加新格式时只改这里 + create()，调用方不用动。
//   代价：本文件编译约 8~10 秒（头文件很大），但增量构建不会重编它。
#define DR_MP3_IMPLEMENTATION
#include "dr_mp3.h"
#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"
#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"
// minimp4 是 vendored 第三方头（MSVC 风格），-Wall -Wextra 下自带一堆
// sign-compare / unused 告警。**不能让我们自己的"零警告"标准被它污染**，
// 所以只在包含它的这段压掉这些类别；出了这段立刻恢复。
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wunused-function"
#define MINIMP4_IMPLEMENTATION
#include "minimp4.h"
#pragma GCC diagnostic pop
#include "neaacdec.h"

#include <atomic>
#include <cstring>
#include <memory>
#include <vector>

#include "dlna_decode.h"
#include "dlna_stream.h"
#include "dlna_util.h"
#include "xz_log.h"

namespace dlna_decode {
namespace {

// init 期 IO 计数：解析头部时读了多少、seek 了几次。
// 出问题时这一行就能区分"根本没读到数据"、"读到了但 seek 失败"两种情况 ——
// 上一轮就是缺这个，只能靠猜（改完还是失败）。
std::atomic<uint64_t> g_reads{0};
std::atomic<uint64_t> g_bytes{0};
std::atomic<uint64_t> g_seeks{0};

void reset_io() {
  g_reads.store(0);
  g_bytes.store(0);
  g_seeks.store(0);
}

void log_io(const char *codec, bool ok) {
  const uint64_t bytes = g_bytes.load();
  xz_log::info("dlna/decode: %s init %s  read=%llu 次/%llu KB  seek=%llu 次", codec,
               ok ? "完成" : "失败",
               static_cast<unsigned long long>(g_reads.load()),
               static_cast<unsigned long long>(bytes / 1024),
               static_cast<unsigned long long>(g_seeks.load()));
}

// 把 origin 换算成绝对偏移。两种库的枚举各写一个重载（不靠"枚举数值恰好相同"
// 这种假设）；返回 -1 = 无法换算（END 但总长未知）。
//
// ★ 回调必须"先算目标、再交给 Stream::seek 决定"，**不能**在这里用
//   accept_ranges() 提前否决。这是 PC 真码实测出来的：闸门在 seek() 之前返回
//   false，Stream 里的回退缓冲就永远没机会命中，dr_wav 遇到 LIST chunk、
//   dr_mp3 遇到 ID3v2 全部 init 失败（真机日志"不是合法 WAV"就是这个）。
//   缓冲命中 / 前向丢弃 / Range 三种走法全在 Stream::seek 内部。
int64_t resolve_origin(int64_t cur, int64_t size, int offset,
                       drmp3_seek_origin origin) {
  if (origin == DRMP3_SEEK_CUR) return cur + offset;
  if (origin == DRMP3_SEEK_END) return (size < 0) ? -1 : size + offset;
  return offset;
}

int64_t resolve_origin(int64_t cur, int64_t size, int offset,
                       drwav_seek_origin origin) {
  if (origin == DRWAV_SEEK_CUR) return cur + offset;
  if (origin == DRWAV_SEEK_END) return (size < 0) ? -1 : size + offset;
  return offset;
}

int64_t resolve_origin(int64_t cur, int64_t size, int offset,
                       drflac_seek_origin origin) {
  if (origin == DRFLAC_SEEK_CUR) return cur + offset;
  if (origin == DRFLAC_SEEK_END) return (size < 0) ? -1 : size + offset;
  return offset;
}

// dr_flac 需要 onRead/onSeek/onTell 三个回调（存在性的 onTell：seek 时算偏移要用）。
size_t flac_on_read(void *user, void *out, size_t bytes) {
  auto *s = static_cast<dlna_stream::Stream *>(user);
  const int r = s->read(static_cast<uint8_t *>(out), bytes);
  if (r <= 0) return 0;
  g_reads.fetch_add(1);
  g_bytes.fetch_add(static_cast<uint64_t>(r));
  return static_cast<size_t>(r);
}

drflac_bool32 flac_on_seek(void *user, int offset, drflac_seek_origin origin) {
  auto *s = static_cast<dlna_stream::Stream *>(user);
  const int64_t target = resolve_origin(s->pos(), s->size(), offset, origin);
  if (target < 0) return DRFLAC_FALSE;
  g_seeks.fetch_add(1);
  return s->seek(target) ? DRFLAC_TRUE : DRFLAC_FALSE;
}

drflac_bool32 flac_on_tell(void *user, drflac_int64 *cursor) {
  auto *s = static_cast<dlna_stream::Stream *>(user);
  if (cursor == nullptr) return DRFLAC_FALSE;
  *cursor = s->pos();
  return DRFLAC_TRUE;
}

// dr_mp3 的 IO 回调：直接架在 Stream 上，不落盘
size_t mp3_on_read(void *user, void *out, size_t bytes) {
  auto *s = static_cast<dlna_stream::Stream *>(user);
  const int r = s->read(static_cast<uint8_t *>(out), bytes);
  if (r <= 0) return 0;
  g_reads.fetch_add(1);
  g_bytes.fetch_add(static_cast<uint64_t>(r));
  return static_cast<size_t>(r);
}

drmp3_bool32 mp3_on_seek(void *user, int offset, drmp3_seek_origin origin) {
  auto *s = static_cast<dlna_stream::Stream *>(user);
  const int64_t target = resolve_origin(s->pos(), s->size(), offset, origin);
  if (target < 0) return DRMP3_FALSE;
  g_seeks.fetch_add(1);
  return s->seek(target) ? DRMP3_TRUE : DRMP3_FALSE;
}

class Mp3Decoder : public Decoder {
 public:
  bool init(dlna_stream::Stream *s, std::string *err) {
    stream_ = s;
    reset_io();
    // 7 个参数：多了 onMeta（v0.7.5 新增，我们不需要元数据回调）
    const bool ok =
        drmp3_init(&mp3_, mp3_on_read, mp3_on_seek, nullptr, nullptr, s, nullptr) != 0;
    log_io("mp3", ok);
    if (!ok) {
      if (err) *err = "dr_mp3 初始化失败（文件损坏或不是 MP3）";
      return false;
    }
    // dr_mp3 给的采样率/声道来自第一个帧头；VBR 无 Xing 头时长度未知(0)
    rate_ = static_cast<int>(mp3_.sampleRate);
    channels_ = static_cast<int>(mp3_.channels);
    // 长度未知时 dr_mp3 用 DRMP3_UINT64_MAX 表示（VBR 无 Xing 头时常见）
    total_ = (mp3_.totalPCMFrameCount == DRMP3_UINT64_MAX)
                 ? -1
                 : static_cast<int64_t>(mp3_.totalPCMFrameCount);
    return true;
  }

  int rate() const override { return rate_; }
  int channels() const override { return channels_; }
  int64_t total_frames() override { return total_; }

  int read(int16_t *out, size_t frames) override {
    if (!out || frames == 0) return 0;
    const drmp3_uint64 got = drmp3_read_pcm_frames_s16(&mp3_, frames, out);
    if (got == 0 && stream_ && stream_->end_reason() == dlna_stream::Stream::End::kError) return -1;
    if (got == 0) return 0;
    return static_cast<int>(got);
  }

  bool seek(int64_t frame) override {
    if (frame < 0) frame = 0;
    // 不在这里判 accept_ranges：Stream::seek 会依次尝试 缓冲命中 / 前向丢弃 / Range
    return drmp3_seek_to_pcm_frame(&mp3_, static_cast<drmp3_uint64>(frame)) ==
           DRMP3_TRUE;
  }

  const char *name() const override { return "mp3"; }
  const char *last_error() const override {
    return stream_ && stream_->end_reason() == dlna_stream::Stream::End::kError ? "网络读取错误" : "";
  }

 private:
  drmp3 mp3_{};
  int rate_ = 0;
  int channels_ = 0;
  int64_t total_ = -1;
  dlna_stream::Stream *stream_ = nullptr;
};

class FlacDecoder : public Decoder {
 public:
  ~FlacDecoder() override {
    if (flac_ != nullptr) drflac_close(flac_);
  }

  bool init(dlna_stream::Stream *s, std::string *err) {
    stream_ = s;
    reset_io();
    // onTell 必须给：dr_flac 的 seek 与"总长未知时探测"都要它。
    flac_ = drflac_open(flac_on_read, flac_on_seek, flac_on_tell, s, nullptr);
    log_io("flac", flac_ != nullptr);
    if (flac_ == nullptr) {
      if (err) *err = "dr_flac 初始化失败（不是合法 FLAC 或数据损坏）";
      return false;
    }
    // 流式解码，和 MP3 一样不用整首入内存（FLAC 自带帧同步，可顺序解）
    rate_ = static_cast<int>(flac_->sampleRate);
    channels_ = static_cast<int>(flac_->channels);
    total_ = static_cast<int64_t>(flac_->totalPCMFrameCount);
    if (rate_ <= 0 || channels_ <= 0) {
      if (err) *err = "FLAC 头里的采样率/声道数非法";
      return false;
    }
    // 多声道（>2）由播放层的声道归一取前两路（ToBus 已有该行为），不在这里拒绝
    return true;
  }

  int rate() const override { return rate_; }
  int channels() const override { return channels_; }
  int64_t total_frames() override { return total_; }

  int read(int16_t *out, size_t frames) override {
    if (out == nullptr || frames == 0) return 0;
    const drflac_uint64 got =
        drflac_read_pcm_frames_s16(flac_, frames, out);
    if (got == 0 && stream_ && stream_->end_reason() == dlna_stream::Stream::End::kError) return -1;
    return static_cast<int>(got);
  }

  bool seek(int64_t frame) override {
    if (frame < 0) frame = 0;
    // 不在这里判 accept_ranges：交给 Stream::seek（缓冲/丢弃/Range 三条路）
    return drflac_seek_to_pcm_frame(flac_, static_cast<drflac_uint64>(frame)) ==
           DRFLAC_TRUE;
  }

  const char *name() const override { return "flac"; }
  const char *last_error() const override {
    return stream_ && stream_->end_reason() == dlna_stream::Stream::End::kError ? "网络读取错误" : "";
  }

 private:
  drflac *flac_ = nullptr;
  int rate_ = 0;
  int channels_ = 0;
  int64_t total_ = -1;
  dlna_stream::Stream *stream_ = nullptr;
};

class WavDecoder : public Decoder {
 public:
  bool init(dlna_stream::Stream *s, std::string *err) {
    stream_ = s;
    reset_io();
    // onTell 传 nullptr 是安全的：dr_wav 只在 onTell 非空时才去探文件尾，
    // 数据块长度从 data chunk 头里拿，顺序读不需要 tell。
    const bool ok = drwav_init(&wav_, wav_on_read, wav_on_seek, nullptr, s, nullptr) != 0;
    log_io("wav", ok);
    if (!ok) {
      if (err) *err = "dr_wav 初始化失败（不是合法 WAV）";
      return false;
    }
    rate_ = static_cast<int>(wav_.sampleRate);
    channels_ = static_cast<int>(wav_.channels);
    total_ = static_cast<int64_t>(wav_.totalPCMFrameCount);
    return true;
  }

  int rate() const override { return rate_; }
  int channels() const override { return channels_; }
  int64_t total_frames() override { return total_; }

  int read(int16_t *out, size_t frames) override {
    if (!out || frames == 0) return 0;
    const drwav_uint64 got = drwav_read_pcm_frames_s16(&wav_, frames, out);
    if (got == 0 && stream_ && stream_->end_reason() == dlna_stream::Stream::End::kError) return -1;
    return static_cast<int>(got);
  }

  bool seek(int64_t frame) override {
    if (frame < 0) frame = 0;
    // 同上：交给 Stream::seek，不在这里用 accept_ranges 提前否决
    return drwav_seek_to_pcm_frame(&wav_, static_cast<drwav_uint64>(frame)) ==
           DRWAV_TRUE;
  }

  const char *name() const override { return "wav"; }
  const char *last_error() const override {
    return stream_ && stream_->end_reason() == dlna_stream::Stream::End::kError ? "网络读取错误" : "";
  }

 private:
  static size_t wav_on_read(void *user, void *out, size_t bytes) {
    auto *s = static_cast<dlna_stream::Stream *>(user);
    const int r = s->read(static_cast<uint8_t *>(out), bytes);
    if (r <= 0) return 0;
    g_reads.fetch_add(1);
    g_bytes.fetch_add(static_cast<uint64_t>(r));
    return static_cast<size_t>(r);
  }
  static drwav_bool32 wav_on_seek(void *user, int offset, drwav_seek_origin origin) {
    auto *s = static_cast<dlna_stream::Stream *>(user);
    const int64_t target = resolve_origin(s->pos(), s->size(), offset, origin);
    if (target < 0) return DRWAV_FALSE;
    g_seeks.fetch_add(1);
    return s->seek(target) ? DRWAV_TRUE : DRWAV_FALSE;
  }

  drwav wav_{};
  int rate_ = 0;
  int channels_ = 0;
  int64_t total_ = -1;
  dlna_stream::Stream *stream_ = nullptr;
};

// ---------------- AAC（MP4 封装 + faad2）----------------
//
// 为什么必须先整首读进内存：minimp4 的解封装是**随机访问**的（moov 可能在文件尾，
// stco/stsz 要按偏移取样本），而我们的 Stream 只有 256KB 回退缓冲、很多 CDN 又
// 不支持 Range。所以这里把整首拉到内存（上限 16MB），再交给 MP4D_open。
// 代价是起播要等整首下完（500KB 约 0.3s；8MB 约 5s）；换来的是不依赖服务器 Range、
// 代码量小、排障直观。超上限明确报错，不猜、不半截解。
// 上限 32MB：覆盖 10 分钟 320k AAC（≈24MB）；设备 MemFree ≈136MB、本进程
// RSS ≈30MB，峰值 ≈60MB 仍安全。超过就明确报错，绝不半截解（半截解会出噪音）。
constexpr size_t kAacMaxBytes = 32u << 20;

// ★ vendored minimp4 的读取回调语义是 **0 = 成功，非 0 = EOF/失败**
//   （见 minimp4.h 的 minimp4_fgets：`if (read_callback(...)) return -1;`），
//   **不是**"返回读到的字节数"。按字节数返回会让解析器第一次读就判 EOF：
//   现象是 MP4D_open 返 0（=失败）、track_count=0，日志"MP4 里没有音频轨"，
//   真机表现为投上就停。2026-12-14 用真实文件在 PC 上复现（读 4 字节即退出）。
int mp4_mem_read(int64_t offset, void *buffer, size_t size, void *token) {
  const auto *m = static_cast<const std::vector<uint8_t> *>(token);
  if (offset < 0 || static_cast<size_t>(offset) >= m->size()) return 1;
  size_t n = m->size() - static_cast<size_t>(offset);
  if (n > size) n = size;
  std::memcpy(buffer, m->data() + static_cast<size_t>(offset), n);
  return (n == size) ? 0 : 1;
}

class AacDecoder : public Decoder {
 public:
  ~AacDecoder() override {
    if (dec_ != nullptr) NeAACDecClose(dec_);
    if (mp4_open_) MP4D_close(&mp4_);
  }

  bool init(dlna_stream::Stream *s, std::string *err) {
    reset_io();
    if (!slurp(s, err)) return false;

    // ★ MP4D_open 成功返回 **1**、失败返回 **0**（minimp4.h 的 RETURN_ERROR + `return 1`）。
    //   这里曾经写成 `!= 0` 判失败，正好把成功当失败。
    if (MP4D_open(&mp4_, mp4_mem_read, &buf_,
                  static_cast<int64_t>(buf_.size())) == 0) {
      if (err) *err = "minimp4 解析失败（不是合法 MP4 或结构不支持）";
      return false;
    }
    mp4_open_ = true;

    // 找音轨：MP4 里可能还有视频/提示轨，取第一条 'soun'
    for (unsigned i = 0; i < mp4_.track_count; ++i) {
      if (mp4_.track[i].handler_type == MP4D_HANDLER_TYPE_SOUN) {
        track_ = static_cast<int>(i);
        break;
      }
    }
    if (track_ < 0) {
      if (err) *err = "MP4 里没有音频轨（只有视频？）";
      return false;
    }
    const MP4D_track_t &tr = mp4_.track[track_];
    if (tr.dsi_bytes == 0 || tr.dsi == nullptr) {
      if (err) *err = "MP4 音轨缺 esds/ASD（无法初始化 AAC）";
      return false;
    }
    codec_ = tr.object_type_indication;

    if (!open_decoder()) {
      if (err) *err = "faad2 初始化失败（AAC 配置不被支持？OTI=" +
                      std::to_string(static_cast<unsigned>(codec_)) + "）";
      return false;
    }

    // 总帧数按"轨道时长 × 采样率 / timescale"算，比 sample_count*1024 稳
    // （HE-AAC 的 SBR 会让每样本帧数翻倍）。
    const uint64_t dur = (static_cast<uint64_t>(tr.duration_hi) << 32) | tr.duration_lo;
    if (tr.timescale > 0 && rate_ > 0 && dur > 0) {
      total_ = static_cast<int64_t>(dur * static_cast<uint64_t>(rate_) /
                                    static_cast<uint64_t>(tr.timescale));
      duration_known_ = true;
    }
    if (total_ <= 0 && tr.sample_count > 0) {
      // 兜底：timescale 缺失时按 AAC-LC 一帧 1024 样本估。
      // 没有总长会让上层无法把"曲终位置停在末尾"（RelTime==TrackDuration），
      // 控制器就看不到播完 —— 所以宁可估，也不要 -1。
      total_ = static_cast<int64_t>(tr.sample_count) * 1024;
    }
    log_io("aac", true);
    xz_log::info("dlna/decode: aac  %dHz %dch  %u 个样本  %lld 帧  OTI=%u",
                 rate_, ch_, tr.sample_count, static_cast<long long>(total_),
                 static_cast<unsigned>(codec_));
    return true;
  }

  int rate() const override { return rate_; }
  int channels() const override { return ch_; }
  int64_t total_frames() override { return total_; }

  int read(int16_t *out, size_t frames) override {
    if (out == nullptr || frames == 0) return 0;
    if (fatal_error_) return -1;
    size_t done = 0;
    while (done < frames) {
      if (pcm_pos_ < pcm_frames_) {
        const size_t avail = pcm_frames_ - pcm_pos_;
        size_t take = frames - done;
        if (take > avail) take = avail;
        std::memcpy(out + done * static_cast<size_t>(ch_),
                    pcm_.data() + pcm_pos_ * static_cast<size_t>(ch_),
                    take * static_cast<size_t>(ch_) * sizeof(int16_t));
        pcm_pos_ += take;
        done += take;
        continue;
      }
      if (!decode_next()) break;      // EOF 或错误：返回已给的帧
    }
    if (done == 0 && fatal_error_) return -1;
    return static_cast<int>(done);
  }

  const char *last_error() const override { return error_.c_str(); }

  bool seek(int64_t frame) override {
    if (frame < 0) frame = 0;
    if (total_ > 0 && frame > total_) frame = total_;
    const unsigned t = static_cast<unsigned>(track_);
    const unsigned samples = mp4_.track[t].sample_count;
    if (samples == 0 || total_ <= 0) return false;
    // 按容器总输出样本/样本数求实际每MP4样本输出帧数（HE-AAC约2048，LC约1024）。
    // 预留2个样本回退量，再按实际解码出的PCM帧丢弃到目标；不能再拿固定1024估算。
    // 只有容器时长可靠时才外推起点；仅有sample_count的兜底总长可能把HE-AAC高估低一半，
    // 此时从0精确解码丢弃到目标，宁可慢也不跳到错误位置。
    const double frames_per_sample = static_cast<double>(total_) / static_cast<double>(samples);
    if (duration_known_ && !(frames_per_sample >= 512.0 && frames_per_sample <= 4096.0)) return false;
    int64_t start = duration_known_
        ? static_cast<int64_t>(static_cast<double>(frame) / frames_per_sample) - 2 : 0;
    if (start < 0) start = 0;
    if (start >= static_cast<int64_t>(samples)) start = static_cast<int64_t>(samples) - 1;
    const int64_t target_rel = duration_known_
        ? frame - static_cast<int64_t>(static_cast<double>(start) * frames_per_sample + 0.5)
        : frame;
    if (target_rel < 0) return false;
    if (!reset_decoder(static_cast<unsigned>(start))) return false;
    int64_t produced = 0;
    while (produced < target_rel) {
      if (!decode_next()) return false;  // 到EOF/错误仍未到目标，不能假成功
      if (pcm_frames_ == 0) continue;
      const int64_t have = static_cast<int64_t>(pcm_frames_);
      if (produced + have <= target_rel) {
        produced += have;
        pcm_pos_ = pcm_frames_;
      } else {
        pcm_pos_ = static_cast<size_t>(target_rel - produced);
        produced = target_rel;
      }
    }
    return !fatal_error_;
  }

  const char *name() const override { return "aac"; }

 private:
  bool slurp(dlna_stream::Stream *s, std::string *err) {
    buf_.clear();
    const int64_t size = s->size();
    if (size > static_cast<int64_t>(kAacMaxBytes)) {
      if (err) {
        *err = "AAC 文件 " + std::to_string(size / 1024) + "KB 超过内存上限 " +
               std::to_string(kAacMaxBytes / 1024) + "KB";
      }
      return false;
    }
    if (size > 0) buf_.reserve(static_cast<size_t>(size));
    uint8_t tmp[64 * 1024];
    for (;;) {
      const int r = s->read(tmp, sizeof(tmp));
      if (r < 0) {
        if (err) *err = "读 AAC 流失败（连接中断）";
        return false;
      }
      if (r == 0) break;
      g_reads.fetch_add(1);
      g_bytes.fetch_add(static_cast<uint64_t>(r));
      if (buf_.size() + static_cast<size_t>(r) > kAacMaxBytes) {
        if (err) {
          *err = "AAC 超过内存上限 " + std::to_string(kAacMaxBytes / 1024) + "KB";
        }
        return false;
      }
      buf_.insert(buf_.end(), tmp, tmp + r);
    }
    if (buf_.size() < 1024) {
      if (err) *err = "AAC 数据太短（" + std::to_string(buf_.size()) + " 字节）";
      return false;
    }
    return true;
  }

  bool open_decoder() {
    dec_ = NeAACDecOpen();
    if (dec_ == nullptr) return false;
    NeAACDecConfigurationPtr conf = NeAACDecGetCurrentConfiguration(dec_);
    if (conf != nullptr) {
      const MP4D_track_t &tr = mp4_.track[track_];
      // 轨道里 samplerate 可能是 0（部分封装不写）；写 0 会让 faad 初始化失败，
      // 所以只有非零时才覆盖，否则保留 faad 默认值（ASC 里一般也有采样率）。
      if (tr.SampleDescription.audio.samplerate_hz > 0) {
        conf->defSampleRate = tr.SampleDescription.audio.samplerate_hz;
      }
      conf->outputFormat = FAAD_FMT_16BIT;   // 与其它解码器一致：int16 交织
      conf->downMatrix = 0;                  // 多声道不混，交给总线
      NeAACDecSetConfiguration(dec_, conf);
    }
    unsigned long sr = 0;
    unsigned char ch = 0;
    const MP4D_track_t &tr = mp4_.track[track_];
    if (NeAACDecInit2(dec_, tr.dsi, tr.dsi_bytes, &sr, &ch) < 0) {
      NeAACDecClose(dec_);
      dec_ = nullptr;
      return false;
    }
    rate_ = static_cast<int>(sr);
    ch_ = static_cast<int>(ch);
    if (rate_ <= 0 || ch_ <= 0 || ch_ > 8) return false;
    return true;
  }

  bool reset_decoder(unsigned start_sample) {
    if (dec_ != nullptr) NeAACDecClose(dec_);
    dec_ = nullptr;
    if (!open_decoder()) return false;
    next_sample_ = start_sample;
    pcm_.clear();
    pcm_frames_ = 0;
    pcm_pos_ = 0;
    fatal_error_ = false;
    error_.clear();
    return true;
  }

  // 解一个 MP4 样本（一帧 AAC）到 pcm_；EOF 返回 false
  bool decode_next() {
    if (fatal_error_) return false;
    const unsigned t = static_cast<unsigned>(track_);
    if (next_sample_ >= mp4_.track[t].sample_count) return false;

    unsigned frame_bytes = 0, dts = 0, pts = 0, duration = 0;
    int is_sync = 0;
    const MP4D_file_offset_t off = MP4D_frame_offset(
        &mp4_, t, next_sample_, &frame_bytes, &dts, &pts, &duration, &is_sync);
    ++next_sample_;
    if (frame_bytes == 0) return true;     // 空样本：跳过（继续下一个）
    const size_t o = static_cast<size_t>(off);
    // 边界用减法判（off 是无符号类型，`off < 0` 恒假；直接相加还可能溢出）
    if (o > buf_.size() || frame_bytes > buf_.size() - o) {
      fatal_error_ = true;
      error_ = "AAC样本偏移超出数据范围（文件截断或索引损坏）";
      return false;
    }

    NeAACDecFrameInfo fi;
    std::memset(&fi, 0, sizeof(fi));
    void *pcm = NeAACDecDecode(dec_, &fi, buf_.data() + o, frame_bytes);
    if (fi.error != 0 || pcm == nullptr) {
      // 坏帧不要整首失败（实测 CDN 偶尔给半帧）：记一条，继续下一个样本
      if (fi.error != 0) {
        static std::atomic<uint32_t> bad{0};
        if (bad.fetch_add(1) < 3) {
          xz_log::warn("dlna/decode: aac 坏帧 #%u（%s），跳过", next_sample_,
                       NeAACDecGetErrorMessage(fi.error));
        }
      }
      return true;
    }
    if (fi.channels != ch_ && fi.channels > 0) {
      // 总线按开流时的声道数分配/步进；中途变化不能改ch_继续拷，明确报格式错误。
      fatal_error_ = true;
      error_ = "AAC声道数中途变化 " + std::to_string(ch_) + "→" +
               std::to_string(static_cast<int>(fi.channels));
      xz_log::error("dlna/decode: %s，停止", error_.c_str());
      return false;
    }
    const size_t frames = fi.samples / (fi.channels ? fi.channels : 1);
    pcm_frames_ = frames;
    pcm_pos_ = 0;
    pcm_.assign(static_cast<const int16_t *>(pcm),
                static_cast<const int16_t *>(pcm) +
                    frames * static_cast<size_t>(fi.channels));
    return true;
  }

  std::vector<uint8_t> buf_;
  MP4D_demux_t mp4_{};
  bool mp4_open_ = false;
  int track_ = -1;
  unsigned codec_ = 0;
  NeAACDecHandle dec_ = nullptr;
  unsigned next_sample_ = 0;
  unsigned samples_per_frame_ = 1024;
  std::vector<int16_t> pcm_;
  size_t pcm_frames_ = 0;
  size_t pcm_pos_ = 0;
  int rate_ = 0;
  int ch_ = 0;
  int64_t total_ = -1;
  bool fatal_error_ = false;
  bool duration_known_ = false;
  std::string error_;
};

}  // namespace

const char *codec_name(Codec c) {
  switch (c) {
    case Codec::kMp3: return "mp3";
    case Codec::kFlac: return "flac";
    case Codec::kWav: return "wav";
    case Codec::kAac: return "aac";
    default: return "?";
  }
}

Codec sniff(const std::string &content_type, const uint8_t *head, size_t n,
            std::string *why) {
  const std::string ct = dlna_util::to_lower(content_type);

  // ① 魔数优先于 Content-Type：Content-Type 会撒谎（实测有 CDN 把 flac 标成 octet-stream）
  if (head && n >= 4) {
    if (head[0] == 'I' && head[1] == 'D' && head[2] == '3') {
      if (why) *why = "magic ID3";
      return Codec::kMp3;
    }
    if (head[0] == 0xFF && (head[1] & 0xE0) == 0xE0) {
      if (why) *why = "magic MPEG sync";
      return Codec::kMp3;
    }
    if (std::memcmp(head, "fLaC", 4) == 0) {
      if (why) *why = "magic fLaC";
      return Codec::kFlac;
    }
    if (n >= 12 && std::memcmp(head, "RIFF", 4) == 0 &&
        std::memcmp(head + 8, "WAVE", 4) == 0) {
      if (why) *why = "magic RIFF/WAVE";
      return Codec::kWav;
    }
    if (n >= 12 && std::memcmp(head + 4, "ftyp", 4) == 0) {
      if (why) *why = "magic ftyp (MP4)";
      return Codec::kAac;
    }
  }

  // ② 再看 Content-Type
  if (ct.find("mpeg") != std::string::npos || ct.find("mp3") != std::string::npos) {
    if (why) *why = "ctype " + ct;
    return Codec::kMp3;
  }
  if (ct.find("flac") != std::string::npos) {
    if (why) *why = "ctype " + ct;
    return Codec::kFlac;
  }
  if (ct.find("wav") != std::string::npos) {
    if (why) *why = "ctype " + ct;
    return Codec::kWav;
  }
  if (ct.find("mp4") != std::string::npos || ct.find("aac") != std::string::npos) {
    if (why) *why = "ctype " + ct;
    return Codec::kAac;
  }
  if (why) *why = "无法判定（ctype=" + ct + "）";
  return Codec::kUnknown;
}

Decoder *create(Codec c, dlna_stream::Stream *s, std::string *err) {
  if (c == Codec::kMp3) {
    auto *d = new Mp3Decoder();
    if (!d->init(s, err)) {
      delete d;
      return nullptr;
    }
    return d;
  }
  if (c == Codec::kWav) {
    auto *d = new WavDecoder();
    if (!d->init(s, err)) {
      delete d;
      return nullptr;
    }
    return d;
  }
  if (c == Codec::kFlac) {
    auto *d = new FlacDecoder();
    if (!d->init(s, err)) {
      delete d;
      return nullptr;
    }
    return d;
  }
  if (c == Codec::kAac) {
    auto *d = new AacDecoder();
    if (!d->init(s, err)) {
      delete d;
      return nullptr;
    }
    return d;
  }
  // 四种格式（mp3/wav/flac/aac）都已接。走到这里只可能是 kUnknown：
  // 必须明确失败，不能"猜一个解码器试试" —— 用错的解码器会输出噪音，
  // 比不出声难排查得多。
  if (err) *err = std::string("暂不支持 ") + codec_name(c);
  return nullptr;
}

void destroy(Decoder *d) { delete d; }

}  // namespace dlna_decode
