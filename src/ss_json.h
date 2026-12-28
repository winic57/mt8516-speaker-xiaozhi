// ss_json.h —— 极简 JSON（协议够用即可，不引第三方库）
//
// 为什么自己写
// ----------
// 设备上零第三方依赖是既有原则。Sendspin 的 JSON 只用到：对象、数组、字符串、
// 数字、布尔、null —— 没有浮点精度要求、没有超大文档、没有流式解析。
// 一个 250 行的递归下降解析器足够，而且能单测。
//
// 构造侧不提供通用 builder：协议里要发的报文就那么几条（client/init、client/hello、
// client/state），用字符串拼接 + escape() 比套一层对象树更直观、更好读。
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ss_json {

struct Value;
using ValuePtr = std::shared_ptr<Value>;

struct Value {
  enum Type { kNull, kBool, kNumber, kString, kArray, kObject };
  Type type = kNull;
  bool b = false;
  double num = 0.0;
  std::string str;
  std::vector<ValuePtr> arr;
  std::map<std::string, ValuePtr> obj;

  // 取对象字段；不存在返回 nullptr（调用方自己判空，不抛异常）
  ValuePtr get(const std::string &key) const;
  // 取数组元素
  ValuePtr at(size_t i) const;

  bool is_string() const { return type == kString; }
  bool is_array() const { return type == kArray; }
  bool is_object() const { return type == kObject; }
};

// 解析整段文本；失败返回 false（不抛异常）
bool parse(const std::string &text, ValuePtr *out);

// 把字符串转义成 JSON 字面量内容（不含两侧引号）
std::string escape(const std::string &s);

// 便捷：把字符串包成 JSON 字符串字面量（含引号）
std::string quote(const std::string &s);

}  // namespace ss_json
