#include "power.hpp"

#include <cstdio>
#include <cstdlib>
#include <ctime>

#include "procfs.hpp"
#include "strutil.hpp"

namespace {

constexpr const char* kPowerFile = "/data/local/tmp/magicpower-charge-power.tsv";
// 距上一个点超过 10 分钟视为新的一次充电（服务重启/拔插后重新开始）。
constexpr int64_t kSessionGapMs = 10LL * 60 * 1000;
constexpr size_t kMaxPoints = 3600;  // 3 秒一个，最多 3 小时

int64_t nowMilliseconds() {
    struct timespec now {};
    ::clock_gettime(CLOCK_REALTIME, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

}  // namespace

ChargePowerRecorder::ChargePowerRecorder(Root root, std::chrono::seconds interval)
    : root_(std::move(root)), interval_(interval) {
    std::lock_guard<std::mutex> lock(mutex_);
    loadLocked();
}

ChargePowerRecorder::~ChargePowerRecorder() {
    {
        std::lock_guard<std::mutex> lock(waitMutex_);
        stopping_ = true;
    }
    waitCv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void ChargePowerRecorder::start() {
    if (thread_.joinable()) return;
    thread_ = std::thread([this] { loop(); });
}

std::vector<PowerPoint> ChargePowerRecorder::latest() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return points_;
}

void ChargePowerRecorder::loadLocked() {
    points_.clear();
    std::string content;
    if (!readWholeFile(root_.file(kPowerFile), content)) return;

    for (const std::string& line : strutil::splitChar(content, '\n')) {
        std::vector<std::string> fields = strutil::splitWhitespace(line);
        if (fields.size() < 2) continue;
        auto timeMs = strutil::parseInt64(fields[0]);
        if (!timeMs) continue;
        const double watts = std::strtod(fields[1].c_str(), nullptr);
        if (*timeMs <= 0 || watts <= 0) continue;
        points_.push_back(PowerPoint{*timeMs, watts});
    }
    if (points_.size() > kMaxPoints) {
        points_.erase(points_.begin(), points_.begin() + (points_.size() - kMaxPoints));
    }
}

void ChargePowerRecorder::writeLocked() const {
    const std::string path = root_.file(kPowerFile);
    FILE* file = std::fopen(path.c_str(), "w");
    if (file == nullptr) return;
    for (const PowerPoint& point : points_) {
        std::fprintf(file, "%lld\t%.3f\n", static_cast<long long>(point.timeMs), point.watts);
    }
    std::fclose(file);
}

void ChargePowerRecorder::appendLocked(const PowerPoint& point) const {
    const std::string path = root_.file(kPowerFile);
    FILE* file = std::fopen(path.c_str(), "a");
    if (file == nullptr) return;
    std::fprintf(file, "%lld\t%.3f\n", static_cast<long long>(point.timeMs), point.watts);
    std::fclose(file);
}

void ChargePowerRecorder::observe(const Battery& battery, const BatteryExtras& extras,
                                  int64_t nowMs) {
    if (!battery.charging || extras.voltageMilliVolts <= 0) return;

    const double volts = static_cast<double>(extras.voltageMilliVolts) / 1000.0;
    const int64_t current = battery.current < 0 ? -battery.current : battery.current;
    const double amps = static_cast<double>(current) / 1000.0;
    const double watts = volts * amps;
    if (watts <= 0) return;

    std::lock_guard<std::mutex> lock(mutex_);
    const int64_t previous = points_.empty() ? 0 : points_.back().timeMs;
    const int64_t intervalMs = static_cast<int64_t>(interval_.count()) * 1000;

    if (points_.empty() || nowMs - previous > kSessionGapMs) {
        // 新的一次充电：清空旧会话。
        points_.clear();
        writeLocked();
    } else if (nowMs - previous < intervalMs) {
        return;
    }

    points_.push_back(PowerPoint{nowMs, watts});
    appendLocked(points_.back());
    if (points_.size() > kMaxPoints) {
        points_.erase(points_.begin(), points_.begin() + (points_.size() - kMaxPoints));
        writeLocked();
    }
}

namespace {

// 只读采样需要的三个节点（status / current_now / voltage_now），
// 不走完整的 readBattery + readBatteryExtras，避免每 3 秒读十来个文件。
bool readChargingSample(const Root& root, Battery& battery, BatteryExtras& extras) {
    const std::string dir = "/sys/class/power_supply/battery";
    battery.status = readTrim(root.file(dir + "/status"));
    battery.charging = battery.status == "Charging" || battery.status == "Full";
    if (!battery.charging) return false;

    auto current = strutil::parseInt64(readTrim(root.file(dir + "/current_now")));
    auto voltage = strutil::parseInt64(readTrim(root.file(dir + "/voltage_now")));
    if (!current || !voltage || *voltage <= 0) return false;

    battery.current = static_cast<int>(*current);
    extras.voltageMilliVolts = static_cast<int>(*voltage / 1000);
    return true;
}

}  // namespace

void ChargePowerRecorder::loop() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lock(waitMutex_);
            if (waitCv_.wait_for(lock, interval_, [this] { return stopping_; })) return;
        }
        Battery battery;
        BatteryExtras extras;
        if (!readChargingSample(root_, battery, extras)) continue;
        observe(battery, extras, nowMilliseconds());
    }
}
