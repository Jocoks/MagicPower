#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "paths.hpp"

// 本模块只负责"把 /proc 与 /sys 读成结构体"，不含任何判定逻辑。
// 所有函数都以 Root 为前缀，测试时可替换成伪造目录树。

// /sys/class/power_supply/battery
struct Battery {
    double temperature = 0;  // 摄氏度
    int current = 0;         // 毫安
    std::string unit = "mA";
    std::string status;      // Charging / Discharging / Full ...
    int capacity = 0;        // 电量百分比
    bool charging = false;
};

struct Sensor {
    std::string type;
    double temperature = 0;  // 摄氏度
};

// 电池节点里除"电量/温度/电流"之外的补充信息（系统状态页用）。
struct BatteryExtras {
    int voltageMilliVolts = 0;
    double powerWatts = 0;       // 电压 × 电流绝对值
    std::string health;          // Good / Overheat ...
    std::string technology;      // Li-ion
    int cycleCount = 0;
    int healthPercent = 0;       // 部分机型提供 state_of_health
    // 容量按 charge_* / 1000 换算成 mAh：本机实测 charge_full=12745000 与
    // Android BatteryStats 的 "Last learned battery capacity: 12745 mAh" 完全对应。
    int designCapacityMah = 0;   // charge_full_design
    int fullCapacityMah = 0;     // charge_full（当前学习到的满充容量）
    int currentCapacityMah = 0;  // 按电量百分比折算的剩余容量
};

// /proc/stat 首行的前 8 个计数：user nice system idle iowait irq softirq steal。
struct CpuTimes {
    int64_t v[8] = {0, 0, 0, 0, 0, 0, 0, 0};
};

// 一次 /proc/stat 读取：整机计数 + 每个核的计数（下标即 cpu 编号）。
struct CpuSample {
    CpuTimes total;
    std::vector<CpuTimes> cores;
};

// /sys/devices/system/cpu/cpufreq/policyN 描述的调频组。
struct CpuCluster {
    std::string name;    // "CPU 0–5"
    std::string tier;    // 超大核 / 大核 / 小核（按核数与最高频率归类）
    std::vector<int> cpus;
    long curFreqKHz = 0;
    long minFreqKHz = 0;
    long maxFreqKHz = 0;
    long hwMaxFreqKHz = 0;
    std::string governor;
};

// /proc/PID/stat 中用到的三个字段，时间单位是 jiffy。
struct ProcTimes {
    int64_t utime = 0;
    int64_t stime = 0;
    int ppid = 0;
};

// sysconf(_SC_CLK_TCK)：Linux / Android 固定 100，1 jiffy = 10ms。
// 不写死常量是为了在异常内核上仍然是"秒数换算正确"，而不是数值碰巧一致。
long clockTicks();

// 页大小，用于把 /proc/PID/statm 的页数换算成 MB。
long pageSizeBytes();

// 整文件读取；失败返回 false。成功时 out 是原始字节（不裁空白）。
bool readWholeFile(const std::string& path, std::string& out);

// 读文件并裁掉首尾空白；失败返回空串。
std::string readTrim(const std::string& path);


Battery readBattery(const Root& root);

// 电压、功率、健康度、循环次数等补充字段（读不到时保持默认值）。
BatteryExtras readBatteryExtras(const Root& root, const Battery& battery);

// 读全部热区，过滤 trip/lvl/bcl（它们是阈值不是读数），按温度降序。
// 同温时按 type 升序，保证输出稳定可复现。
std::vector<Sensor> readSensors(const Root& root);

std::optional<CpuTimes> readCpuStat(const Root& root);
std::optional<CpuSample> readCpuSample(const Root& root);

// 读取全部调频组（policy0、policy6…），按 policy 编号升序。
std::vector<CpuCluster> readCpuClusters(const Root& root);

// 每个核当前频率（kHz），下标即核号；没有该节点时为 0。
std::vector<long> readCoreFrequencies(const Root& root, int coreCount);

// 把热区读数映射成"物理核号 → 最热传感器温度"。
// 热区类型形如 cpu-<簇>-<簇内核序号>-<传感器>；簇按最小核号排序后取下标。
std::unordered_map<int, double> mapCoreTemperatures(const std::vector<Sensor>& sensors,
                                                   const std::vector<CpuCluster>& clusters);

std::optional<ProcTimes> readProcStat(const Root& root, int pid);

// 一次扫描 /proc，返回 pid -> 累计 CPU 时间。
std::unordered_map<int, ProcTimes> snapshot(const Root& root);

// 进程名：优先 cmdline 拼接成一个可读字符串，失败退回 comm。
std::string procName(const Root& root, int pid);

// 按 UTF-8 码点截断，超出时补一个省略号。Go 里是对 []rune 做切割，二者等价。
std::string truncateRunes(const std::string& text, size_t maxRunes);

// /proc/PID/status 里的真实 uid（Uid 行第一个字段）。
std::optional<int> readUid(const Root& root, int pid);

// 可执行文件或任一命令行参数是否落在用户空间（/data、/storage、/sdcard、/mnt）。
// 用于区分"用户自己用 root 跑的程序"和"真正的系统服务"。
bool hasUserPayload(const Root& root, int pid);

// 一次读 /proc/PID/status，取真实 uid 与线程数。
std::optional<std::pair<int, int>> readUidAndThreads(const Root& root, int pid);

// 进程标签：cmdline 的第一个参数（Android 应用就是包名），为空时退回 comm。
std::string procLabel(const Root& root, int pid);

// /proc/PID/statm 的 RSS 页数，换算成 MB。
double readRssMb(const Root& root, int pid);
