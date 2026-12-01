#include "http.hpp"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <system_error>
#include <thread>

#include "log.hpp"
#include "strutil.hpp"

namespace {

constexpr size_t kMaxHeaderBytes = 32 * 1024;
constexpr size_t kMaxBodyBytes = 1024 * 1024;

bool writeAll(int fd, const char* data, size_t size) {
    while (size > 0) {
        ssize_t n = ::send(fd, data, size, MSG_NOSIGNAL);
        if (n > 0) {
            data += n;
            size -= static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

bool writeAll(int fd, const std::string& text) { return writeAll(fd, text.data(), text.size()); }

// 返回 true 表示读到数据；false 表示连接已断开或出错。
bool readMore(int fd, std::string& buffer) {
    char temp[8192];
    for (;;) {
        ssize_t n = ::recv(fd, temp, sizeof temp, 0);
        if (n > 0) {
            buffer.append(temp, static_cast<size_t>(n));
            return true;
        }
        if (n == 0) return false;
        if (errno == EINTR) continue;
        return false;
    }
}

std::string httpDate() {
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char buffer[64];
    std::strftime(buffer, sizeof buffer, "%a, %d %b %Y %H:%M:%S GMT", &tm);
    return buffer;
}

// 解析 "host:port" 里的端口部分。
bool parsePort(const std::string& text, long& port) {
    auto parsed = strutil::parseInt64(text);
    if (!parsed || *parsed < 0 || *parsed > 65535) return false;
    port = static_cast<long>(*parsed);
    return true;
}

bool splitTarget(const std::string& target, std::string& path, std::string& query) {
    std::string rest = target;
    // absolute-form（http://host/path）极少出现，但按 RFC 允许。
    size_t scheme = rest.find("://");
    if (scheme != std::string::npos) {
        size_t slash = rest.find('/', scheme + 3);
        if (slash == std::string::npos) return false;
        rest = rest.substr(slash);
    }
    if (rest.empty() || rest[0] != '/') return false;

    size_t question = rest.find('?');
    if (question == std::string::npos) {
        path = rest;
        query.clear();
    } else {
        path = rest.substr(0, question);
        query = rest.substr(question + 1);
    }

    std::string decoded;
    if (!strutil::urlDecode(path, decoded)) return false;
    path = std::move(decoded);
    return true;
}

bool containsToken(const std::string& value, const std::string& token) {
    std::string lowered = strutil::lower(value);
    return lowered.find(token) != std::string::npos;
}

bool sendResponse(int fd, const http::Request& request, const http::Response& response,
                  bool keepAlive) {
    std::string head;
    head.reserve(256);
    head += "HTTP/1.1 ";
    head += std::to_string(response.status);
    head += " ";
    head += http::statusText(response.status);
    head += "\r\n";
    head += "Date: ";
    head += httpDate();
    head += "\r\n";
    if (!response.contentType.empty()) {
        head += "Content-Type: ";
        head += response.contentType;
        head += "\r\n";
    }
    head += "Content-Length: ";
    head += std::to_string(response.body.size());
    head += "\r\n";
    for (const auto& header : response.headers) {
        head += header.first;
        head += ": ";
        head += header.second;
        head += "\r\n";
    }
    head += "Connection: ";
    head += keepAlive ? "keep-alive" : "close";
    head += "\r\n\r\n";

    if (!writeAll(fd, head)) return false;
    // HEAD 只回响应头，但 Content-Length 必须是"有 body 时的长度"。
    if (request.method == "HEAD" || response.body.empty()) return true;
    return writeAll(fd, response.body);
}

// 解析请求行和请求头；失败时返回 false 并填好错误响应。
bool parseHead(const std::string& block, http::Request& request, http::Response& error,
               int& errorStatus) {
    size_t lineEnd = block.find("\r\n");
    std::string requestLine = lineEnd == std::string::npos ? block : block.substr(0, lineEnd);

    std::vector<std::string> parts = strutil::splitWhitespace(requestLine);
    if (parts.size() != 3) {
        errorStatus = 400;
        error.body = "400 Bad Request\n";
        return false;
    }
    if (parts[2] != "HTTP/1.1" && parts[2] != "HTTP/1.0") {
        errorStatus = 400;
        error.body = "400 Bad Request\n";
        return false;
    }

    request.method = parts[0];
    request.target = parts[1];
    request.http10 = parts[2] == "HTTP/1.0";

    if (!splitTarget(request.target, request.path, request.query)) {
        errorStatus = 400;
        error.body = "400 Bad Request\n";
        return false;
    }

    size_t pos = lineEnd == std::string::npos ? block.size() : lineEnd + 2;
    while (pos < block.size()) {
        size_t end = block.find("\r\n", pos);
        std::string line = block.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end == std::string::npos ? block.size() : end + 2;
        if (line.empty()) continue;

        size_t colon = line.find(':');
        if (colon == std::string::npos) {
            errorStatus = 400;
            error.body = "400 Bad Request\n";
            return false;
        }
        std::string name = strutil::lower(strutil::trim(line.substr(0, colon)));
        std::string value = strutil::trim(line.substr(colon + 1));
        if (name.empty()) {
            errorStatus = 400;
            error.body = "400 Bad Request\n";
            return false;
        }
        request.headers[name] = value;
    }
    return true;
}

}  // namespace

namespace http {

const char* statusText(int status) {
    switch (status) {
        case 200: return "OK";
        case 301: return "Moved Permanently";
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 411: return "Length Required";
        case 413: return "Payload Too Large";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        default: return "Unknown";
    }
}

Server::Server(std::string address, Handler handler)
    : address_(std::move(address)), handler_(std::move(handler)) {}

Server::~Server() {
    if (listenFd_ >= 0) ::close(listenFd_);
}

bool Server::start(std::string& error) {
    size_t colon = address_.rfind(':');
    if (colon == std::string::npos) {
        error = "监听地址需要 host:port 形式: " + address_;
        return false;
    }
    std::string host = address_.substr(0, colon);
    std::string portText = address_.substr(colon + 1);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        host = host.substr(1, host.size() - 2);  // [::1]:8787
    }

    long port = 0;
    if (!parsePort(portText, port)) {
        error = "端口无效: " + portText;
        return false;
    }

    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    struct addrinfo* result = nullptr;
    int rc = ::getaddrinfo(host.empty() ? nullptr : host.c_str(), portText.c_str(), &hints, &result);
    if (rc != 0) {
        error = std::string("解析监听地址失败: ") + ::gai_strerror(rc);
        return false;
    }

    int lastError = 0;
    for (struct addrinfo* info = result; info != nullptr; info = info->ai_next) {
        int fd = ::socket(info->ai_family, info->ai_socktype, info->ai_protocol);
        if (fd < 0) {
            lastError = errno;
            continue;
        }
        ::fcntl(fd, F_SETFD, FD_CLOEXEC);

        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (info->ai_family == AF_INET6) {
            int onlyV6 = 0;  // 与 Go 一致：监听 [::] 时同时接受 IPv4
            ::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &onlyV6, sizeof onlyV6);
        }

        if (::bind(fd, info->ai_addr, info->ai_addrlen) != 0) {
            lastError = errno;
            ::close(fd);
            continue;
        }
        if (::listen(fd, 128) != 0) {
            lastError = errno;
            ::close(fd);
            continue;
        }

        struct sockaddr_storage address {};
        socklen_t length = sizeof address;
        if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&address), &length) == 0) {
            if (address.ss_family == AF_INET) {
                port_ = ntohs(reinterpret_cast<struct sockaddr_in*>(&address)->sin_port);
            } else if (address.ss_family == AF_INET6) {
                port_ = ntohs(reinterpret_cast<struct sockaddr_in6*>(&address)->sin6_port);
            }
        }

