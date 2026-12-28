// wire.h —— ESPHome API 的 protobuf 线格式最小实现（手写，零依赖）
//
// 只实现本项目用到的部分：varint、tag、length-delimited（string/bytes/嵌套消息）、
// fixed32（float）。
//
// 参考（官方）：esphome/components/api/proto.h 的 ProtoVarInt / ProtoWriteBuffer 语义。
#ifndef X1VA_WIRE_H
#define X1VA_WIRE_H

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace wire {

// ---------------- 写入 ----------------
class Writer {
 public:
  explicit Writer(std::vector<uint8_t> *out) : out_(out) {}

  void varint(uint64_t v) {
    while (v >= 0x80) {
      out_->push_back(static_cast<uint8_t>(v | 0x80));
      v >>= 7;
    }
    out_->push_back(static_cast<uint8_t>(v));
  }

  void tag(uint32_t field, uint32_t type) { varint((static_cast<uint64_t>(field) << 3) | type); }

  void uint32(uint32_t field, uint32_t v) {
    if (v == 0) return;  // proto3 默认值不序列化
    tag(field, 0);
    varint(v);
  }
  void boolean(uint32_t field, bool v) {
    if (!v) return;
    tag(field, 0);
    varint(1);
  }
  void int32(uint32_t field, int32_t v) { uint32(field, static_cast<uint32_t>(v)); }
  // sint32 必须走 zigzag（proto 的 sint32 语义）。负数用 int32 编码会变 10 字节 varint，
  // 对端按 sint32 解析会得到错误值。蓝牙代理的 rssi 就是 sint32。
  void sint32(uint32_t field, int32_t v) {
    if (v == 0) return;
    uint32_t zz = (static_cast<uint32_t>(v) << 1) ^ static_cast<uint32_t>(v >> 31);
    tag(field, 0);
    varint(zz);
  }
  // uint64（蓝牙代理的 MAC 地址）
  void uint64(uint32_t field, uint64_t v) {
    if (v == 0) return;
    tag(field, 0);
    varint(v);
  }
  // 强制写，即使值为 0。用于 proto 的 fixed_array 语义：
  // BluetoothGATTService.uuid 是 repeated uint64 (fixed_array_size=2)，
  // 官方 encode 逻辑是「两个都为 0 才整段跳过，否则两个都写」。
  void uint64_force(uint32_t field, uint64_t v) {
    tag(field, 0);
    varint(v);
  }

  void fixed32(uint32_t field, uint32_t v) {
    if (v == 0) return;
    tag(field, 5);
    out_->push_back(static_cast<uint8_t>(v));
    out_->push_back(static_cast<uint8_t>(v >> 8));
    out_->push_back(static_cast<uint8_t>(v >> 16));
    out_->push_back(static_cast<uint8_t>(v >> 24));
  }
  void float32(uint32_t field, float f) {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    fixed32(field, v);
  }

  void string(uint32_t field, const std::string &s) {
    if (s.empty()) return;
    tag(field, 2);
    varint(s.size());
    out_->insert(out_->end(), s.begin(), s.end());
  }
  void bytes(uint32_t field, const uint8_t *data, size_t len) {
    if (len == 0) return;
    tag(field, 2);
    varint(len);
    out_->insert(out_->end(), data, data + len);
  }
  // 嵌套消息：先写子消息到临时 buffer，再作为 length-delimited 写入
  void message(uint32_t field, const std::vector<uint8_t> &sub) {
    if (sub.empty()) return;
    tag(field, 2);
    varint(sub.size());
    out_->insert(out_->end(), sub.begin(), sub.end());
  }

 private:
  std::vector<uint8_t> *out_;
};

// ---------------- 读取 ----------------
class Reader {
 public:
  Reader(const uint8_t *data, size_t len) : p_(data), end_(data + len) {}

  bool eof() const { return p_ >= end_; }

  bool varint(uint64_t *out) {
    uint64_t v = 0;
    int shift = 0;
    while (p_ < end_ && shift <= 63) {
      uint8_t b = *p_++;
      v |= static_cast<uint64_t>(b & 0x7F) << shift;
      if ((b & 0x80) == 0) {
        *out = v;
        return true;
      }
      shift += 7;
    }
    return false;
  }

  // 读下一个 tag；返回 false 表示结束
  bool next(uint32_t *field, uint32_t *type) {
    if (p_ >= end_) return false;
    uint64_t t;
    if (!varint(&t)) return false;
    *field = static_cast<uint32_t>(t >> 3);
    *type = static_cast<uint32_t>(t & 0x7);
    return true;
  }

  bool skip(uint32_t type) {
    uint64_t v;
    switch (type) {
      case 0: return varint(&v);
      case 1:
        if (end_ - p_ < 8) return false;
        p_ += 8;
        return true;
      case 2: {
        if (!varint(&v)) return false;
        if (static_cast<size_t>(end_ - p_) < v) return false;
        p_ += v;
        return true;
      }
      case 5:
        if (end_ - p_ < 4) return false;
        p_ += 4;
        return true;
      default: return false;
    }
  }

  bool as_varint(uint32_t *out) {
    uint64_t v;
    if (!varint(&v)) return false;
    *out = static_cast<uint32_t>(v);
    return true;
  }

  bool fixed32(uint32_t *out) {
    if (p_ + 4 > end_) return false;
    std::memcpy(out, p_, 4);
    p_ += 4;
    return true;
  }

  bool as_string(std::string *out) {
    uint64_t n;
    if (!varint(&n)) return false;
    if (static_cast<size_t>(end_ - p_) < n) return false;
    out->assign(reinterpret_cast<const char *>(p_), static_cast<size_t>(n));
    p_ += n;
    return true;
  }

  bool as_bytes(const uint8_t **data, size_t *len) {
    uint64_t n;
    if (!varint(&n)) return false;
    if (static_cast<size_t>(end_ - p_) < n) return false;
    *data = p_;
    *len = static_cast<size_t>(n);
    p_ += n;
    return true;
  }

  bool as_float(float *out) {
    if (end_ - p_ < 4) return false;
    uint32_t v = static_cast<uint32_t>(p_[0]) | (static_cast<uint32_t>(p_[1]) << 8) |
                 (static_cast<uint32_t>(p_[2]) << 16) | (static_cast<uint32_t>(p_[3]) << 24);
    std::memcpy(out, &v, 4);
    p_ += 4;
    return true;
  }

 private:
  const uint8_t *p_;
  const uint8_t *end_;
};

}  // namespace wire

#endif  // X1VA_WIRE_H
