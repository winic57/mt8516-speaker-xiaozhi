// dlna_stream.h —— 媒体 URL 的流式 HTTP 读取（给解码器当 IO 回调）
//
// 为什么不复用 xz_http：那是"一次收完再返回"的客户端（max_body 64KB），
// 而音乐要边下边解，几十分钟的音频不可能先收完。
// 也不落盘：/data 只有几十 MB，一首无损就几十 MB，而且落盘要多一次读写。
//
// 能力与边界：
//   · 只支持 http:// —— 实测 QQ音乐、网易云给的直链都是 http。
//     遇到 https 会明确报错（716 Resource not found）而不是静默失败。
//   · 支持 chunked 响应（CDN 常见）。
//   · **带回退缓冲**：读过的字节留在 hist_（上限 256KB），解码器解析头部时的
//     seek 直接命中缓冲，不依赖服务器支持 Range。这是实测必需品 ——
//     Python http.server 不支持 Range，一开始只靠 Range 导致 drwav_init 直接失败。
//   · seek 的三条路，按代价从低到高：命中缓冲 → 无 Range 时"读掉/重连" → Range 重启连接。
//     大 ID3v2（带封面，几百 KB）超出缓冲时必须能读掉跳过，否则解码器 init 就废。
//   · 后向 seek 超出缓冲且服务器无 Range：只能重连从头再丢弃，代价是一次重下。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dlna_stream {

class Stream {
 public:
  Stream() = default;
  ~Stream();

  Stream(const Stream &) = delete;
  Stream &operator=(const Stream &) = delete;

  // 打开并读到响应头。ctype 带回 Content-Type（供嗅探容器）。
  bool open(const std::string &url, std::string *ctype, std::string *err);

  // 读最多 n 字节，并尽量读满（只有 EOF / 出错才会少返回）。
  // 返回 >0 实际字节，0 = EOF，-1 = 出错（连接断/超时）。
  // 必须读满的理由：短读会让 dr_wav 把"字节数/帧宽"当成帧数（实测 512 帧只回来
  // 201 帧），dr_mp3 对短读更敏感。
  int read(uint8_t *buf, size_t n);

  // 嗅探用预读：读最多 n 字节但游标不动（后续 read 会重新吐出）。
  int peek(uint8_t *buf, size_t n);

  // 跳到绝对字节偏移。优先命中本地回退缓冲，其次 HTTP Range。
  bool seek(int64_t pos);

  // 打断阻塞中的 recv（stop() 用），让线程立刻返回而不是等 15 秒超时。
  void interrupt();

  // 流是怎么结束的。为什么要区分：对端关连接（kFin）和我们读到了 Content-Length
  // 末尾（kTotal）都让 read() 返回 0，看起来一模一样 —— 但前者是"音源被掐断"，
  // 后者是"正常播完"。不区分就只能猜（2026-12-13 排查 QQ音乐断流时就吃了这个亏）。
  enum class End { kNone = 0, kTotal, kFin, kError };
  End end_reason() const { return end_; }
  static const char *end_name(End e);

  int64_t size() const { return total_; }          // -1 = 未知
  int64_t pos() const { return cursor_; }
  int64_t bytes_read() const { return cursor_; }   // 已读字节（= 当前绝对偏移）
  bool accept_ranges() const { return accept_ranges_; }
  const std::string &content_type() const { return ctype_; }
  const std::string &url() const { return url_; }

  void close();

 private:
  bool connect_and_send(int64_t range_from, std::string *err);
  // range_from = 本次请求的起点（206 时 body 的绝对起始偏移；200 时忽略）
  bool read_head(std::string *err, int64_t range_from = 0);
  int recv_raw(uint8_t *buf, size_t n);            // 原样读 socket（-2 = 重试）
  int fetch(uint8_t *buf, size_t n);               // 处理 chunked 后的一块
  bool discard(int64_t n);                         // 往后读掉 n 字节（不依赖 Range）

  int fd_ = -1;
  int64_t total_ = -1;
  bool chunked_ = false;
  bool accept_ranges_ = false;
  bool eof_ = false;
  bool io_error_ = false;                          // 已报过一次读错误，不刷屏
  End end_ = End::kNone;                           // 结束原因（见 end_reason）
  std::string ctype_;
  std::string url_;
  std::string host_;
  std::string path_;
  int port_ = 80;

  // chunked 状态
  int64_t chunk_left_ = 0;
  bool chunk_done_ = false;
  // 读HTTP头时与头同包到达的原始body字节：chunked时必须先经fetch解块，
  // 不能直接塞进hist_（hist_保存的是解码后的payload，供seek回退）。
  std::vector<uint8_t> pre_;
  size_t pre_pos_ = 0;

  // 回退缓冲：hist_[0] 对应绝对偏移 hist_base_，cursor_ 是当前读位置
  std::vector<uint8_t> hist_;
  int64_t hist_base_ = 0;
  int64_t cursor_ = 0;
};

}  // namespace dlna_stream