        listenFd_ = fd;
        ::freeaddrinfo(result);
        return true;
    }

    ::freeaddrinfo(result);
    error = "监听 " + address_ + " 失败: " + std::strerror(lastError);
    return false;
}

void Server::run() {
    for (;;) {
        int fd = ::accept(listenFd_, nullptr, nullptr);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            logf("accept 失败: %s", std::strerror(errno));
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        try {
            std::thread([this, fd] { serveConnection(fd); }).detach();
        } catch (const std::system_error&) {
            ::close(fd);
        }
    }
}

void Server::serveConnection(int fd) {
    ::fcntl(fd, F_SETFD, FD_CLOEXEC);

    // 空闲 120 秒后断开 keep-alive 连接；发送超时留足宽限，
    // 但采样接口最长 30 秒，客户端提前断开时不能把自己卡死。
    struct timeval receiveTimeout {120, 0};
    struct timeval sendTimeout {60, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &receiveTimeout, sizeof receiveTimeout);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof sendTimeout);

    int noDelay = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof noDelay);

    std::string buffer;
    for (;;) {
        bool keepAlive = true;
        if (!handleOne(fd, buffer, keepAlive)) break;
        if (!keepAlive) break;
    }
    ::close(fd);
}

bool Server::handleOne(int fd, std::string& buffer, bool& keepAlive) {
    keepAlive = true;

    size_t headerEnd = buffer.find("\r\n\r\n");
    while (headerEnd == std::string::npos) {
        if (buffer.size() > kMaxHeaderBytes) {
            Request request;
            Response response;
            response.status = 431;
            response.body = "431 Request Header Fields Too Large\n";
            sendResponse(fd, request, response, false);
            return false;
        }
        if (!readMore(fd, buffer)) return false;
        headerEnd = buffer.find("\r\n\r\n");
    }

    std::string headBlock = buffer.substr(0, headerEnd);
    buffer.erase(0, headerEnd + 4);

    Request request;
    Response response;
    int errorStatus = 0;
    if (!parseHead(headBlock, request, response, errorStatus)) {
        response.status = errorStatus;
        response.contentType = "text/plain; charset=utf-8";
        sendResponse(fd, request, response, false);
        return false;
    }

    // 连接是否复用：HTTP/1.1 默认复用，HTTP/1.0 默认关闭。
    keepAlive = !request.http10;
    auto connection = request.headers.find("connection");
    if (connection != request.headers.end()) {
        if (containsToken(connection->second, "close")) keepAlive = false;
        else if (request.http10 && containsToken(connection->second, "keep-alive")) keepAlive = true;
    }

    auto transferEncoding = request.headers.find("transfer-encoding");
    if (transferEncoding != request.headers.end() &&
        !containsToken(transferEncoding->second, "identity")) {
        Response error;
        error.status = 400;
        error.body = "不支持 Transfer-Encoding\n";
        sendResponse(fd, request, error, false);
        return false;
    }

    size_t contentLength = 0;
    auto lengthHeader = request.headers.find("content-length");
    if (lengthHeader != request.headers.end()) {
        auto parsed = strutil::parseInt64(lengthHeader->second);
        if (!parsed || *parsed < 0) {
            Response error;
            error.status = 400;
            error.body = "400 Bad Request\n";
            sendResponse(fd, request, error, false);
            return false;
        }
        contentLength = static_cast<size_t>(*parsed);
        if (contentLength > kMaxBodyBytes) {
            Response error;
            error.status = 413;
            error.body = "413 Payload Too Large\n";
            sendResponse(fd, request, error, false);
            return false;
        }
    }

    while (buffer.size() < contentLength) {
        if (!readMore(fd, buffer)) return false;
    }
    request.body = buffer.substr(0, contentLength);
    buffer.erase(0, contentLength);
    request.keepAlive = keepAlive;

    try {
        handler_(request, response);
    } catch (const std::exception& error) {
        logf("处理请求失败: %s", error.what());
        response = Response();
        response.status = 500;
        response.body = "500 Internal Server Error\n";
    } catch (...) {
        logf("处理请求失败: 未知异常");
        response = Response();
        response.status = 500;
        response.body = "500 Internal Server Error\n";
    }

    if (response.close) keepAlive = false;
    if (!sendResponse(fd, request, response, keepAlive)) return false;
    return true;
}

}  // namespace http
