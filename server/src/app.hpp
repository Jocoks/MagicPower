#pragma once

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>

#include "charge.hpp"
#include "http.hpp"
#include "paths.hpp"
#include "power.hpp"
#include "procs.hpp"
#include "report.hpp"
#include "screen.hpp"
#include "status.hpp"
#include "usage.hpp"

// App 保存所有可变状态并实现四个接口的路由。
//
// 状态全部带互斥量：HTTP 层是每连接一个线程，两个页面同时刷新会让
// 采样互相污染、令牌互相覆盖，必须和 Go 版本一样串行化。
class App {
  public:
    explicit App(Root root);

    void handle(const http::Request& request, http::Response& response);

    const Root& root() const { return root_; }
    int selfPid() const { return selfPid_; }

  private:
    void handleCheck(const http::Request& request, http::Response& response);
    void handleStatus(const http::Request& request, http::Response& response);
    void handleUsage(const http::Request& request, http::Response& response);
    void handleStop(const http::Request& request, http::Response& response);
    void handleProcs(const http::Request& request, http::Response& response);
    void handleProcStop(const http::Request& request, http::Response& response);
    void handleStatic(const http::Request& request, http::Response& response);

    // `pm list packages -s` 的结果缓存 5 分钟；失败时沿用上一次的结果。
    SystemPackages systemPackages();

    // 屏幕亮度和系统统计的屏幕功耗：查系统管家 provider 要起一个 app_process，
    // 所以缓存 60 秒，不是每次轮询都查。
    ScreenStatus screenStatus();

    // 掉电曲线：系统 BatteryStats 历史，解析一次要读几 MB 输出，缓存 60 秒。
    std::vector<LevelPoint> dischargeCurve();

    Root root_;

    // 首页状态栏的 CPU 占用：后台每秒采样，请求只读最近一次结果。
    CpuStatusSampler cpuSampler_;

    const int selfPid_;
    const std::chrono::steady_clock::time_point startAt_;

    // 采样串行化：窗口内两个采样同时跑会互相污染 CPU 读数。
    std::mutex analyzeMutex_;

    // 启动时随机生成，只随检查结果下发，用于挡住任意网页向 127.0.0.1 发 POST。
    const std::string stopToken_;

    std::mutex reportMutex_;
    std::optional<Report> lastReport_;
    std::chrono::steady_clock::time_point lastReportAt_{};

    std::mutex procMutex_;
    std::string procToken_;
    std::unordered_set<int> procPids_;
    std::chrono::steady_clock::time_point procAt_{};

    std::mutex sysPkgMutex_;
    bool sysPkgValid_ = false;
    std::unordered_set<std::string> sysPkgSet_;
    std::chrono::steady_clock::time_point sysPkgAt_{};

    std::mutex screenMutex_;
    bool screenValid_ = false;
    ScreenStatus screenCache_;
    std::chrono::steady_clock::time_point screenAt_{};

    std::mutex chargeMutex_;
    bool chargeValid_ = false;
    std::vector<LevelPoint> dischargePoints_;
    std::chrono::steady_clock::time_point chargeAt_{};

    // 「手机使用数据」要起三个 app_process 读系统管家 provider，缓存 5 分钟。
    std::mutex usageMutex_;
    bool usageValid_ = false;
    std::string usageJson_;
    std::chrono::steady_clock::time_point usageAt_{};

    // 充电时每 30 秒记录一次功率（电压 × 电流）。
    ChargePowerRecorder powerRecorder_;
};
