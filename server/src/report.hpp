#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include "paths.hpp"
#include "procfs.hpp"

// 阈值与 tools/thermal-check.sh 保持一致。
constexpr double kCpuHeavyPercent = 80.0;  // 单核满载阈值（单核 100%）
constexpr double kKernelRatioMin = 50.0;   // 内核态占比阈值
constexpr double kSensorWarnC = 75.0;      // 传感器告警阈值
constexpr double kBatteryWarnC = 45.0;     // 未充电时的电池告警阈值
constexpr double kChargingInfoC = 40.0;    // 充电时只做提示

struct CPUTotal {
    double usedPercent = 0;
    double usedCores = 0;
    double totalCores = 0;
    double kernelPercent = 0;
};

struct ProcUsage {
    int pid = 0;
    double cpuPercent = 0;
    int kernelPercent = 0;
    int ppid = 0;
    std::string name;
};

struct Finding {
    std::string level;  // danger | warn | info | ok
    int pid = 0;
    std::string title;
    std::string detail;
    std::string action;
};

// 检查服务自身状态，让页面能显示它是否以 root 运行。
struct Service {
    int pid = 0;
    bool root = false;
    int uptimeSec = 0;
};

struct Report {
    std::string generatedAt;
    int windowSec = 0;
    Battery battery;
    std::vector<Sensor> sensors;
    bool hasMaxSensor = false;  // Go 用指针表示，nil 时 JSON 输出 null
    Sensor maxSensor;
    CPUTotal cpu;
    std::vector<ProcUsage> top;
    std::vector<Finding> findings;
    std::string log;
    std::string stopToken;  // 只在 /api/check 的响应里填入
    Service service;
};

// 取采样窗口内 CPU 时间增量最大的 5 个进程，换算成"单核百分比"。
// 同分时按 PID 升序，保证同样的输入总得到同样的顺序（Go 版本的并列顺序是随机的）。
std::vector<ProcUsage> collectTop(const Root& root,
                                  const std::unordered_map<int, ProcTimes>& before,
                                  const std::unordered_map<int, ProcTimes>& after,
                                  int windowSec);

// 完整采样一次：读电池/温度 → 采样 windowSec 秒 → 计算 CPU → 判定 → 生成文本日志。
Report buildReport(const Root& root, int windowSec, int selfPid, int uptimeSec);

std::vector<Finding> judge(const Report& report);

// 生成可直接粘贴的纯文本报告，格式与 tools/thermal-check.sh 对齐。
std::string renderLog(const Report& report);

// 把 Battery 写成 JSON 对象（/api/check 与 /api/status 共用同一份基础字段与顺序）。
// extras 非空时在基础字段后追加电压、功率、健康度等（只有系统状态页需要）。
void appendBatteryJson(std::string& out, const Battery& battery,
                       const BatteryExtras* extras = nullptr);

// 序列化成 /api/check 的响应体（不含结尾换行，调用方按 Go 的 Encoder 行为补 '\n'）。
std::string reportJson(const Report& report);
