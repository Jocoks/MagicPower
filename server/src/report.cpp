#include "report.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <ctime>

#include "json.hpp"

namespace {

constexpr const char* kSeparatorLine =
    "================================================================";

std::string formatTime(const char* pattern) {
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    char buffer[64];
    std::strftime(buffer, sizeof buffer, pattern, &tm);
    return buffer;
}

std::string formatString(const char* format, ...) __attribute__((format(printf, 1, 2)));

std::string formatString(const char* format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof buffer, format, args);
    va_end(args);
    return buffer;
}

void appendLine(std::string& out, const char* format, ...) __attribute__((format(printf, 2, 3)));

void appendLine(std::string& out, const char* format, ...) {
    char buffer[4096];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof buffer, format, args);
    va_end(args);
    out += buffer;
    out.push_back('\n');
}

void writeSensor(std::string& out, const Sensor& sensor) {
    out += "{\"type\":";
    json::writeString(out, sensor.type);
    out += ",\"temperature\":";
    json::writeNumber(out, sensor.temperature);
    out += "}";
}

}  // namespace

std::vector<ProcUsage> collectTop(const Root& root,
                                  const std::unordered_map<int, ProcTimes>& before,
                                  const std::unordered_map<int, ProcTimes>& after,
                                  int windowSec) {
    struct Row {
        int pid = 0;
        int64_t delta = 0;
        int64_t kernel = 0;
        int ppid = 0;
    };

    std::vector<Row> rows;
    rows.reserve(after.size());
    for (const auto& [pid, latest] : after) {
        auto it = before.find(pid);
        if (it == before.end()) continue;  // 窗口内新起的进程没有完整窗口的计数，跳过

        int64_t du = latest.utime - it->second.utime;
        int64_t ds = latest.stime - it->second.stime;
        if (du < 0 || ds < 0) continue;  // 进程重启导致计数归零
        int64_t total = du + ds;
        if (total <= 0) continue;

        rows.push_back(Row{pid, total, ds, latest.ppid});
    }

    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.delta != b.delta) return a.delta > b.delta;
        return a.pid < b.pid;
    });
    if (rows.size() > 5) rows.resize(5);

    const double denominator = static_cast<double>(windowSec) * static_cast<double>(clockTicks());
    std::vector<ProcUsage> out;
    out.reserve(rows.size());
    for (const Row& row : rows) {
        ProcUsage usage;
        usage.pid = row.pid;
        usage.cpuPercent = static_cast<double>(row.delta) / denominator * 100.0;
        usage.kernelPercent = static_cast<int>(static_cast<double>(row.kernel) /
                                               static_cast<double>(row.delta) * 100.0);
        usage.ppid = row.ppid;
        usage.name = procName(root, row.pid);
        out.push_back(std::move(usage));
    }
    return out;
}

