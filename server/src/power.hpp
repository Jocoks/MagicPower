#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "paths.hpp"
#include "procfs.hpp"

// 充电功率点：电压 × 电流（瓦）。
struct PowerPoint {
    int64_t timeMs = 0;
    double watts = 0;
};

// 充电功率记录：服务运行期间每 3 秒采一次电池电压/电流，存内存并落盘到
// /data/local/tmp/magicpower-charge-power.tsv。插拔、服务重启后能接着上一次会话。
class ChargePowerRecorder {
  public:
    explicit ChargePowerRecorder(Root root,
                                 std::chrono::seconds interval = std::chrono::seconds(3));
    ~ChargePowerRecorder();

    ChargePowerRecorder(const ChargePowerRecorder&) = delete;
    ChargePowerRecorder& operator=(const ChargePowerRecorder&) = delete;

    void start();
    std::vector<PowerPoint> latest() const;

    // 采样一次（测试可直接调用）：只在充电时记录，间隔不足或超过会话间隔时按规则处理。
    void observe(const Battery& battery, const BatteryExtras& extras, int64_t nowMs);

  private:
    void loop();
    void loadLocked();
    void writeLocked() const;
    void appendLocked(const PowerPoint& point) const;

    Root root_;
    const std::chrono::seconds interval_;

    mutable std::mutex mutex_;
    std::vector<PowerPoint> points_;

    std::mutex waitMutex_;
    std::condition_variable waitCv_;
    bool stopping_ = false;
    std::thread thread_;
};
