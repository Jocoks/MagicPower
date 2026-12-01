#include "stop.hpp"

#include <cerrno>
#include <csignal>
#include <cstring>
#include <sys/stat.h>
#include <thread>
#include <unordered_set>

#include "procfs.hpp"
#include "strutil.hpp"

namespace {

// 停止进程时按 comm / 包名匹配的关键进程名单。
const std::unordered_set<std::string>& criticalProcessNames() {
    static const std::unordered_set<std::string> names = {
        "init",     "system_server", "zygote",     "zygote64",  "surfaceflinger",
        "servicemanager", "vold",    "netd",       "installd",  "keystore2",
        "audioserver",    "media",   "thermald",   "hostapd",
    };
    return names;
}

bool procExists(const Root& root, int pid) {
    struct stat info {};
    return ::stat(root.file("/proc/" + std::to_string(pid)).c_str(), &info) == 0;
}

}  // namespace

bool isCritical(const Root& root, int pid, int selfPid) {
    if (pid <= 1 || pid == selfPid) return true;

    std::string comm = strutil::trim(readTrim(root.file("/proc/" + std::to_string(pid) + "/comm")));
    if (criticalProcessNames().count(comm) > 0) return true;

    std::string cmdline;
    if (readWholeFile(root.file("/proc/" + std::to_string(pid) + "/cmdline"), cmdline)) {
        for (const char* name : {"com.android.systemui", "com.hihonor.systemmanager"}) {
            if (cmdline.find(name) != std::string::npos) return true;
        }
    }
    return false;
}

std::string protectReason(const Root& root, int pid, int selfPid) {
    if (pid <= 1) return "非法 PID";
    if (pid == selfPid) return "是本服务自身";

    std::optional<int> uid = readUid(root, pid);
    if (!uid) return "进程已不存在";
    if (*uid >= 10000) return "";
    if (hasUserPayload(root, pid)) return "";

    return "是系统进程（uid=" + std::to_string(*uid) + "，可执行文件和命令行都在系统分区）";
}

StopAllowance stopAllowed(const std::optional<Report>& report,
                          std::chrono::steady_clock::time_point reportAt,
                          std::chrono::steady_clock::time_point now, int pid) {
    if (!report) return StopAllowance{false, "还没有检查结果，请先运行检查"};
    if (now - reportAt > kReportTTL) {
        return StopAllowance{false, "检查结果已过期，请重新检查后再停止"};
    }
    for (const Finding& finding : report->findings) {
        if (finding.pid != pid) continue;
        if (finding.level == "danger" || finding.level == "warn") {
            return StopAllowance{true, ""};
        }
        return StopAllowance{false, "该进程当前判定为「" + finding.level + "」，不提供停止"};
    }
    return StopAllowance{false, "该 PID 不在最近一次检查的可疑名单里"};
}

std::pair<std::string, bool> stopProcess(const Root& root, int pid, const std::string& mode) {
    if (mode == "pause") {
        if (::kill(pid, SIGSTOP) != 0) {
            return {"暂停失败：" + std::string(std::strerror(errno)), false};
        }
        return {"已暂停（SIGSTOP，可用 SIGCONT 恢复）", true};
    }

    (void)::kill(pid, SIGTERM);
    for (int i = 0; i < 20; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!procExists(root, pid)) return {"已结束（SIGTERM）", true};
    }

    if (::kill(pid, SIGKILL) != 0) {
        return {"SIGKILL 失败：" + std::string(std::strerror(errno)), false};
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    if (procExists(root, pid)) return {"已发 SIGKILL，但进程仍存在", false};
    return {"SIGTERM 无效，已用 SIGKILL 结束", true};
}
