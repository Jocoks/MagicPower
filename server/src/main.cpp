#include <csignal>
#include <cstdio>
#include <string>

#include "app.hpp"
#include "http.hpp"
#include "log.hpp"

namespace {

void printUsage(const char* program) {
    std::fprintf(stderr, "用法: %s [-addr host:port]\n", program);
    std::fprintf(stderr, "  -addr string\n");
    std::fprintf(stderr, "        监听地址（默认 127.0.0.1:8787）\n");
}

}  // namespace

int main(int argc, char** argv) {
    // 客户端（WebView 离开页面）提前断开时，写 socket 会触发 SIGPIPE，
    // 默认动作会直接杀掉进程，必须忽略。
    std::signal(SIGPIPE, SIG_IGN);

    std::string address = "127.0.0.1:8787";
    for (int i = 1; i < argc; ++i) {
        std::string argument = argv[i];
        if (argument == "-h" || argument == "--help") {
            printUsage(argv[0]);
            return 0;
        }
        if (argument == "-addr") {
            if (i + 1 >= argc) {
                printUsage(argv[0]);
                return 2;
            }
            address = argv[++i];
            continue;
        }
        if (argument.rfind("-addr=", 0) == 0) {
            address = argument.substr(6);
            continue;
        }
        std::fprintf(stderr, "未知参数: %s\n", argument.c_str());
        printUsage(argv[0]);
        return 2;
    }

    App app{Root()};
    http::Server server(address, [&app](const http::Request& request, http::Response& response) {
        app.handle(request, response);
    });

    std::string error;
    if (!server.start(error)) {
        logf("启动失败: %s", error.c_str());
        return 1;
    }
    logf("MagicPower 发热自检已启动: http://%s", address.c_str());
    server.run();
    return 0;
}
