// dlna_xml.h —— 极简 XML 扫描器（只服务 SOAP / DIDL，不做通用 DOM）
//
// ★ 为什么必须有个真解析器，而不是正则（2026-12-13 的两次事故）：
//   ① 正则让标签名带冒号 → `<s:Envelope>` 被当成第一个参数，`.*?` 吞掉整个 body，
//      结果 `CurrentURI` 恒空、7 次投放 6 次回 402。
//   ② "第一个 http 开头的字符串"抓到了 `xmlns:dc="http://purl.org/dc/elements/1.1/"`
//      这个命名空间声明，把它当成了音频地址。
//   这两件事在标准 XML 上是必然，所以这里做一个能认命名空间前缀、CDATA、实体、
//   自闭合标签的扫描器，正则只留给"XML 本身已经坏掉"的兜底。
//
// 能力边界：只需要"元素名 + 属性 + 文本 + 父子关系"，不需要 schema 校验、
// 不需要命名空间解析语义（名字里的前缀直接丢掉，按本地名比对）。
#pragma once

#include <string>
#include <vector>

namespace dlna_xml {

struct Attr {
  std::string name;    // 已去命名空间前缀、已转小写
  std::string value;   // 已反转义
};

struct Node {
  std::string name;             // 已去前缀、已转小写（"dc:title" → "title"）
  std::string raw;              // 已去前缀、保留原始大小写（构造响应时要用 "Play" 而不是 "play"）
  std::vector<Attr> attrs;
  std::string text;             // 该元素的直接文本（含 CDATA，已反转义）
  int depth = 0;
  int parent = -1;              // nodes 里的下标，-1 = 顶层
  int children = 0;             // 直接子元素个数
};

// 扫描整份 XML。坏 XML 不抛异常：能在哪停就在哪停，已解析出的节点照常返回
// （真实的 App 确实会发不闭合的片段，此时"尽力而为"比"整包丢弃"有用）。
std::vector<Node> scan(const std::string &xml);

// 便捷查询：按本地名找第一个（不区分大小写）
const Node *first(const std::vector<Node> &nodes, const char *name);
std::string text_of(const std::vector<Node> &nodes, const char *name);
std::string attr_of(const Node &n, const char *attr_name);

}  // namespace dlna_xml
