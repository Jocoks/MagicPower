#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "paths.hpp"
#include "procfs.hpp"

// 系统状态页每核柱状图保留的秒数：5 根柱，每根一秒。
inline constexpr size_t kCoreHistorySeconds = 5;

// 系统状态页用的 CPU 占用：整机 + 每个核，不做进程级统计。
struct CoreUsage {
    int id = 0;
    double usedPercent = 0;
    // 最近 kCoreHistorySeconds 秒的占用（旧 → 新），不足时长度更小。
    std::vector<double> usedHistory;
};

struct CpuStatus {
    bool available = false;
    double usedPercent = 0;
    double usedCores = 0;
    double totalCores = 0;
    double kernelPercent = 0;
    std::vector<CoreUsage> cores;
};

// 用两次 /proc/stat 的差值算占用。seconds 是两次采样的真实间隔。
CpuStatus computeCpuStatus(const CpuSample& before, const CpuSample& after, double seconds);

// 后台每秒读一次 /proc/stat，接口直接取最近一次结果。
//
// 为什么不按请求现算：现算要么阻塞一个采样窗口，要么得跨请求保存上一次读数，
// 结果会随浏览器刷新节奏漂移。独立采样线程只有一次 open/read，代价可以忽略，
// 而且首页 2 秒轮询拿到的始终是同一口径的 1 秒窗口数据。
class CpuStatusSampler {
  public:
    explicit CpuStatusSampler(Root root,
                              std::chrono::milliseconds interval = std::chrono::milliseconds(1000));
    ~CpuStatusSampler();

    CpuStatusSampler(const CpuStatusSampler&) = delete;
    CpuStatusSampler& operator=(const CpuStatusSampler&) = delete;

    void start();
    CpuStatus latest() const;

  private:
    void loop();

    Root root_;
    const std::chrono::milliseconds interval_;

    mutable std::mutex mutex_;
    CpuStatus latest_;

    std::mutex waitMutex_;
    std::condition_variable waitCv_;
    bool stopping_ = false;
    std::thread thread_;
};
