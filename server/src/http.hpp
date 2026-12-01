#pragma once

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

// 一个只够本服务使用的 HTTP/1.1 服务端：
//   * 支持 keep-alive（浏览器加载多个静态文件时不必反复建连）；
//   * 支持 HEAD（不发送响应体，但保留正确的 Content-Length）；
//   * 每个连接一个线程，与 Go 版本的“每请求一个 goroutine”对应；
//   * 不实现 chunked、Range、压缩等本服务用不到的特性。
namespace http {

struct Request {
    std::string method;
    std::string target;
    std::string path;   // 已 percent-decode，不含 query
    std::string query;  // 原始 query（未解码）
    std::map<std::string, std::string> headers;  // 键为小写
    std::string body;
    bool http10 = false;
    bool keepAlive = true;
};

struct Response {
    int status = 200;
    std::string contentType = "text/plain; charset=utf-8";
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    bool close = false;
};

const char* statusText(int status);

class Server {
  public:
    using Handler = std::function<void(const Request&, Response&)>;

    Server(std::string address, Handler handler);
    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // 解析地址、绑定并开始监听。失败时 error 带可读原因。
    bool start(std::string& error);

    int port() const { return port_; }

    // 接受连接并处理，直到进程被结束（正常情况下不会返回）。
    void run();

  private:
    void serveConnection(int fd);
    // 处理一个请求；返回 false 表示连接已不可用。
    bool handleOne(int fd, std::string& buffer, bool& keepAlive);

    std::string address_;
    Handler handler_;
    int listenFd_ = -1;
    int port_ = 0;
};

}  // namespace http
