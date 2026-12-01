#include "procs.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <thread>

#include "procfs.hpp"
#include "strutil.hpp"

namespace {

// 「停掉会直接影响使用」的预装包：桌面、系统界面、电话、管家。
// 输入法按包名里的 inputmethod 判断，避免换一款输入法就漏。
const std::unordered_set<std::string>& highRiskPackages() {
    static const std::unordered_set<std::string> packages = {
        "com.android.systemui",
        "com.android.settings",
        "com.android.phone",
        "com.hihonor.android.launcher",
        "com.hihonor.hnofficelauncher",
        "com.hihonor.systemmanager",
    };
    return packages;
}

constexpr size_t kMaxCommandOutput = 8 * 1024 * 1024;

}  // namespace

bool runCommand(const std::vector<std::string>& argv, int timeoutMs, std::string& output) {
    if (argv.empty()) return false;

    int pipeFds[2];
    if (::pipe2(pipeFds, O_CLOEXEC) != 0) return false;

    std::vector<char*> execArgv;
    execArgv.reserve(argv.size() + 1);
    for (const std::string& arg : argv) execArgv.push_back(const_cast<char*>(arg.c_str()));
    execArgv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(pipeFds[0]);
        ::close(pipeFds[1]);
        return false;
    }

    if (pid == 0) {
        // 子进程：只调用 async-signal-safe 的函数，避免多线程 fork 后死锁。
        ::dup2(pipeFds[1], STDOUT_FILENO);
        int devNull = ::open("/dev/null", O_RDWR);
        if (devNull >= 0) {
            ::dup2(devNull, STDIN_FILENO);
            ::dup2(devNull, STDERR_FILENO);
            if (devNull > STDERR_FILENO) ::close(devNull);
        }
        ::close(pipeFds[0]);
        ::close(pipeFds[1]);
        ::execv(execArgv[0], execArgv.data());
        ::_exit(127);
    }

    ::close(pipeFds[1]);
    output.clear();

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool timedOut = false;
    char buffer[4096];
    for (;;) {
        int remaining = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                             deadline - std::chrono::steady_clock::now())
                                             .count());
        if (remaining <= 0) {
            timedOut = true;
            break;
        }

        struct pollfd pfd {};
        pfd.fd = pipeFds[0];
        pfd.events = POLLIN;
        int ready = ::poll(&pfd, 1, remaining);
        if (ready == 0) {
            timedOut = true;
            break;
        }
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        ssize_t n = ::read(pipeFds[0], buffer, sizeof buffer);
        if (n > 0) {
            output.append(buffer, static_cast<size_t>(n));
            if (output.size() > kMaxCommandOutput) break;
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    ::close(pipeFds[0]);

    if (timedOut) ::kill(pid, SIGKILL);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (timedOut) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

std::string pkgOf(const std::string& name) {
    size_t colon = name.find(':');
    if (colon != std::string::npos && colon > 0) return name.substr(0, colon);
    return name;
}

std::string riskOf(const std::string& pkg) {
    if (highRiskPackages().count(pkg) > 0) return "high";
    if (pkg.find("inputmethod") != std::string::npos) return "high";
    return "";
}

std::unordered_set<std::string> parsePmOutput(const std::string& output) {
    std::unordered_set<std::string> packages;
    for (std::string line : strutil::splitChar(output, '\n')) {
        line = strutil::trim(line);
        if (strutil::startsWith(line, "package:")) packages.insert(line.substr(8));
    }
    return packages;
}

std::vector<UserProc> listUserProcs(const Root& root, int windowMs,
                                    const std::function<SystemPackages()>& resolveSystemPackages,
                                    int selfPid) {
    std::unordered_map<int, ProcTimes> before = snapshot(root);
    std::this_thread::sleep_for(std::chrono::milliseconds(windowMs));
    std::unordered_map<int, ProcTimes> after = snapshot(root);

    const SystemPackages systemPackages = resolveSystemPackages();

    const double windowSec = static_cast<double>(windowMs) / 1000.0;
    const double denominator = windowSec * static_cast<double>(clockTicks());

    std::vector<UserProc> out;
    out.reserve(after.size());
    for (const auto& [pid, latest] : after) {
        std::optional<std::pair<int, int>> status = readUidAndThreads(root, pid);
        if (!status) continue;
        if (status->first < 10000 || pid == selfPid) continue;

        UserProc process;
        process.pid = pid;
        process.uid = status->first;
        process.name = procLabel(root, pid);
        process.rssMb = readRssMb(root, pid);
        process.threads = status->second;

        const std::string pkg = pkgOf(process.name);
        process.system = systemPackages.valid && systemPackages.packages.count(pkg) > 0;
        process.risk = riskOf(pkg);

        auto it = before.find(pid);
        if (it != before.end()) {
            int64_t du = latest.utime - it->second.utime;
            int64_t ds = latest.stime - it->second.stime;
            if (du >= 0 && ds >= 0) {
                process.cpu =
                    static_cast<double>(du + ds) / denominator * 100.0;
            }
        }
        out.push_back(std::move(process));
    }

    std::sort(out.begin(), out.end(), [](const UserProc& a, const UserProc& b) {
        if (a.cpu != b.cpu) return a.cpu > b.cpu;
        if (a.rssMb != b.rssMb) return a.rssMb > b.rssMb;
        return a.pid < b.pid;  // 并列时按 PID，保证输出稳定
    });
    return out;
}
