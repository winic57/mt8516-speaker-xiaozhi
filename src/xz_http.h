// xz_http.h —— 极简 HTTP/1.1 客户端（http:// 与 https://）
//
// 只覆盖 OTA 所需：POST/GET、自定义头、Content-Length / chunked、最多 2 次重定向。
// 不支持：HTTP/2、代理、cookie、上传流。
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace xz_http {

struct Request {
  std::string method = "POST";
  std::string url;
  std::string body;
  std::vector<std::pair<std::string, std::string>> headers;
  int timeout_ms = 10000;
  size_t max_body = 64 * 1024;
};

struct Response {
  int status = 0;
  std::string body;
  std::string raw_headers;   // 调试用（不含 body）
  std::string final_url;
};

bool perform(const Request &req, Response *resp, std::string *err);

// 供测试：解析 URL
bool parse_url(const std::string &url, bool *tls, std::string *host, int *port,
               std::string *path, std::string *err);

}  // namespace xz_http