Report buildReport(const Root& root, int windowSec, int selfPid, int uptimeSec) {
    Report report;
    report.generatedAt = formatTime("%Y-%m-%d %H:%M:%S");
    report.windowSec = windowSec;
    report.service.pid = selfPid;
    report.service.root = ::geteuid() == 0;
    report.service.uptimeSec = uptimeSec;

    report.battery = readBattery(root);

    std::vector<Sensor> all = readSensors(root);
    if (all.size() > 3) all.resize(3);
    report.sensors = all;
    if (!all.empty()) {
        report.hasMaxSensor = true;
        report.maxSensor = all.front();
    }

    std::optional<CpuTimes> firstCpu = readCpuStat(root);
    std::unordered_map<int, ProcTimes> firstSnapshot = snapshot(root);

    ::sleep(static_cast<unsigned>(windowSec));

    std::optional<CpuTimes> secondCpu = readCpuStat(root);
    std::unordered_map<int, ProcTimes> secondSnapshot = snapshot(root);

    if (firstCpu && secondCpu) {
        int64_t delta[8] = {0};
        int64_t total = 0;
        for (int i = 0; i < 8; ++i) {
            delta[i] = secondCpu->v[i] - firstCpu->v[i];
            total += delta[i];
        }
        int64_t idle = delta[3] + delta[4];        // idle + iowait
        int64_t kernel = delta[2] + delta[6] + delta[7];  // system + irq + softirq
        int64_t used = total - idle;

        if (total > 0) {
            const double denominator =
                static_cast<double>(windowSec) * static_cast<double>(clockTicks());
            report.cpu.totalCores = static_cast<double>(total) / denominator;
            report.cpu.usedCores = static_cast<double>(used) / denominator;
            report.cpu.usedPercent = static_cast<double>(used) / static_cast<double>(total) * 100.0;
        }
        if (used > 0) {
            report.cpu.kernelPercent =
                static_cast<double>(kernel) / static_cast<double>(used) * 100.0;
        }
    }

    report.top = collectTop(root, firstSnapshot, secondSnapshot, windowSec);
    report.findings = judge(report);
    report.log = renderLog(report);
    return report;
}

std::vector<Finding> judge(const Report& report) {
    std::vector<Finding> findings;

    for (const ProcUsage& process : report.top) {
        if (process.cpuPercent < kCpuHeavyPercent) continue;

        const bool kernelHeavy = process.kernelPercent >= static_cast<int>(kKernelRatioMin);
        if (kernelHeavy && process.ppid == 1) {
            Finding finding;
            finding.level = "danger";
            finding.pid = process.pid;
            finding.title = formatString("PID %d 单核 %.1f%% + 内核态 %d%% + 孤儿进程", process.pid,
                                         process.cpuPercent, process.kernelPercent);
            finding.detail =
                "原父进程已退出（PPid=1），疑似卡在 syscall 自旋空转。这类进程在耗电排行里看不出来，"
                "但会持续吃满一个核。";
            finding.action = formatString("核实后处置：kill -9 %d", process.pid);
            findings.push_back(std::move(finding));
        } else if (kernelHeavy) {
            Finding finding;
            finding.level = "warn";
            finding.pid = process.pid;
            finding.title = formatString("PID %d 单核 %.1f%% + 内核态 %d%%", process.pid,
                                         process.cpuPercent, process.kernelPercent);
            finding.detail = formatString("父进程为 %d。疑似 syscall 自旋，先确认它是否应当常驻。",
                                          process.ppid);
            finding.action = formatString("观察确认后可 kill -9 %d", process.pid);
            findings.push_back(std::move(finding));
        } else {
            Finding finding;
            finding.level = "info";
            finding.pid = process.pid;
            finding.title = formatString("PID %d 单核 %.1f%%（内核态 %d%%）", process.pid,
                                         process.cpuPercent, process.kernelPercent);
            finding.detail = "用户态为主，一般是正常的前台计算或渲染。";
            findings.push_back(std::move(finding));
        }
    }

    if (report.hasMaxSensor && report.maxSensor.temperature >= kSensorWarnC) {
        Finding finding;
        finding.level = "warn";
        finding.title = formatString("传感器最高 %.1f℃（%s）", report.maxSensor.temperature,
                                     report.maxSensor.type.c_str());
        finding.detail =
            formatString("持续高于 %.0f℃ 会触发降频，核对上面的 Top 进程。", kSensorWarnC);
        findings.push_back(std::move(finding));
    }

    const Battery& battery = report.battery;
    if (battery.charging && battery.temperature >= kChargingInfoC) {
        Finding finding;
        finding.level = "info";
        finding.title = formatString("正在充电，电池 %.1f℃", battery.temperature);
        finding.detail = "充电升温属正常，不判为异常。";
        findings.push_back(std::move(finding));
    } else if (!battery.charging && battery.temperature >= kBatteryWarnC) {
        Finding finding;
        finding.level = "warn";
        finding.title = formatString("未充电但电池 %.1f℃", battery.temperature);
        finding.detail = formatString("高于 %.0f℃，确认是否刚结束高负载。", kBatteryWarnC);
        findings.push_back(std::move(finding));
    }

    if (findings.empty()) {
        Finding finding;
        finding.level = "ok";
        finding.title = "未发现单核独占或内核态异常进程";
        finding.detail = "当前温度与 CPU 分布都在正常范围。";
        findings.push_back(std::move(finding));
    }
    return findings;
}

