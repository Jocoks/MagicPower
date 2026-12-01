#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <utility>

#include "paths.hpp"
#include "report.hpp"

// 检查结果的有效期：过期的报告不再允许停止进程。
constexpr std::chrono::minutes kReportTTL{5};

// 任何情况下都不允许停止的系统关键进程（按 comm / 包名匹配）。
// 即使调用方显式要求 force，这些也会被拒绝。
bool isCritical(const Root& root, int pid, int selfPid);

// 返回不允许停止的原因；空字符串表示允许。
//
// 判定分两层：
//   1. uid >= 10000 是普通用户应用，直接放行（Android 应用进程的 exe 也是
//      /system/bin/app_process，只看路径会把微信这类普通应用误判成系统进程）；
//   2. uid < 10000 是系统服务或 root 进程，只有负载指向 /data 等用户空间才放行
//      （用户自己用 root 跑的脚本），否则一律拒绝。
std::string protectReason(const Root& root, int pid, int selfPid);

// 停止接口的"名单"校验：PID 必须出现在最近一次检查里且判定为 danger / warn。
struct StopAllowance {
    bool allowed = false;
    std::string reason;
};

StopAllowance stopAllowed(const std::optional<Report>& report,
                          std::chrono::steady_clock::time_point reportAt,
                          std::chrono::steady_clock::time_point now, int pid);

// 先 SIGTERM 让进程自己收拾，2 秒后仍在则 SIGKILL。
// mode == "pause" 时只发 SIGSTOP。返回 {给用户的消息, 是否成功}。
std::pair<std::string, bool> stopProcess(const Root& root, int pid, const std::string& mode);
