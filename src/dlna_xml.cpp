// dlna_xml.cpp —— 单遍扫描实现
#include "dlna_xml.h"

#include <vector>

#include "dlna_util.h"

namespace dlna_xml {
namespace {

bool is_space(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// 取本地名：去掉 'xmlns' 本身、"xmlns:xx"、"dc:title" 的前缀
std::string strip_prefix(const std::string &raw) {
  const size_t c = raw.find(':');
  return (c == std::string::npos) ? raw : raw.substr(c + 1);
}

std::string local_name(const std::string &raw) {
  return dlna_util::to_lower(strip_prefix(raw));
}

// 解析标签内的属性串（不含标签名），返回属性列表
void parse_attrs(const std::string &s, std::vector<Attr> *out) {
  size_t i = 0;
  const size_t n = s.size();
  while (i < n) {
    while (i < n && is_space(s[i])) ++i;
    if (i >= n) break;
    const size_t name_b = i;
    while (i < n && !is_space(s[i]) && s[i] != '=' && s[i] != '/') ++i;
    if (i == name_b) { ++i; continue; }          // 孤立字符，跳过防死循环
    std::string name = s.substr(name_b, i - name_b);
    while (i < n && is_space(s[i])) ++i;
    std::string value;
    if (i < n && s[i] == '=') {
      ++i;
      while (i < n && is_space(s[i])) ++i;
      if (i < n && (s[i] == '"' || s[i] == '\'')) {
        const char q = s[i++];
        const size_t vb = i;
        while (i < n && s[i] != q) ++i;
        value = dlna_util::xml_unescape(s.substr(vb, i - vb));
        if (i < n) ++i;                          // 跳过收尾引号
      } else {
        const size_t vb = i;
        while (i < n && !is_space(s[i]) && s[i] != '/') ++i;
        value = dlna_util::xml_unescape(s.substr(vb, i - vb));
      }
    }
    // 命名空间声明不是"属性"，丢掉免得被误当成数据
    const std::string lower = dlna_util::to_lower(name);
    if (lower == "xmlns" || lower.compare(0, 6, "xmlns:") == 0) continue;
    Attr a;
    a.name = local_name(name);
    a.value = value;
    out->push_back(std::move(a));
  }
}

}  // namespace

std::vector<Node> scan(const std::string &xml) {
  std::vector<Node> out;
  std::vector<int> stack;          // 当前未闭合元素的 nodes 下标
  int depth = 0;
  size_t i = 0;
  const size_t n = xml.size();

  auto append_text = [&](const std::string &raw, bool escape) {
    if (stack.empty()) return;                 // 根节点外的空白，忽略
    Node &cur = out[static_cast<size_t>(stack.back())];
    cur.text += escape ? dlna_util::xml_unescape(raw) : raw;
  };

  while (i < n) {
    if (xml[i] != '<') {
      size_t j = xml.find('<', i);
      if (j == std::string::npos) j = n;
      append_text(xml.substr(i, j - i), true);
      i = j;
      continue;
    }

    // <?xml ... ?>
    if (xml.compare(i, 2, "<?") == 0) {
      const size_t e = xml.find("?>", i + 2);
      i = (e == std::string::npos) ? n : e + 2;
      continue;
    }
    // <!-- ... -->
    if (xml.compare(i, 4, "<!--") == 0) {
      const size_t e = xml.find("-->", i + 4);
      i = (e == std::string::npos) ? n : e + 3;
      continue;
    }
    // <![CDATA[ ... ]]>  —— 原样内容，不做实体反转义
    if (xml.compare(i, 9, "<![CDATA[") == 0) {
      const size_t e = xml.find("]]>", i + 9);
      const size_t end = (e == std::string::npos) ? n : e;
      append_text(xml.substr(i + 9, end - (i + 9)), false);
      i = (e == std::string::npos) ? n : e + 3;
      continue;
    }
    // <!DOCTYPE ...>
    if (xml.compare(i, 2, "<!") == 0) {
      const size_t e = xml.find('>', i + 2);
      i = (e == std::string::npos) ? n : e + 1;
      continue;
    }
    // </Tag>
    if (xml.compare(i, 2, "</") == 0) {
      const size_t e = xml.find('>', i + 2);
      if (!stack.empty()) stack.pop_back();
      if (depth > 0) --depth;
      i = (e == std::string::npos) ? n : e + 1;
      continue;
    }

    // <Tag attr="v" ...> 或 <Tag .../>
    size_t j = i + 1;
    size_t name_b = j;
    while (j < n && !is_space(xml[j]) && xml[j] != '>' && xml[j] != '/') ++j;
    if (j == name_b) { ++i; continue; }           // 裸 '<'
    const std::string raw_name = xml.substr(name_b, j - name_b);

    // 找标签结束位置（注意：属性值里可能有 '>'，所以按引号状态走）
    size_t k = j;
    char quote = 0;
    bool self_close = false;
    while (k < n) {
      const char c = xml[k];
      if (quote) {
        if (c == quote) quote = 0;
      } else if (c == '"' || c == '\'') {
        quote = c;
      } else if (c == '>') {
        // 回看前一个非空白字符是不是 '/'
        size_t b = k;
        while (b > j && is_space(xml[b - 1])) --b;
        self_close = (b > j && xml[b - 1] == '/');
        break;
      }
      ++k;
    }
    const std::string attr_str = (k > j) ? xml.substr(j, (k > j) ? k - j : 0) : "";

    Node node;
    node.name = local_name(raw_name);
    node.raw = strip_prefix(raw_name);
    parse_attrs(attr_str, &node.attrs);
    node.depth = depth;
    node.parent = stack.empty() ? -1 : stack.back();
    if (node.parent >= 0) ++out[static_cast<size_t>(node.parent)].children;

    const int self_idx = static_cast<int>(out.size());
    out.push_back(std::move(node));

    if (self_close) {
      // 自闭合：不入栈，depth 不变
    } else {
      stack.push_back(self_idx);
      ++depth;
    }
    i = (k == n) ? n : k + 1;
  }
  return out;
}

const Node *first(const std::vector<Node> &nodes, const char *name) {
  const std::string want = dlna_util::to_lower(name ? name : "");
  for (const Node &n : nodes) {
    if (n.name == want) return &n;
  }
  return nullptr;
}

std::string text_of(const std::vector<Node> &nodes, const char *name) {
  const Node *n = first(nodes, name);
  return n ? dlna_util::trim(n->text) : std::string();
}

std::string attr_of(const Node &n, const char *attr_name) {
  const std::string want = dlna_util::to_lower(attr_name ? attr_name : "");
  for (const Attr &a : n.attrs) {
    if (a.name == want) return a.value;
  }
  return std::string();
}

}  // namespace dlna_xml