std::string renderLog(const Report& report) {
    std::string out;
    out.reserve(2048);

    appendLine(out, "MagicPower 发热自检   %s   采样 %ds", report.generatedAt.c_str(),
               report.windowSec);
    if (report.service.root) {
        appendLine(out, "服务 PID %d · root 已就绪", report.service.pid);
    } else {
        appendLine(out, "服务 PID %d · 非 root，读不到其他进程，结果会漏", report.service.pid);
    }
    appendLine(out, "%s", kSeparatorLine);
    appendLine(out, "");

    appendLine(out, "【电池】");
    appendLine(out, "  温度      %.1f ℃", report.battery.temperature);
    appendLine(out, "  状态      %s   电量 %d%%", report.battery.status.c_str(),
               report.battery.capacity);
    appendLine(out, "  电流      %d %s", report.battery.current, report.battery.unit.c_str());
    appendLine(out, "");

    if (!report.sensors.empty()) {
        appendLine(out, "【温度传感器 · 最高 %d 个】", static_cast<int>(report.sensors.size()));
        for (const Sensor& sensor : report.sensors) {
            appendLine(out, "  %5.1f ℃   %s", sensor.temperature, sensor.type.c_str());
        }
    } else {
        appendLine(out, "【温度传感器】");
        appendLine(out, "  （读不到）");
    }
    appendLine(out, "");

    appendLine(out, "【全局 CPU】");
    appendLine(out, "  总占用    %.1f%%   (%.2f 核 / 共 %.0f 核)", report.cpu.usedPercent,
               report.cpu.usedCores, report.cpu.totalCores);
    appendLine(out, "  内核态    %.0f%%   ← 已用 CPU 里内核态占比", report.cpu.kernelPercent);
    appendLine(out, "");

    appendLine(out, "【CPU 占用 Top 5】");
    appendLine(out, "  PID       CPU%%     内核态   进程");
    for (const ProcUsage& process : report.top) {
        appendLine(out, "  %-9d %6.1f%%  %5d%%   %s", process.pid, process.cpuPercent,
                   process.kernelPercent, process.name.c_str());
    }
    appendLine(out, "");

    appendLine(out, "【判定】");
    for (const Finding& finding : report.findings) {
        if (finding.level == "danger" || finding.level == "warn") {
            appendLine(out, "  [!] %s", finding.title.c_str());
        } else if (finding.level == "info") {
            appendLine(out, "  [·] %s", finding.title.c_str());
        } else {
            appendLine(out, "  [ok] %s", finding.title.c_str());
        }
        if (!finding.detail.empty()) appendLine(out, "      %s", finding.detail.c_str());
        if (!finding.action.empty()) appendLine(out, "      %s", finding.action.c_str());
    }
    appendLine(out, "");
    appendLine(out, "  （只做诊断，不会自动结束任何进程）");
    return out;
}

