#pragma once

#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

#include "paths.hpp"

// 「运行中的应用」列表的一行。
struct UserProc {
    int pid = 0;
    int uid = 0;
    std::string name;
    double cpu = 0;
    double rssMb = 0;
    int threads = 0;
    // System 表示该进程的包是预装系统应用（pm list packages -s）。
    bool system = false;
    // Risk 是停止风险：high 表示停掉会直接影响使用（桌面、系统界面、输入法…）。
    std::string risk;
};

// 预装系统包集合；valid 为 false 表示还没成功查询过。
struct SystemPackages {
    std::unordered_set<std::string> packages;
    bool valid = false;
};

// 在采样窗口内列出所有 uid >= 10000 的进程，按 CPU 降序（同 CPU 再按内存、
// 再按 PID，保证顺序确定）。
//
// resolveSystemPackages 在采样窗口结束之后才调用：pm 命令本身也要花 CPU，
// 放在窗口内会把它算进进程占用里（Go 版本的顺序也是如此）。
std::vector<UserProc> listUserProcs(const Root& root, int windowMs,
                                    const std::function<SystemPackages()>& resolveSystemPackages,
                                    int selfPid);

// 把 "com.foo:service"、"/system/bin/sh" 这类进程名取成包名候选。
std::string pkgOf(const std::string& name);

// 判断停止风险：桌面、系统界面、电话、管家、输入法为 high。
std::string riskOf(const std::string& pkg);

// 解析 `pm list packages -s` 的输出（每行 package:<name>）。
std::unordered_set<std::string> parsePmOutput(const std::string& output);

// 执行一个命令并收集 stdout；超时（毫秒）后 SIGKILL。
// 返回 true 表示进程正常退出（退出码 0）。
bool runCommand(const std::vector<std::string>& argv, int timeoutMs, std::string& output);
