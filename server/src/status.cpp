#include "status.hpp"

#include <algorithm>
#include <optional>

namespace {

// 一组 CpuTimes 差值 → 使用率；total <= 0（没有增量）时返回 false。
bool usageFromDelta(const CpuTimes& before, const CpuTimes& after, double seconds,
                    double& usedPercent, double& usedCores, double& totalCores,
                    double& kernelPercent) {
    int64_t delta[8] = {0};
    int64_t total = 0;
    for (int i = 0; i < 8; ++i) {
        delta[i] = after.v[i] - before.v[i];
        total += delta[i];
    }
    const int64_t idle = delta[3] + delta[4];          // idle + iowait
    const int64_t used = total - idle;
    // 与发热自检页保持同一个口径（Go 原版就是这三项）。
    const int64_t kernel = delta[2] + delta[6] + delta[7];

    if (total <= 0 || seconds <= 0) {
        usedPercent = usedCores = totalCores = kernelPercent = 0;
        return false;
    }
    const double ticks = static_cast<double>(clockTicks());
    totalCores = static_cast<double>(total) / (seconds * ticks);
    usedCores = static_cast<double>(used) / (seconds * ticks);
    usedPercent = static_cast<double>(used) / static_cast<double>(total) * 100.0;
    kernelPercent = used > 0 ? static_cast<double>(kernel) / static_cast<double>(used) * 100.0 : 0;
    return true;
}

}  // namespace

CpuStatus computeCpuStatus(const CpuSample& before, const CpuSample& after, double seconds) {
    CpuStatus status;
    status.available = true;
    usageFromDelta(before.total, after.total, seconds, status.usedPercent, status.usedCores,
                   status.totalCores, status.kernelPercent);

    const size_t cores = std::min(before.cores.size(), after.cores.size());
    status.cores.reserve(cores);
    for (size_t i = 0; i < cores; ++i) {
        CoreUsage usage;
        usage.id = static_cast<int>(i);
        double usedCores = 0;
        double totalCores = 0;
        double kernelPercent = 0;
        usageFromDelta(before.cores[i], after.cores[i], seconds, usage.usedPercent, usedCores,
                       totalCores, kernelPercent);
        status.cores.push_back(usage);
    }
    return status;
}

CpuStatusSampler::CpuStatusSampler(Root root, std::chrono::milliseconds interval)
    : root_(std::move(root)), interval_(interval) {}

CpuStatusSampler::~CpuStatusSampler() {
    {
        std::lock_guard<std::mutex> lock(waitMutex_);
        stopping_ = true;
    }
    waitCv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void CpuStatusSampler::start() {
    if (thread_.joinable()) return;
    thread_ = std::thread([this] { loop(); });
}

CpuStatus CpuStatusSampler::latest() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return latest_;
}

void CpuStatusSampler::loop() {
    std::optional<CpuSample> previous = readCpuSample(root_);
    auto previousAt = std::chrono::steady_clock::now();

    for (;;) {
        {
            std::unique_lock<std::mutex> lock(waitMutex_);
            if (waitCv_.wait_for(lock, interval_, [this] { return stopping_; })) return;
        }

        std::optional<CpuSample> current = readCpuSample(root_);
        auto now = std::chrono::steady_clock::now();
        if (!previous || !current) {
            // 读失败（文件被删除或权限变化）时重新建立基线。
            previous = current;
            previousAt = now;
            continue;
        }

        double seconds = std::chrono::duration<double>(now - previousAt).count();
        CpuStatus status = computeCpuStatus(*previous, *current, seconds);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // 每核保留最近 5 个 1 秒窗口的占用。核数变化（极罕见）时自然重建。
            for (size_t i = 0; i < status.cores.size(); ++i) {
                std::vector<double>& history = status.cores[i].usedHistory;
                if (i < latest_.cores.size()) history = latest_.cores[i].usedHistory;
                history.push_back(status.cores[i].usedPercent);
                if (history.size() > kCoreHistorySeconds) history.erase(history.begin());
            }
            latest_ = std::move(status);
        }
        previous = current;
        previousAt = now;
    }
}