void appendBatteryJson(std::string& out, const Battery& battery,
                       const BatteryExtras* extras) {
    out += "{\"temperature\":";
    json::writeNumber(out, battery.temperature);
    out += ",\"current\":";
    json::writeInt(out, battery.current);
    out += ",\"unit\":";
    json::writeString(out, battery.unit);
    out += ",\"status\":";
    json::writeString(out, battery.status);
    out += ",\"capacity\":";
    json::writeInt(out, battery.capacity);
    out += ",\"charging\":";
    json::writeBool(out, battery.charging);
    if (extras != nullptr) {
        out += ",\"voltage\":";
        json::writeNumber(out, static_cast<double>(extras->voltageMilliVolts) / 1000.0);
        out += ",\"power\":";
        json::writeNumber(out, extras->powerWatts);
        out += ",\"health\":";
        json::writeString(out, extras->health);
        out += ",\"technology\":";
        json::writeString(out, extras->technology);
        out += ",\"cycleCount\":";
        json::writeInt(out, extras->cycleCount);
        out += ",\"healthPercent\":";
        json::writeInt(out, extras->healthPercent);
        out += ",\"designCapacityMah\":";
        json::writeInt(out, extras->designCapacityMah);
        out += ",\"fullCapacityMah\":";
        json::writeInt(out, extras->fullCapacityMah);
        out += ",\"currentCapacityMah\":";
        json::writeInt(out, extras->currentCapacityMah);
    }
    out += "}";
}

std::string reportJson(const Report& report) {
    std::string out;
    out.reserve(2048);

    out += "{\"generatedAt\":";
    json::writeString(out, report.generatedAt);
    out += ",\"windowSec\":";
    json::writeInt(out, report.windowSec);

    out += ",\"battery\":";
    appendBatteryJson(out, report.battery);

    out += ",\"sensors\":[";
    for (size_t i = 0; i < report.sensors.size(); ++i) {
        if (i > 0) out.push_back(',');
        writeSensor(out, report.sensors[i]);
    }
    out += "]";

    out += ",\"maxSensor\":";
    if (report.hasMaxSensor) {
        writeSensor(out, report.maxSensor);
    } else {
        out += "null";
    }

    out += ",\"cpu\":{\"usedPercent\":";
    json::writeNumber(out, report.cpu.usedPercent);
    out += ",\"usedCores\":";
    json::writeNumber(out, report.cpu.usedCores);
    out += ",\"totalCores\":";
    json::writeNumber(out, report.cpu.totalCores);
    out += ",\"kernelPercent\":";
    json::writeNumber(out, report.cpu.kernelPercent);
    out += "}";

    out += ",\"top\":[";
    for (size_t i = 0; i < report.top.size(); ++i) {
        const ProcUsage& process = report.top[i];
        if (i > 0) out.push_back(',');
        out += "{\"pid\":";
        json::writeInt(out, process.pid);
        out += ",\"cpuPercent\":";
        json::writeNumber(out, process.cpuPercent);
        out += ",\"kernelPercent\":";
        json::writeInt(out, process.kernelPercent);
        out += ",\"ppid\":";
        json::writeInt(out, process.ppid);
        out += ",\"name\":";
        json::writeString(out, process.name);
        out += "}";
    }
    out += "]";

    out += ",\"findings\":[";
    for (size_t i = 0; i < report.findings.size(); ++i) {
        const Finding& finding = report.findings[i];
        if (i > 0) out.push_back(',');
        out += "{\"level\":";
        json::writeString(out, finding.level);
        if (finding.pid != 0) {
            out += ",\"pid\":";
            json::writeInt(out, finding.pid);
        }
        out += ",\"title\":";
        json::writeString(out, finding.title);
        out += ",\"detail\":";
        json::writeString(out, finding.detail);
        if (!finding.action.empty()) {
            out += ",\"action\":";
            json::writeString(out, finding.action);
        }
        out += "}";
    }
    out += "]";

    out += ",\"log\":";
    json::writeString(out, report.log);
    out += ",\"stopToken\":";
    json::writeString(out, report.stopToken);
    out += ",\"service\":{\"pid\":";
    json::writeInt(out, report.service.pid);
    out += ",\"root\":";
    json::writeBool(out, report.service.root);
    out += ",\"uptimeSec\":";
    json::writeInt(out, report.service.uptimeSec);
    out += "}}";
    return out;
}
