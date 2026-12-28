// ss_json.cpp —— 递归下降 JSON 解析（只覆盖协议用到的结构）
#include "ss_json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ss_json {
namespace {

struct Parser {
  const char *p;
  const char *end;
  int depth = 0;

  void skip_ws() {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
  }

  bool literal(const char *lit) {
    size_t n = strlen(lit);
    if (static_cast<size_t>(end - p) < n) return false;
    if (memcmp(p, lit, n) != 0) return false;
    p += n;
    return true;
  }

  bool parse_value(ValuePtr *out);

  bool parse_string(std::string *out) {
    if (p >= end || *p != '"') return false;
    p++;
    out->clear();
    while (p < end) {
      char c = *p++;
      if (c == '"') return true;
      if (c != '\\') {
        out->push_back(c);
        continue;
      }
      if (p >= end) return false;
      char e = *p++;
      switch (e) {
        case '"': out->push_back('"'); break;
        case '\\': out->push_back('\\'); break;
        case '/': out->push_back('/'); break;
        case 'b': out->push_back('\b'); break;
        case 'f': out->push_back('\f'); break;
        case 'n': out->push_back('\n'); break;
        case 'r': out->push_back('\r'); break;
        case 't': out->push_back('\t'); break;
        case 'u': {
          if (end - p < 4) return false;
          char hex[5] = {p[0], p[1], p[2], p[3], 0};
          p += 4;
          unsigned cp = static_cast<unsigned>(strtoul(hex, nullptr, 16));
          // 只处理 BMP，够协议用；代理对不在 Sendspin 的报文里出现
          if (cp < 0x80) {
            out->push_back(static_cast<char>(cp));
          } else if (cp < 0x800) {
            out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          } else {
            out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
          }
          break;
        }
        default:
          return false;
      }
    }
    return false;
  }

  bool parse_number(double *out) {
    const char *start = p;
    if (p < end && (*p == '-' || *p == '+')) p++;
    bool digits = false;
    while (p < end && ((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' || *p == 'E' ||
                       *p == '+' || *p == '-')) {
      if (*p >= '0' && *p <= '9') digits = true;
      p++;
    }
    if (!digits) return false;
    std::string tmp(start, static_cast<size_t>(p - start));
    *out = atof(tmp.c_str());
    return true;
  }
};

bool Parser::parse_value(ValuePtr *out) {
  skip_ws();
  if (p >= end) return false;
  if (++depth > 32) return false;  // 防深嵌套把栈打穿

  auto v = std::make_shared<Value>();
  char c = *p;

  if (c == '{') {
    p++;
    v->type = Value::kObject;
    skip_ws();
    if (p < end && *p == '}') {
      p++;
      *out = v;
      depth--;
      return true;
    }
    while (true) {
      skip_ws();
      std::string key;
      if (!parse_string(&key)) return false;
      skip_ws();
      if (p >= end || *p != ':') return false;
      p++;
      ValuePtr child;
      if (!parse_value(&child)) return false;
      v->obj[key] = child;
      skip_ws();
      if (p < end && *p == ',') {
        p++;
        continue;
      }
      if (p < end && *p == '}') {
        p++;
        break;
      }
      return false;
    }
  } else if (c == '[') {
    p++;
    v->type = Value::kArray;
    skip_ws();
    if (p < end && *p == ']') {
      p++;
      *out = v;
      depth--;
      return true;
    }
    while (true) {
      ValuePtr child;
      if (!parse_value(&child)) return false;
      v->arr.push_back(child);
      skip_ws();
      if (p < end && *p == ',') {
        p++;
        continue;
      }
      if (p < end && *p == ']') {
        p++;
        break;
      }
      return false;
    }
  } else if (c == '"') {
    v->type = Value::kString;
    if (!parse_string(&v->str)) return false;
  } else if (literal("true")) {
    v->type = Value::kBool;
    v->b = true;
  } else if (literal("false")) {
    v->type = Value::kBool;
    v->b = false;
  } else if (literal("null")) {
    v->type = Value::kNull;
  } else {
    v->type = Value::kNumber;
    if (!parse_number(&v->num)) return false;
  }

  depth--;
  *out = v;
  return true;
}

}  // namespace

ValuePtr Value::get(const std::string &key) const {
  if (type != kObject) return nullptr;
  auto it = obj.find(key);
  return it == obj.end() ? nullptr : it->second;
}

ValuePtr Value::at(size_t i) const {
  if (type != kArray || i >= arr.size()) return nullptr;
  return arr[i];
}

bool parse(const std::string &text, ValuePtr *out) {
  Parser ps{text.data(), text.data() + text.size(), 0};
  if (!ps.parse_value(out)) return false;
  ps.skip_ws();
  return ps.p == ps.end;  // 必须整段消费完
}

std::string escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

std::string quote(const std::string &s) { return "\"" + escape(s) + "\""; }

}  // namespace ss_json
