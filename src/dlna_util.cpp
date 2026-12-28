// dlna_util.cpp —— 纯逻辑（可在 PC 上编：见 tools/test_dlna_logic.cpp）
#include "dlna_util.h"

#include <cstdio>
#include <cstring>

namespace dlna_util {

std::string xml_escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&apos;"; break;
      default: out += c;
    }
  }
  return out;
}

void append_utf8(std::string *out, uint32_t cp) {
  if (!out) return;
  if (cp < 0x80) {
    out->push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

namespace {

// 找 s 里从 pos 开始的下一个 ';'，用于命名实体
bool decode_named(const std::string &body, std::string *out) {
  if (body == "amp") { *out = "&"; return true; }
  if (body == "lt") { *out = "<"; return true; }
  if (body == "gt") { *out = ">"; return true; }
  if (body == "quot") { *out = "\""; return true; }
  if (body == "apos") { *out = "'"; return true; }
  return false;
}

}  // namespace

std::string xml_unescape(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '&') {
      out.push_back(s[i]);
      continue;
    }
    const size_t semi = s.find(';', i + 1);
    // 实体名最长 32 字符；找不到分号就按普通字符处理（坏 XML 不该吞内容）
    if (semi == std::string::npos || semi - i > 32) {
      out.push_back(s[i]);
      continue;
    }
    const std::string body = s.substr(i + 1, semi - i - 1);
    std::string dec;
    if (!body.empty() && body[0] == '#') {
      uint32_t cp = 0;
      bool ok = false;
      if (body.size() > 1 && (body[1] == 'x' || body[1] == 'X')) {
        for (size_t k = 2; k < body.size(); ++k) {
          const char c = body[k];
          cp <<= 4;
          if (c >= '0' && c <= '9') cp |= static_cast<uint32_t>(c - '0');
          else if (c >= 'a' && c <= 'f') cp |= static_cast<uint32_t>(c - 'a' + 10);
          else if (c >= 'A' && c <= 'F') cp |= static_cast<uint32_t>(c - 'A' + 10);
          else { ok = false; break; }
          ok = true;
        }
      } else {
        for (size_t k = 1; k < body.size(); ++k) {
          const char c = body[k];
          if (c < '0' || c > '9') { ok = false; break; }
          cp = cp * 10 + static_cast<uint32_t>(c - '0');
          ok = true;
        }
      }
      if (ok && cp > 0 && cp <= 0x10FFFF) {
        append_utf8(&out, cp);
        i = semi;
        continue;
      }
      out.push_back(s[i]);
      continue;
    }
    if (decode_named(body, &dec)) {
      out += dec;
      i = semi;
      continue;
    }
    out.push_back(s[i]);
  }
  return out;
}

std::string to_lower(const std::string &s) {
  std::string out = s;
  for (char &c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

std::string trim(const std::string &s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' ||
                   s[e - 1] == '\n')) --e;
  return s.substr(b, e - b);
}

std::string fmt_hms(int64_t ms) {
  if (ms < 0) ms = 0;
  const int64_t total = ms / 1000;
  const int64_t h = total / 3600;
  const int64_t m = (total % 3600) / 60;
  const int64_t s = total % 60;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld",
                static_cast<long long>(h), static_cast<long long>(m),
                static_cast<long long>(s));
  return buf;
}

int64_t parse_hms(const std::string &s) {
  // 允许 H:MM:SS / HH:MM:SS / H:MM:SS.mmm / MM:SS（有的控制器省小时）
  const std::string t = trim(s);
  if (t.empty()) return -1;
  int64_t parts[3] = {0, 0, 0};
  int n = 0;
  size_t i = 0;
  while (i < t.size() && n < 3) {
    int64_t v = 0;
    bool any = false;
    while (i < t.size() && t[i] >= '0' && t[i] <= '9') {
      v = v * 10 + (t[i] - '0');
      any = true;
      ++i;
    }
    if (!any) return -1;
    parts[n++] = v;
    if (i < t.size() && t[i] == '.') {
      // 小数部分（秒的小数）直接丢掉：RelTime 只到秒
      ++i;
      while (i < t.size() && t[i] >= '0' && t[i] <= '9') ++i;
    }
    if (i < t.size() && t[i] == ':') { ++i; continue; }
    break;
  }
  if (n == 0) return -1;
  int64_t h = 0, m = 0, sec = 0;
  if (n == 3) { h = parts[0]; m = parts[1]; sec = parts[2]; }
  else if (n == 2) { m = parts[0]; sec = parts[1]; }
  else { sec = parts[0]; }
  return ((h * 3600 + m * 60 + sec) * 1000);
}

std::string strip_xmlns(const std::string &s) {
  std::string out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    // 只认 "xmlns" 后面紧跟 '=' 或 ':' 的形式；"xmlnsfoo" 之类不算
    if (s.compare(i, 5, "xmlns") == 0) {
      size_t j = i + 5;
      bool is_decl = false;
      if (j < s.size() && s[j] == ':') {
        while (j < s.size() && s[j] != '=' && s[j] != ' ' && s[j] != '\t' &&
               s[j] != '>' && s[j] != '/') {
          ++j;
        }
        is_decl = (j < s.size() && s[j] == '=');
      } else if (j < s.size() && s[j] == '=') {
        is_decl = true;
      }
      if (is_decl) {
        while (j < s.size() && s[j] != '"' && s[j] != '\'') ++j;
        if (j < s.size()) {
          const char q = s[j++];
          while (j < s.size() && s[j] != q) ++j;
          if (j < s.size()) ++j;
        }
        out += ' ';
        i = j;
        continue;
      }
    }
    out += s[i++];
  }
  return out;
}

bool is_audio_url(const std::string &u) {
  static const char *kExt[] = {".mp3",  ".flac", ".wav", ".m4a",
                               ".aac",  ".ape",  ".ogg"};
  const std::string t = to_lower(u);
  for (const char *e : kExt) {
    const size_t len = std::strlen(e);
    size_t p = t.find(e);
    while (p != std::string::npos) {
      const size_t after = p + len;
      if (after >= t.size() || t[after] == '?' || t[after] == '&' ||
          t[after] == '#' || t[after] == '"') {
        return true;
      }
      p = t.find(e, p + 1);
    }
  }
  return false;
}

std::string first_http_url(const std::string &raw) {
  const std::string t = strip_xmlns(raw);
  std::string first;
  size_t i = 0;
  while (i < t.size()) {
    const size_t p = t.find("http", i);
    if (p == std::string::npos) break;
    const bool is_http = t.compare(p, 7, "http://") == 0;
    const bool is_https = t.compare(p, 8, "https://") == 0;
    if (!is_http && !is_https) { i = p + 4; continue; }
    size_t e = p;
    while (e < t.size() && t[e] != '"' && t[e] != '\'' && t[e] != '<' &&
           t[e] != '>' && t[e] != ' ' && t[e] != '\t' && t[e] != '\r' &&
           t[e] != '\n') {
      ++e;
    }
    const std::string u = t.substr(p, e - p);
    // 命名空间域不是媒体地址（实测踩过：http://purl.org/dc/elements/1.1/）
    if (u.find("purl.org") != std::string::npos ||
        u.find("schemas-upnp-org") != std::string::npos ||
        u.find("w3.org") != std::string::npos ||
        u.find("xmlsoap.org") != std::string::npos) {
      i = e;
      continue;
    }
    if (is_audio_url(u)) return u;      // 优先音频后缀
    if (first.empty()) first = u;
    i = e;
  }
  return first;
}

}  // namespace dlna_util
