// http_server.h —— 单线程 select+accept 的极简 HTTP/1.1 服务
//
// 设计约束（阶段 4 定案）：
//   - 访问者 ≤2 人，单线程阻塞足够，不引入线程池；
//   - 一次连接只处理一个请求，响应后 close（Connection: close）；
//   - 请求头 8KB、请求体 16KB 上限，超限直接 413，防慢速/超大请求。
#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace xw {

struct Request {
  std::string method;
  std::string path;   // 已去掉 query
  std::string query;
  std::map<std::string, std::string> headers;  // key 全小写
  std::string body;

  // 先查 query，再查表单 body（application/x-www-form-urlencoded）
  std::string param(const std::string &k) const;
  // 键是否存在（用于区分"没提交"和"提交了空值"）
  bool has_param(const std::string &k) const;
  std::string header(const std::string &k) const;
};

struct Response {
  int status = 200;
  std::string ctype = "text/plain; charset=utf-8";
  std::string body;

  void json(const std::string &b, int st = 200);
  void text(const std::string &b, int st = 200);
};

using Handler = std::function<void(const Request &, Response &)>;

class Server {
 public:
  ~Server();

  bool start(const std::string &bind_addr, int port);
  void route(const std::string &method, const std::string &path, Handler h);
  void fallback(Handler h);
  void loop();
  void stop();

 private:
  void handle(int fd);
  void dispatch(const Request &req, Response &resp);

  struct Route {
    std::string method;
    std::string path;
    Handler h;
  };

  std::vector<Route> routes_;
  Handler fallback_;
  int fd_ = -1;
  int port_ = 0;
  std::atomic<bool> run_{false};
};

}  // namespace xw
