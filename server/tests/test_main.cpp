// MagicPower 检查服务 —— 单元测试与 HTTP 集成测试。
//
// 设计要点：
//   * 所有 /proc、/sys 读取都用 Fixture 造一棵临时目录树，不读真实系统，
//     既能在任何机器上重复运行，也不会因为设备状态不同而出现假失败；
//   * 文本日志和 JSON 的期望值直接取自 Go 版本同一份样例数据的输出，
//     保证重构后前端拿到的字段、顺序、格式与原来一致；
//   * 停止进程用测试自己 fork 出来的目标进程验证，不碰任何真实进程。
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "app.hpp"
#include "assets.hpp"
#include "charge.hpp"
#include "http.hpp"
#include "json.hpp"
#include "paths.hpp"
#include "procfs.hpp"
#include "procs.hpp"
#include "report.hpp"
#include "status.hpp"
#include "usage.hpp"
#include "stop.hpp"
#include "strutil.hpp"

namespace {

int gChecks = 0;
int gFailures = 0;

void reportFailure(const char* file, int line, const std::string& message) {
    ++gFailures;
    std::fprintf(stderr, "    FAIL %s:%d  %s\n", file, line, message.c_str());
}

void check(bool ok, const char* expression, const char* file, int line) {
    ++gChecks;
    if (!ok) reportFailure(file, line, expression);
}

void checkText(const std::string& actual, const std::string& expected, const char* expression,
               const char* file, int line) {
    ++gChecks;
    if (actual != expected) {
        reportFailure(file, line, std::string(expression) + "\n      actual:   " + actual +
                                     "\n      expected: " + expected);
    }
}

void checkInt(long long actual, long long expected, const char* expression, const char* file,
              int line) {
    ++gChecks;
    if (actual != expected) {
        reportFailure(file, line, std::string(expression) + "  (" + std::to_string(actual) +
                                     " != " + std::to_string(expected) + ")");
    }
}

void checkDouble(double actual, double expected, const char* expression, const char* file, int line) {
    ++gChecks;
    if (actual != expected) {
        reportFailure(file, line, std::string(expression) + "  (" + std::to_string(actual) +
                                     " != " + std::to_string(expected) + ")");
    }
}

#define CHECK(cond) check((cond), #cond, __FILE__, __LINE__)
#define CHECK_TEXT(actual, expected) checkText((actual), (expected), #actual " == " #expected, __FILE__, __LINE__)
#define CHECK_INT(actual, expected) checkInt((actual), (expected), #actual " == " #expected, __FILE__, __LINE__)
#define CHECK_DOUBLE(actual, expected) checkDouble((actual), (expected), #actual " == " #expected, __FILE__, __LINE__)

// ---------- 临时 proc/sys 目录树 ----------

class Fixture {
  public:
    Fixture() {
        char pattern[] = "/tmp/magicpower-test-XXXXXX";
        char* created = ::mkdtemp(pattern);
        if (created == nullptr) std::abort();
        dir_ = created;
    }
    ~Fixture() { std::filesystem::remove_all(dir_); }

    Fixture(const Fixture&) = delete;
    Fixture& operator=(const Fixture&) = delete;

    const std::string& dir() const { return dir_; }
    Root root() const { return Root(dir_); }

    void write(const std::string& relativePath, const std::string& content) {
        std::filesystem::path path = std::filesystem::path(dir_) / relativePath;
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary);
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
    }

    void symlink(const std::string& relativePath, const std::string& target) {
        std::filesystem::path path = std::filesystem::path(dir_) / relativePath;
        std::filesystem::create_directories(path.parent_path());
        if (::symlink(target.c_str(), path.c_str()) != 0) std::abort();
    }

  private:
    std::string dir_;
};

// ---------- 测试 1：字符串与整数解析 ----------

void testStrutil() {
    CHECK_TEXT(strutil::trim("  a b \n"), "a b");
    CHECK_TEXT(strutil::trim(""), "");
    CHECK_TEXT(strutil::lower("AbC-9"), "abc-9");

    std::vector<std::string> fields = strutil::splitWhitespace(" a  b\tc ");
    CHECK_INT(fields.size(), 3);
    CHECK_TEXT(fields[0], "a");
    CHECK_TEXT(fields[2], "c");
    CHECK_INT(strutil::splitWhitespace("   ").size(), 0);

    std::string raw("a\0b\0", 4);
    std::vector<std::string> parts = strutil::splitChar(raw, '\0');
    CHECK_INT(parts.size(), 3);
    CHECK_TEXT(parts[1], "b");
    CHECK_TEXT(parts[2], "");

    CHECK_INT(*strutil::parseInt64("42"), 42);
    CHECK_INT(*strutil::parseInt64("-7"), -7);
    CHECK_INT(*strutil::parseInt64("+15"), 15);
    CHECK(!strutil::parseInt64("").has_value());
    CHECK(!strutil::parseInt64(" 42").has_value());    // Go 的 Atoi 拒绝前导空白
    CHECK(!strutil::parseInt64("42x").has_value());
    CHECK(!strutil::parseInt64("1.5").has_value());
    CHECK(!strutil::parseInt64("999999999999999999999999").has_value());

    std::string decoded;
    CHECK(strutil::urlDecode("a%20b%2Fc", decoded));
    CHECK_TEXT(decoded, "a b/c");
    CHECK(!strutil::urlDecode("%zz", decoded));
    CHECK(!strutil::urlDecode("%2", decoded));

    CHECK_TEXT(truncateRunes("hello", 3), "hel…");
    CHECK_TEXT(truncateRunes("hello", 5), "hello");
    CHECK_TEXT(truncateRunes("中文测试", 2), "中文…");
    CHECK_TEXT(truncateRunes("中文测试", 4), "中文测试");

    // 非法 UTF-8 字节：未截断时原样返回；截断时每个非法字节算一个 U+FFFD 码点。
    std::string invalid("ab\xFF" "cd", 5);
    CHECK_TEXT(truncateRunes(invalid, 10), invalid);
    CHECK_TEXT(truncateRunes(invalid, 2), "ab…");
    CHECK_TEXT(truncateRunes(invalid, 3), "ab\xEF\xBF\xBD…");
}

// ---------- 测试 2：/proc 与 /sys 解析 ----------

void fixture_replace(Fixture& fx, const char* leaf, const std::string& content) {
    fx.write(std::string("sys/class/power_supply/battery/") + leaf, content);
}

void testFiles() {
    Fixture fx;
    fx.write("sys/class/power_supply/battery/temp", "385\n");
    fx.write("sys/class/power_supply/battery/capacity", "48\n");
    fx.write("sys/class/power_supply/battery/status", "Charging\n");
    fx.write("sys/class/power_supply/battery/current_now", "1850000\n");

    Battery battery = readBattery(fx.root());
    CHECK_DOUBLE(battery.temperature, 38.5);
    CHECK_INT(battery.capacity, 48);
    CHECK(battery.charging);
    CHECK_INT(battery.current, 1850);
    CHECK_TEXT(battery.unit, "mA(由µA换算)");

    fixture_replace(fx, "current_now", "-1840\n");
    fixture_replace(fx, "status", "Discharging\n");
    Battery discharging = readBattery(fx.root());
    CHECK(!discharging.charging);
    CHECK_INT(discharging.current, -1840);
    CHECK_TEXT(discharging.unit, "mA");

    // 热区：trip/lvl/bcl 必须被过滤，温度按降序，同温按类型名升序。
    fx.write("sys/class/backlight/panel0-backlight/brightness", "6640\n");
    fx.write("sys/class/backlight/panel0-backlight/max_brightness", "16383\n");

    fx.write("sys/class/thermal/thermal_zone0/type", "cpu-0-0\n");
    fx.write("sys/class/thermal/thermal_zone0/temp", "46500\n");
    fx.write("sys/class/thermal/thermal_zone1/type", "cpu-0-0-0\n");
    fx.write("sys/class/thermal/thermal_zone1/temp", "51500\n");
    fx.write("sys/class/thermal/thermal_zone2/type", "cpu-0-0-1\n");
    fx.write("sys/class/thermal/thermal_zone2/temp", "52300\n");
    fx.write("sys/class/thermal/thermal_zone1/type", "cpuhw-trip-0\n");
    fx.write("sys/class/thermal/thermal_zone1/temp", "105000\n");
    fx.write("sys/class/thermal/thermal_zone2/type", "battery\n");
    fx.write("sys/class/thermal/thermal_zone2/temp", "38500\n");
    fx.write("sys/class/thermal/thermal_zone3/type", "bcl-lvl\n");
    fx.write("sys/class/thermal/thermal_zone3/temp", "0\n");
    fx.write("sys/class/thermal/thermal_zone4/type", "cpu-0-1\n");
    fx.write("sys/class/thermal/thermal_zone4/temp", "46500\n");
    fx.write("sys/class/thermal/thermal_zone5/type", "\n");
    fx.write("sys/class/thermal/thermal_zone5/temp", "50000\n");
    fx.write("sys/class/thermal/thermal_zone6/type", "gpu-trip\n");
    fx.write("sys/class/thermal/thermal_zone6/temp", "90000\n");

    std::vector<Sensor> sensors = readSensors(fx.root());
    CHECK_INT(sensors.size(), 3);
    CHECK_TEXT(sensors[0].type, "cpu-0-0");
    CHECK_DOUBLE(sensors[0].temperature, 46.5);
    CHECK_TEXT(sensors[1].type, "cpu-0-1");
    CHECK_TEXT(sensors[2].type, "battery");
    CHECK_DOUBLE(sensors[2].temperature, 38.5);

    // /proc/stat：只取首行的前 8 个计数。
    fx.write("proc/stat",
             "cpu  100 200 300 400 500 600 700 800 900 0 0\n"
             "cpu0 1 2 3 4 5 6 7 8 9 0 0\n"
             "intr 12345\n");
    std::optional<CpuTimes> cpu = readCpuStat(fx.root());
    CHECK(cpu.has_value());
    CHECK_INT(cpu->v[0], 100);
    CHECK_INT(cpu->v[3], 400);
    CHECK_INT(cpu->v[7], 800);

    // comm 里带空格和括号，必须从最后一个 ')' 之后切分。
    fx.write("proc/4242/stat",
             "4242 (fake proc (x)) S 1 4242 4242 0 -1 4194560 1000 0 0 0 100 50 0 0 20 0 1 0 0 0\n");
    std::optional<ProcTimes> times = readProcStat(fx.root(), 4242);
    CHECK(times.has_value());
    CHECK_INT(times->ppid, 1);
    CHECK_INT(times->utime, 100);
    CHECK_INT(times->stime, 50);
    CHECK(!readProcStat(fx.root(), 9999).has_value());

    fx.write("proc/7/stat", "7 (kworker/0:1) S 0 7 7 0 -1 0 0 0 0 0 5 6 0 0 20 0 1 0 0 0\n");
    std::unordered_map<int, ProcTimes> snapshot = ::snapshot(fx.root());
    CHECK_INT(snapshot.size(), 2);
    CHECK(snapshot.count(4242) == 1);
    CHECK(snapshot.count(7) == 1);

    // 进程名：cmdline 用空格拼接；没有 cmdline 时退回 comm。
    fx.write("proc/4242/cmdline", std::string("fake/proc\0--flag\0", 17));
    CHECK_TEXT(procName(fx.root(), 4242), "fake/proc --flag");
    CHECK_TEXT(procLabel(fx.root(), 4242), "fake/proc");

    fx.write("proc/7/comm", "kworker/0:1\n");
    CHECK_TEXT(procName(fx.root(), 7), "kworker/0:1");

    // 超长名字按 72 个码点截断（不是按字节）。
    std::string longName;
    for (int i = 0; i < 80; ++i) longName += "中";
    fx.write("proc/4242/cmdline", longName);
    std::string truncated = procName(fx.root(), 4242);
    CHECK_INT(truncated.size(), 72 * 3 + 3);

    // status：uid 取第一个字段，线程数单独解析。
    fx.write("proc/4242/status",
             "Name:\tfake proc\nUid:\t10123\t10123\t10123\t10123\nThreads:\t4\n");
    CHECK_INT(*readUid(fx.root(), 4242), 10123);
    std::optional<std::pair<int, int>> uidThreads = readUidAndThreads(fx.root(), 4242);
    CHECK(uidThreads.has_value());
    CHECK_INT(uidThreads->first, 10123);
    CHECK_INT(uidThreads->second, 4);

    // statm：第二列是 RSS 页数。
    fx.write("proc/4242/statm", "1000 250 100 10 0 50 0\n");
    CHECK_DOUBLE(readRssMb(fx.root(), 4242), 250.0 * 4096.0 / (1024.0 * 1024.0));

    // 用户空间负载判定：exe 指向 /data 即放行；否则看命令行参数。
    fx.symlink("proc/4242/exe", "/data/app/com.example/base.apk");
    CHECK(hasUserPayload(fx.root(), 4242));
    fx.write("proc/4242/cmdline", std::string("/system/bin/sh\0/data/local/tmp/run.sh\0", 35));
    CHECK(hasUserPayload(fx.root(), 4242));
    // 换一个没有 exe 软链的 PID，只靠命令行判断。
    fx.write("proc/5001/cmdline", std::string("/system/bin/sh\0-c\0id\0", 21));
    CHECK(!hasUserPayload(fx.root(), 5001));
}

// ---------- 测试 3：Top 进程统计 ----------

void testCollectTop() {
    Fixture fx;
    fx.write("proc/100/cmdline", std::string("busy\0", 5));
    fx.write("proc/200/cmdline", std::string("half\0", 5));
    fx.write("proc/300/cmdline", std::string("quiet\0", 6));
    fx.write("proc/400/cmdline", std::string("newcomer\0", 9));
    fx.write("proc/500/cmdline", std::string("restarted\0", 10));

    std::unordered_map<int, ProcTimes> before;
    std::unordered_map<int, ProcTimes> after;
    // window=2 秒，CLK_TCK 在 Linux/Android 上是 100，分母 = 200 jiffy。
    before[100] = ProcTimes{0, 0, 1};
    after[100] = ProcTimes{100, 50, 1};      // 150/200 = 75%，内核态 50/150 = 33%
    before[200] = ProcTimes{10, 0, 50};
    after[200] = ProcTimes{20, 10, 50};      // (10+10)/200 = 10%，内核态 10/20 = 50%
    before[300] = ProcTimes{0, 0, 1};
    after[300] = ProcTimes{0, 0, 1};         // 没有增量，跳过
    after[400] = ProcTimes{50, 50, 1};       // 窗口内新进程，跳过
    before[500] = ProcTimes{100, 100, 1};
    after[500] = ProcTimes{5, 5, 1};         // 计数归零（重启），跳过

    std::vector<ProcUsage> top = collectTop(fx.root(), before, after, 2);
    CHECK_INT(top.size(), 2);
    CHECK_INT(top[0].pid, 100);
    CHECK_DOUBLE(top[0].cpuPercent, 75.0);
    CHECK_INT(top[0].kernelPercent, 33);
    CHECK_INT(top[0].ppid, 1);
    CHECK_TEXT(top[0].name, "busy");
    CHECK_INT(top[1].pid, 200);
    CHECK_DOUBLE(top[1].cpuPercent, 10.0);
    CHECK_INT(top[1].kernelPercent, 50);

    // 只保留前 5 名，且同分按 PID 升序（保证顺序可复现）。
    std::unordered_map<int, ProcTimes> manyBefore;
    std::unordered_map<int, ProcTimes> manyAfter;
    for (int pid = 10; pid < 18; ++pid) {
        manyBefore[pid] = ProcTimes{0, 0, 2};
        manyAfter[pid] = ProcTimes{10, 0, 2};
    }
    std::vector<ProcUsage> limited = collectTop(fx.root(), manyBefore, manyAfter, 1);
    CHECK_INT(limited.size(), 5);
    CHECK_INT(limited[0].pid, 10);
    CHECK_INT(limited[4].pid, 14);
}

// ---------- 测试 3.1：首页 CPU 状态 ----------

void testCpuStatus() {
    CpuSample before;
    CpuSample after;
    after.total.v[0] = 100;   // user
    after.total.v[2] = 50;    // system
    after.total.v[3] = 800;   // idle
    after.total.v[5] = 10;    // irq（不计入内核态，与发热自检口径一致）
    after.total.v[6] = 20;    // softirq
    // total = 980，idle = 800，used = 180，kernel = 50 + 20 = 70

    CpuStatus status = computeCpuStatus(before, after, 1.0);
    CHECK(status.available);
    CHECK_DOUBLE(status.usedPercent, 180.0 / 980.0 * 100.0);
    CHECK_DOUBLE(status.usedCores, 180.0 / static_cast<double>(clockTicks()));
    CHECK_DOUBLE(status.totalCores, 980.0 / static_cast<double>(clockTicks()));
    CHECK_DOUBLE(status.kernelPercent, 70.0 / 180.0 * 100.0);

    // 每核占用：cpu0 30%、cpu1 50%。
    CpuSample beforeCores;
    CpuSample afterCores;
    beforeCores.cores.resize(2);
    afterCores.cores.resize(2);
    afterCores.cores[0].v[0] = 30;
    afterCores.cores[0].v[3] = 70;
    afterCores.cores[1].v[0] = 50;
    afterCores.cores[1].v[3] = 50;
    CpuStatus cores = computeCpuStatus(beforeCores, afterCores, 1.0);
    CHECK_INT(cores.cores.size(), 2);
    CHECK_INT(cores.cores[0].id, 0);
    CHECK_DOUBLE(cores.cores[0].usedPercent, 30.0);
    CHECK_INT(cores.cores[1].id, 1);
    CHECK_DOUBLE(cores.cores[1].usedPercent, 50.0);

    // 两次读数相同（没有增量）时不能除零。
    CpuStatus idle = computeCpuStatus(before, before, 1.0);
    CHECK(idle.available);
    CHECK_DOUBLE(idle.usedPercent, 0);
    CHECK_DOUBLE(idle.totalCores, 0);

    // 窗口为 0 秒时同样不除零。
    CpuStatus zeroWindow = computeCpuStatus(before, after, 0);
    CHECK_DOUBLE(zeroWindow.totalCores, 0);
}

void testBatteryExtrasAndClusters() {
    Fixture fx;
    fx.write("sys/class/power_supply/battery/voltage_now", "3631000\n");
    fx.write("sys/class/power_supply/battery/health", "Good\n");
    fx.write("sys/class/power_supply/battery/technology", "Li-ion\n");
    fx.write("sys/class/power_supply/battery/cycle_count", "25\n");
    fx.write("sys/class/power_supply/battery/state_of_health", "100\n");
    fx.write("sys/class/power_supply/battery/charge_full_design", "12070000\n");
    fx.write("sys/class/power_supply/battery/charge_full", "12745000\n");

    Battery battery;
    battery.current = -1171;
    battery.capacity = 39;
    BatteryExtras extras = readBatteryExtras(fx.root(), battery);
    CHECK_INT(extras.voltageMilliVolts, 3631);
    CHECK_DOUBLE(extras.powerWatts, 3.631 * 1.171);
    CHECK_TEXT(extras.health, "Good");
    CHECK_TEXT(extras.technology, "Li-ion");
    CHECK_INT(extras.cycleCount, 25);
    CHECK_INT(extras.healthPercent, 100);
    // 与真机 BatteryStats 的换算一致：charge_full=12745000 → 12745 mAh。
    CHECK_INT(extras.designCapacityMah, 12070);
    CHECK_INT(extras.fullCapacityMah, 12745);
    CHECK_INT(extras.currentCapacityMah, 4971);  // 39% × 12745 四舍五入

    // 节点缺失时保持 0，页面显示"—"。
    Fixture emptyBattery;
    BatteryExtras missing = readBatteryExtras(emptyBattery.root(), battery);
    CHECK_INT(missing.voltageMilliVolts, 0);
    CHECK_DOUBLE(missing.powerWatts, 0);
    CHECK_TEXT(missing.health, "");
    CHECK_INT(missing.designCapacityMah, 0);
    CHECK_INT(missing.currentCapacityMah, 0);

    // 调频组：按 policy 编号升序，affected_cpus 压缩成区间。
    fx.write("sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq", "2496000\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq", "883200\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", "2745600\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq", "3628800\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "walt\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy0/affected_cpus", "0 1 2 3 4 5\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy6/scaling_cur_freq", "883200\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy6/scaling_min_freq", "883200\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy6/scaling_max_freq", "3398400\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy6/cpuinfo_max_freq", "4608000\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy6/scaling_governor", "walt\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy6/affected_cpus", "6 7\n");
    // 第三组：低频小核。没有 scaling_cur_freq 的组应被跳过。
    fx.write("sys/devices/system/cpu/cpufreq/policy2/scaling_cur_freq", "1200000\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy2/scaling_min_freq", "1000000\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq", "1800000\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy2/cpuinfo_max_freq", "1800000\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy2/scaling_governor", "schedutil\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy2/affected_cpus", "8 9\n");

    std::vector<CpuCluster> clusters = readCpuClusters(fx.root());
    CHECK_INT(clusters.size(), 3);
    CHECK_TEXT(clusters[0].name, "CPU 0–5");
    CHECK_TEXT(clusters[0].tier, "大核");
    CHECK_INT(clusters[0].cpus.size(), 6);
    CHECK_INT(clusters[0].cpus[0], 0);
    CHECK_INT(clusters[0].cpus[5], 5);
    CHECK_INT(clusters[0].curFreqKHz, 2496000);
    CHECK_INT(clusters[0].maxFreqKHz, 2745600);
    CHECK_INT(clusters[0].hwMaxFreqKHz, 3628800);
    CHECK_TEXT(clusters[0].governor, "walt");
    CHECK_TEXT(clusters[1].name, "CPU 8–9");
    CHECK_TEXT(clusters[1].tier, "小核");
    CHECK_INT(clusters[2].name == "CPU 6–7" ? 1 : 0, 1);
    CHECK_TEXT(clusters[2].tier, "超大核");
    CHECK_INT(clusters[2].curFreqKHz, 883200);
    CHECK_INT(clusters[2].cpus.size(), 2);

    // 每核温度：热区 cpu-<簇>-<簇内核序号>-<传感器> 映射到物理核，取最热传感器。
    std::vector<Sensor> coreSensors = {
        Sensor{"cpu-0-0-0", 51.0},
        Sensor{"cpu-0-0-1", 52.3},
        Sensor{"cpu-0-2-0", 50.0},
        Sensor{"cpu-0-5-1", 49.0},
        Sensor{"cpu-1-0-0", 47.0},
        Sensor{"cpu-1-1-1", 49.5},
        Sensor{"cpullc-0-0", 60.0},   // 簇级传感器，不参与
        Sensor{"cpu-hw-trip-0", 105.0},  // 跳闸阈值，不参与
    };
    std::unordered_map<int, double> temperatures = mapCoreTemperatures(coreSensors, clusters);
    CHECK_INT(temperatures.size(), 5);
    CHECK_DOUBLE(temperatures[0], 52.3);
    CHECK_DOUBLE(temperatures[2], 50.0);
    CHECK_DOUBLE(temperatures[5], 49.0);
    CHECK_DOUBLE(temperatures[6], 47.0);
    CHECK_DOUBLE(temperatures[7], 49.5);
    CHECK(temperatures.find(1) == temperatures.end());

    // 没有调频组时不做映射。
    CHECK_INT(mapCoreTemperatures(coreSensors, {}).size(), 0);

    // 只有一组时不贴层级标签。
    Fixture single;
    single.write("sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq", "2000000\n");
    single.write("sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq", "2000000\n");
    single.write("sys/devices/system/cpu/cpufreq/policy0/affected_cpus", "0 1 2 3\n");
    std::vector<CpuCluster> one = readCpuClusters(single.root());
    CHECK_INT(one.size(), 1);
    CHECK_TEXT(one[0].tier, "");

    // 单核当前频率：按核号读，读不到的核填 0。
    fx.write("sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "1900800\n");
    fx.write("sys/devices/system/cpu/cpu1/cpufreq/scaling_cur_freq", "883200\n");
    std::vector<long> frequencies = readCoreFrequencies(fx.root(), 3);
    CHECK_INT(frequencies.size(), 3);
    CHECK_INT(frequencies[0], 1900800);
    CHECK_INT(frequencies[1], 883200);
    CHECK_INT(frequencies[2], 0);
    CHECK_INT(readCoreFrequencies(fx.root(), 0).size(), 0);

    // 读不到 cpufreq 目录时返回空列表（页面显示“读不到调频节点”）。
    Fixture noCpu;
    CHECK_INT(readCpuClusters(noCpu.root()).size(), 0);
}

void testScreen() {
    Fixture fx;
    fx.write("sys/class/backlight/panel0-backlight/brightness", "6640\n");
    fx.write("sys/class/backlight/panel0-backlight/max_brightness", "16383\n");

    ScreenStatus status = readScreenStatus(fx.root());
    CHECK_INT(status.brightnessPercent, 41);  // 6640/16383
    CHECK(!status.hasPower);                  // 伪造根目录里没有 content 命令
    CHECK_DOUBLE(status.watts, 0);
    CHECK_INT(status.windowMinutes, 60);

    Fixture empty;
    CHECK_INT(readScreenStatus(empty.root()).brightnessPercent, -1);

    // provider 输出解析：两行 display 能耗。
    const std::string sample =
        "Row: 0 name=display, date=1796081400000, forepower=228335, backpower=0\n"
        "Row: 1 name=display, date=1796079600000, forepower=411980, backpower=0\n";
    std::vector<DisplayEnergyRow> rows = parseDisplayEnergyRows(sample);
    CHECK_INT(rows.size(), 2);
    CHECK_INT(rows[0].date, 1796081400000);
    CHECK_DOUBLE(rows[0].fore, 228335);
    CHECK_DOUBLE(rows[1].fore, 411980);

    // 与 LSPosed 模块同一公式：energy * 3.6 / windowMs。
    CHECK_DOUBLE(averageScreenWatts(rows, 3600000),
                 (228335.0 + 411980.0) * 3.6 / 3600000.0);
    CHECK_DOUBLE(averageScreenWatts({}, 3600000), 0);
    CHECK_DOUBLE(averageScreenWatts(rows, 0), 0);
}

void testDischargeCurve() {
    const std::string history =
        "Battery History [Format: 2] (172% used, 1KB used of 512KB):\n"
        "  11-30 19:53:06.170 065 status=charging plug=usb +plugged\n"
        "  11-30 19:55:00.000 066\n"
        "  11-30 20:00:00.000 070\n"
        "  11-30 20:10:00.000 080 status=discharging plug=none +unplugged\n"
        "  11-30 20:20:00.000 079\n"
        "  11-30 21:00:00.000 050 status=charging plug=usb +plugged\n"
        "  11-30 21:30:00.000 060\n"
        "  11-30 21:40:00.000 061 status=discharging plug=none\n"
        "  11-30 21:45:00.000 060\n"
        "  11-30 21:50:00.000 059\n"
        "  Attribution stats:\n";
    const int64_t now = 1796083200000;

    std::vector<LevelPoint> points = parseDischargeHistory(history, now);
    CHECK_INT(points.size(), 3);
    CHECK_INT(points[0].percent, 61);
    CHECK_INT(points[1].percent, 60);
    CHECK_INT(points[2].percent, 59);
    CHECK_INT(points[2].timeMs - points[0].timeMs, 10 * 60 * 1000);

    // 只有充电记录（没有放电区间）→ 空；空输入同理。
    CHECK_INT(parseDischargeHistory(
                  "Battery History [Format: 2]:\n"
                  "  11-30 20:00:00.000 050 status=charging plug=usb\n",
                  now)
                  .size(),
              0);
    CHECK_INT(parseDischargeHistory("", now).size(), 0);
}

void testChargePowerRecorder() {
    Fixture fx;
    fx.write("data/local/tmp/.keep", "");  // 建出 /data/local/tmp 目录

    Battery battery;
    battery.charging = true;
    battery.current = -2000;  // mA
    BatteryExtras extras;
    extras.voltageMilliVolts = 4000;  // 4V × 2A = 8W

    const int64_t now = 1796083200000;
    {
        ChargePowerRecorder recorder(fx.root(), std::chrono::seconds(30));
        recorder.observe(battery, extras, now);
        std::vector<PowerPoint> points = recorder.latest();
        CHECK_INT(points.size(), 1);
        CHECK_DOUBLE(points[0].watts, 8.0);

        // 间隔不足 30 秒不记录。
        recorder.observe(battery, extras, now + 10 * 1000);
        CHECK_INT(recorder.latest().size(), 1);

        // 满 30 秒记录第二个点。
        recorder.observe(battery, extras, now + 31 * 1000);
        CHECK_INT(recorder.latest().size(), 2);
        CHECK_INT(recorder.latest()[0].timeMs, now);
        CHECK_INT(recorder.latest()[1].timeMs, now + 31 * 1000);

        // 没充电不记录。
        Battery idle;
        idle.charging = false;
        recorder.observe(idle, extras, now + 70 * 1000);
        CHECK_INT(recorder.latest().size(), 2);

        // 没有电压读数不记录。
        BatteryExtras noVoltage;
        recorder.observe(battery, noVoltage, now + 90 * 1000);
        CHECK_INT(recorder.latest().size(), 2);
    }

    // 落盘后重新构造能读回来。
    {
        ChargePowerRecorder reloaded(fx.root(), std::chrono::seconds(30));
        CHECK_INT(reloaded.latest().size(), 2);
    }

    // 距上一个点超过 10 分钟 → 视为新一次充电，清空重来。
    {
        ChargePowerRecorder recorder(fx.root(), std::chrono::seconds(30));
        recorder.observe(battery, extras, now + 20 * 60 * 1000);
        CHECK_INT(recorder.latest().size(), 1);
        CHECK_INT(recorder.latest()[0].timeMs, now + 20 * 60 * 1000);
    }

    // 默认采样间隔是 3 秒：2 秒不记、4 秒记。
    {
        Fixture fast;
        fast.write("data/local/tmp/.keep", "");
        ChargePowerRecorder recorder(fast.root());
        recorder.observe(battery, extras, now);
        recorder.observe(battery, extras, now + 2000);
        CHECK_INT(recorder.latest().size(), 1);
        recorder.observe(battery, extras, now + 4000);
        CHECK_INT(recorder.latest().size(), 2);
    }
}

void testCpuStatusSampler() {
    Fixture fx;
    fx.write("proc/stat", "cpu  1000 0 500 8000 0 0 0 0\ncpu0 1000 0 500 8000 0 0 0 0\n");

    {
        CpuStatusSampler sampler(fx.root(), std::chrono::milliseconds(50));
        sampler.start();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CpuStatus status = sampler.latest();
        CHECK(status.available);
        CHECK_DOUBLE(status.usedPercent, 0);  // 夹具里的计数不变

        // 每核历史最多留 5 条：轮询等它攒满，再多跑几轮也不能变长。
        for (int i = 0; i < 100 && (status.cores.empty() ||
                                    status.cores[0].usedHistory.size() < kCoreHistorySeconds);
             ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            status = sampler.latest();
        }
        CHECK_INT(status.cores.size(), 1);
        CHECK_INT(status.cores[0].usedHistory.size(), kCoreHistorySeconds);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        CHECK_INT(sampler.latest().cores[0].usedHistory.size(), kCoreHistorySeconds);
    }  // 析构必须能停掉线程并 join

    // 读不到 /proc/stat 时一直保持 available=false（页面显示“采样中”）。
    Fixture empty;
    CpuStatusSampler broken(empty.root(), std::chrono::milliseconds(50));
    broken.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(!broken.latest().available);
}

// ---------- 测试 4：判定逻辑 ----------

void testJudge() {
    Report report;
    report.top = {
        ProcUsage{100, 95.0, 60, 1, "orphan"},   // danger
        ProcUsage{200, 90.0, 55, 1, "normal-parent-orphan"},  // 仍然 danger（ppid=1）
        ProcUsage{300, 85.0, 40, 1, "user-space"},            // info
    };
    report.top[1].ppid = 1234;
    std::vector<Finding> findings = judge(report);
    CHECK_INT(findings.size(), 3);
    CHECK_TEXT(findings[0].level, "danger");
    CHECK_TEXT(findings[0].title, "PID 100 单核 95.0% + 内核态 60% + 孤儿进程");
    CHECK_TEXT(findings[0].action, "核实后处置：kill -9 100");
    CHECK_TEXT(findings[1].level, "warn");
    CHECK_TEXT(findings[1].title, "PID 200 单核 90.0% + 内核态 55%");
    CHECK_TEXT(findings[1].detail, "父进程为 1234。疑似 syscall 自旋，先确认它是否应当常驻。");
    CHECK_TEXT(findings[2].level, "info");
    CHECK_TEXT(findings[2].title, "PID 300 单核 85.0%（内核态 40%）");
    CHECK_TEXT(findings[2].action, "");

    // 低于 80% 的进程不产生条目。
    Report quiet;
    quiet.top = {ProcUsage{400, 79.9, 90, 1, "below-threshold"}};
    std::vector<Finding> quietFindings = judge(quiet);
    CHECK_INT(quietFindings.size(), 1);
    CHECK_TEXT(quietFindings[0].level, "ok");

    // 传感器超过 75℃ 告警。
    Report hotSensor;
    hotSensor.hasMaxSensor = true;
    hotSensor.maxSensor = Sensor{"cpu-hot", 80.5};
    std::vector<Finding> sensorFindings = judge(hotSensor);
    CHECK_INT(sensorFindings.size(), 1);
    CHECK_TEXT(sensorFindings[0].level, "warn");
    CHECK_TEXT(sensorFindings[0].title, "传感器最高 80.5℃（cpu-hot）");

    // 充电时电池高温只提示，不告警。
    Report charging;
    charging.battery.temperature = 42.0;
    charging.battery.charging = true;
    std::vector<Finding> chargingFindings = judge(charging);
    CHECK_INT(chargingFindings.size(), 1);
    CHECK_TEXT(chargingFindings[0].level, "info");
    CHECK_TEXT(chargingFindings[0].title, "正在充电，电池 42.0℃");

    // 未充电时 45℃ 起告警。
    Report warmBattery;
    warmBattery.battery.temperature = 45.0;
    std::vector<Finding> batteryFindings = judge(warmBattery);
    CHECK_INT(batteryFindings.size(), 1);
    CHECK_TEXT(batteryFindings[0].level, "warn");
    CHECK_TEXT(batteryFindings[0].title, "未充电但电池 45.0℃");
}

// ---------- 测试 5：文本日志与 JSON 与 Go 版本逐字节一致 ----------

Report goldenReport() {
    Report report;
    report.generatedAt = "2026-01-02 03:04:05";
    report.windowSec = 3;
    report.battery.temperature = 38.5;
    report.battery.current = -450;
    report.battery.unit = "mA";
    report.battery.status = "Discharging";
    report.battery.capacity = 48;
    report.battery.charging = false;
    report.sensors = {Sensor{"cpu-0-0", 46.5}, Sensor{"battery", 38.5}};
    report.hasMaxSensor = true;
    report.maxSensor = report.sensors[0];
    report.cpu = CPUTotal{12.5, 0.98, 7.84, 23.4};
    report.top = {
        ProcUsage{1234, 95.5, 59, 1, "busy-proc"},
        ProcUsage{5678, 20.25, 5, 100, "/data/local/tmp/x"},
    };
    report.service = Service{4242, true, 7};
    report.stopToken = "deadbeef";
    report.findings = judge(report);
    return report;
}

const char* kGoldenLog = R"GOLDEN(MagicPower 发热自检   2026-01-02 03:04:05   采样 3s
服务 PID 4242 · root 已就绪
================================================================

【电池】
  温度      38.5 ℃
  状态      Discharging   电量 48%
  电流      -450 mA

【温度传感器 · 最高 2 个】
   46.5 ℃   cpu-0-0
   38.5 ℃   battery

【全局 CPU】
  总占用    12.5%   (0.98 核 / 共 8 核)
  内核态    23%   ← 已用 CPU 里内核态占比

【CPU 占用 Top 5】
  PID       CPU%     内核态   进程
  1234        95.5%     59%   busy-proc
  5678        20.2%      5%   /data/local/tmp/x

【判定】
  [!] PID 1234 单核 95.5% + 内核态 59% + 孤儿进程
      原父进程已退出（PPid=1），疑似卡在 syscall 自旋空转。这类进程在耗电排行里看不出来，但会持续吃满一个核。
      核实后处置：kill -9 1234

  （只做诊断，不会自动结束任何进程）
)GOLDEN";

const char* kGoldenJson = R"GOLDEN({"generatedAt":"2026-01-02 03:04:05","windowSec":3,"battery":{"temperature":38.5,"current":-450,"unit":"mA","status":"Discharging","capacity":48,"charging":false},"sensors":[{"type":"cpu-0-0","temperature":46.5},{"type":"battery","temperature":38.5}],"maxSensor":{"type":"cpu-0-0","temperature":46.5},"cpu":{"usedPercent":12.5,"usedCores":0.98,"totalCores":7.84,"kernelPercent":23.4},"top":[{"pid":1234,"cpuPercent":95.5,"kernelPercent":59,"ppid":1,"name":"busy-proc"},{"pid":5678,"cpuPercent":20.25,"kernelPercent":5,"ppid":100,"name":"/data/local/tmp/x"}],"findings":[{"level":"danger","pid":1234,"title":"PID 1234 单核 95.5% + 内核态 59% + 孤儿进程","detail":"原父进程已退出（PPid=1），疑似卡在 syscall 自旋空转。这类进程在耗电排行里看不出来，但会持续吃满一个核。","action":"核实后处置：kill -9 1234"}],"log":"L1\nL2","stopToken":"deadbeef","service":{"pid":4242,"root":true,"uptimeSec":7}})GOLDEN";

void testGoldenOutputs() {
    Report report = goldenReport();
    CHECK_TEXT(renderLog(report), kGoldenLog);

    report.log = "L1\nL2";
    CHECK_TEXT(reportJson(report), kGoldenJson);

    // 没有传感器时 maxSensor 必须是 null（Go 的指针语义）。
    Report noSensor = goldenReport();
    noSensor.sensors.clear();
    noSensor.hasMaxSensor = false;
    noSensor.findings.clear();
    noSensor.top.clear();
    std::string json = reportJson(noSensor);
    CHECK(json.find("\"maxSensor\":null") != std::string::npos);
    CHECK(json.find("\"sensors\":[]") != std::string::npos);

    // 非 root 时日志里的提示语不同。
    Report nonRoot = goldenReport();
    nonRoot.service.root = false;
    CHECK(renderLog(nonRoot).find("非 root，读不到其他进程，结果会漏") != std::string::npos);
}

// ---------- 测试 6：JSON 读写 ----------

void testJsonWriter() {
    std::string out;
    json::writeString(out, "a\"b\\c\nd\te<f>&g\x01h");
    CHECK_TEXT(out, "\"a\\\"b\\\\c\\nd\\te\\u003cf\\u003e\\u0026g\\u0001h\"");

    out.clear();
    std::string invalid("A\xFF\xFE" "B", 4);
    json::writeString(out, invalid);
    CHECK_TEXT(out, "\"A\\ufffd\\ufffdB\"");

    out.clear();
    json::writeString(out, "中\u2028x");
    CHECK_TEXT(out, "\"中\\u2028x\"");

    out.clear();
    json::writeNumber(out, 0);
    CHECK_TEXT(out, "0");
    out.clear();
    json::writeNumber(out, 4.666666666666667);
    CHECK_TEXT(out, "4.666666666666667");
    out.clear();
    json::writeNumber(out, -0.5);
    CHECK_TEXT(out, "-0.5");
    out.clear();
    json::writeNumber(out, 250.0 * 4096.0 / (1024.0 * 1024.0));
    CHECK_TEXT(out, "0.9765625");
}

void testJsonParser() {
    json::Value value;
    std::string error;
    CHECK(json::parse("{\"pid\":123,\"mode\":\"kill\",\"token\":\"ab\\u003c\",\"force\":true}",
                      value, error));
    CHECK(value.type == json::Value::Type::Object);

    int pid = 0;
    CHECK(value.find("pid") != nullptr && value.find("pid")->asInt(pid));
    CHECK_INT(pid, 123);

    std::string mode;
    CHECK(value.find("mode") != nullptr && value.find("mode")->asString(mode));
    CHECK_TEXT(mode, "kill");

    std::string token;
    CHECK(value.find("token") != nullptr && value.find("token")->asString(token));
    CHECK_TEXT(token, "ab<");

    bool force = false;
    CHECK(value.find("force") != nullptr && value.find("force")->asBool(force));
    CHECK(force);

    // 类型不符：Go 解码到 struct 时同样报错。
    json::Value wrong;
    CHECK(json::parse("{\"pid\":\"123\"}", wrong, error));
    int ignored = 0;
    CHECK(!wrong.find("pid")->asInt(ignored));
    CHECK(json::parse("{\"pid\":1.5}", wrong, error));
    CHECK(!wrong.find("pid")->asInt(ignored));

    // 非法输入。
    CHECK(!json::parse("", value, error));
    CHECK(!json::parse("notjson", value, error));
    CHECK(!json::parse("{\"a\":}", value, error));
    CHECK(!json::parse("{\"a\":1}extra", value, error));
    CHECK(json::parse("[1,2]", value, error));
    CHECK(value.type == json::Value::Type::Array);
    CHECK_INT(value.items.size(), 2);

    // 重复键以最后一次为准（与 Go 的覆盖行为一致）。
    CHECK(json::parse("{\"pid\":1,\"pid\":2}", value, error));
    CHECK(value.find("pid")->asInt(ignored));
    CHECK_INT(ignored, 2);

    // 代理对与转义。
    CHECK(json::parse("{\"s\":\"\\ud83d\\ude00\"}", value, error));
    std::string emoji;
    CHECK(value.find("s")->asString(emoji));
    CHECK_TEXT(emoji, "\xF0\x9F\x98\x80");

    // 嵌套对象与数组不会误判。
    CHECK(json::parse("{\"a\":[1,{\"b\":[true,null]}],\"c\":{\"d\":-1}}", value, error));
    CHECK(value.find("a")->type == json::Value::Type::Array);
    CHECK_INT(value.find("a")->items.size(), 2);
}

// ---------- 测试 7：停止进程的校验与信号 ----------

void testStopPolicy() {
    Fixture fx;

    // 普通应用：uid >= 10000，直接放行。
    fx.write("proc/1001/status", "Uid:\t10123\t10123\t10123\t10123\n");
    CHECK_TEXT(protectReason(fx.root(), 1001, 999999), "");

    // 系统进程：uid < 10000 且 exe/命令行都在系统分区。
    fx.write("proc/1002/status", "Uid:\t0\t0\t0\t0\n");
    fx.write("proc/1002/comm", "init\n");
    fx.symlink("proc/1002/exe", "/system/bin/init");
    fx.write("proc/1002/cmdline", std::string("/system/bin/init\0", 17));
    CHECK_TEXT(protectReason(fx.root(), 1002, 999999),
               "是系统进程（uid=0，可执行文件和命令行都在系统分区）");

    // 用户自己用 root 跑的程序：命令行带 /data 路径，放行。
    fx.write("proc/1003/status", "Uid:\t0\t0\t0\t0\n");
    fx.write("proc/1003/comm", "sh\n");
    fx.symlink("proc/1003/exe", "/system/bin/sh");
    fx.write("proc/1003/cmdline", std::string("/system/bin/sh\0/data/local/tmp/a.sh\0", 35));
    CHECK_TEXT(protectReason(fx.root(), 1003, 999999), "");

    CHECK_TEXT(protectReason(fx.root(), 1, 999999), "非法 PID");
    CHECK_TEXT(protectReason(fx.root(), 999999, 999999), "是本服务自身");
    CHECK_TEXT(protectReason(fx.root(), 5555, 999999), "进程已不存在");

    // isCritical：关键 comm、关键包名、自身与 PID 1 都受保护。
    fx.write("proc/2001/comm", "system_server\n");
    CHECK(isCritical(fx.root(), 2001, 999999));
    fx.write("proc/2002/comm", "myservice\n");
    fx.write("proc/2002/cmdline", std::string("myservice\0com.android.systemui\0", 31));
    CHECK(isCritical(fx.root(), 2002, 999999));
    fx.write("proc/2003/comm", "myapp\n");
    fx.write("proc/2003/cmdline", std::string("myapp\0", 6));
    CHECK(!isCritical(fx.root(), 2003, 999999));
    CHECK(isCritical(fx.root(), 1, 999999));
    CHECK(isCritical(fx.root(), 999999, 999999));

    // 停止名单：只认最近一次检查里判 danger/warn 的 PID。
    Report report;
    report.findings.push_back(Finding{"danger", 300, "t", "d", "a"});
    report.findings.push_back(Finding{"info", 301, "t", "d", ""});
    auto now = std::chrono::steady_clock::now();

    StopAllowance none = stopAllowed(std::nullopt, now, now, 300);
    CHECK(!none.allowed);
    CHECK_TEXT(none.reason, "还没有检查结果，请先运行检查");

    StopAllowance stale = stopAllowed(report, now - std::chrono::minutes(6), now, 300);
    CHECK(!stale.allowed);
    CHECK_TEXT(stale.reason, "检查结果已过期，请重新检查后再停止");

    StopAllowance danger = stopAllowed(report, now, now, 300);
    CHECK(danger.allowed);

    StopAllowance info = stopAllowed(report, now, now, 301);
    CHECK(!info.allowed);
    CHECK_TEXT(info.reason, "该进程当前判定为「info」，不提供停止");

    StopAllowance missing = stopAllowed(report, now, now, 302);
    CHECK(!missing.allowed);
    CHECK_TEXT(missing.reason, "该 PID 不在最近一次检查的可疑名单里");
}

// fork 一个"别人家的孩子"：中间的 helper 负责 waitpid，这样目标进程被杀死后
// /proc 条目会真正消失（测试进程本身不能是它的父进程）。
struct OwnedTarget {
    pid_t helper = 0;
    pid_t target = 0;
};

OwnedTarget spawnOwnedTarget(bool ignoreSigterm) {
    int pipeFds[2];
    int readyFds[2];
    if (::pipe(pipeFds) != 0 || ::pipe(readyFds) != 0) std::abort();

    pid_t helper = ::fork();
    if (helper < 0) std::abort();

    if (helper == 0) {
        ::close(pipeFds[0]);
        ::close(readyFds[0]);
        pid_t target = ::fork();
        if (target == 0) {
            ::close(pipeFds[1]);
            if (ignoreSigterm) ::signal(SIGTERM, SIG_IGN);
            // 装好信号处理后告诉 helper，避免父进程在 signal() 执行前就发 SIGTERM。
            char token = '1';
            ssize_t written = ::write(readyFds[1], &token, 1);
            (void)written;
            ::close(readyFds[1]);
            for (;;) ::pause();
        }
        ::close(readyFds[1]);
        char token = 0;
        while (::read(readyFds[0], &token, 1) != 1) {
            if (errno != EINTR) break;
        }
        ::close(readyFds[0]);
        ssize_t written = ::write(pipeFds[1], &target, sizeof target);
        (void)written;
        ::close(pipeFds[1]);
        int status = 0;
        ::waitpid(target, &status, 0);
        ::_exit(0);
    }

    ::close(pipeFds[1]);
    ::close(readyFds[0]);
    ::close(readyFds[1]);
    OwnedTarget owned;
    owned.helper = helper;
    ssize_t got = ::read(pipeFds[0], &owned.target, sizeof owned.target);
    ::close(pipeFds[0]);
    if (got != static_cast<ssize_t>(sizeof owned.target)) std::abort();
    return owned;
}

void waitHelper(const OwnedTarget& owned) {
    int status = 0;
    while (::waitpid(owned.helper, &status, 0) < 0 && errno == EINTR) {
    }
}

void testStopProcess() {
    // 1) 进程正常响应 SIGTERM。
    OwnedTarget gracefulTarget = spawnOwnedTarget(false);
    std::pair<std::string, bool> graceful = stopProcess(Root(), gracefulTarget.target, "kill");
    CHECK(graceful.second);
    CHECK_TEXT(graceful.first, "已结束（SIGTERM）");
    waitHelper(gracefulTarget);

    // 2) 忽略 SIGTERM 的进程：2 秒后升级到 SIGKILL，必须真的消失。
    bool forcedOk = false;
    for (int attempt = 0; attempt < 3 && !forcedOk; ++attempt) {
        OwnedTarget stubbornTarget = spawnOwnedTarget(true);
        // 容器里的 tracer 偶尔会让"忽略 SIGTERM"失效；先自己发一次确认它真的不响应。
        (void)::kill(stubbornTarget.target, SIGTERM);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (::access(("/proc/" + std::to_string(stubbornTarget.target)).c_str(), F_OK) != 0) {
            waitHelper(stubbornTarget);
            continue;
        }
        std::pair<std::string, bool> forced = stopProcess(Root(), stubbornTarget.target, "kill");
        waitHelper(stubbornTarget);
        forcedOk = forced.second && forced.first == "SIGTERM 无效，已用 SIGKILL 结束";
    }
    CHECK(forcedOk);

    // 3) pause 模式只发 SIGSTOP，进程还在（状态 T），之后自己清理。
    OwnedTarget pausedTarget = spawnOwnedTarget(false);
    std::pair<std::string, bool> pauseResult = stopProcess(Root(), pausedTarget.target, "pause");
    CHECK(pauseResult.second);
    CHECK_TEXT(pauseResult.first, "已暂停（SIGSTOP，可用 SIGCONT 恢复）");
    // 只确认进程还在（没有把 pause 当成 kill）。这里不校验 /proc 里的状态字符：
    // 本容器里所有进程都被父进程 ptrace（TracerPid 非 0），SIGSTOP 会被跟踪器
    // 吞掉，状态字符取决于环境；真机上服务以 root 直接运行，不受这个影响。
    CHECK(::access(("/proc/" + std::to_string(pausedTarget.target)).c_str(), F_OK) == 0);
    (void)::kill(pausedTarget.target, SIGKILL);
    waitHelper(pausedTarget);

    // 4) 不存在的 PID：SIGTERM 之后 /proc 里本来就没有它，按"已结束"返回。
    //    真正拦住不存在 PID 的是上层 protectReason（进程已不存在），这里只确认
    //    不会因为 ESRCH 而误报失败。
    std::pair<std::string, bool> missing = stopProcess(Root(), 999999, "kill");
    CHECK(missing.second);
    CHECK_TEXT(missing.first, "已结束（SIGTERM）");
}

// ---------- 测试 8：命令执行 ----------

void testRunCommand() {
    std::string output;
    CHECK(runCommand({"/bin/sh", "-c", "echo hi"}, 2000, output));
    CHECK_TEXT(output, "hi\n");

    auto started = std::chrono::steady_clock::now();
    CHECK(!runCommand({"/bin/sh", "-c", "exec sleep 5"}, 150, output));
    auto elapsed = std::chrono::steady_clock::now() - started;
    CHECK(elapsed < std::chrono::seconds(2));

    CHECK(!runCommand({"/definitely/not/exist"}, 500, output));
    CHECK(!runCommand({}, 500, output));
}

// ---------- 测试 9：HTTP 接口 ----------

struct HttpResult {
    int status = 0;
    std::map<std::string, std::string> headers;
    std::string body;
};

class TestClient {
  public:
    explicit TestClient(int port) : port_(port) {}
    ~TestClient() {
        if (fd_ >= 0) ::close(fd_);
    }

    bool connectSocket() {
        if (fd_ >= 0) ::close(fd_);
        buffer_.clear();
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) return false;

        struct timeval timeout {15, 0};
        ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
        ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);

        struct sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(port_));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(fd_, reinterpret_cast<struct sockaddr*>(&address), sizeof address) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        return true;
    }

    bool send(const std::string& data) { return sendAll(data); }

    bool read(HttpResult& result, bool expectBody = true) {
        size_t headerEnd = std::string::npos;
        while ((headerEnd = buffer_.find("\r\n\r\n")) == std::string::npos) {
            if (!fill()) return false;
        }

        std::string head = buffer_.substr(0, headerEnd);
        buffer_.erase(0, headerEnd + 4);

        size_t lineEnd = head.find("\r\n");
        std::string statusLine = head.substr(0, lineEnd);
        std::vector<std::string> parts = strutil::splitWhitespace(statusLine);
        if (parts.size() < 2) return false;
        result.status = std::atoi(parts[1].c_str());

        size_t pos = lineEnd == std::string::npos ? head.size() : lineEnd + 2;
        while (pos < head.size()) {
            size_t end = head.find("\r\n", pos);
            std::string line = head.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
            pos = end == std::string::npos ? head.size() : end + 2;
            size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            result.headers[strutil::lower(strutil::trim(line.substr(0, colon)))] =
                strutil::trim(line.substr(colon + 1));
        }

        size_t length = 0;
        auto lengthHeader = result.headers.find("content-length");
        if (lengthHeader != result.headers.end()) {
            length = static_cast<size_t>(std::strtoul(lengthHeader->second.c_str(), nullptr, 10));
        }
        if (!expectBody) {
            result.body.clear();
            return true;
        }
        while (buffer_.size() < length) {
            if (!fill()) return false;
        }
        result.body = buffer_.substr(0, length);
        buffer_.erase(0, length);
        return true;
    }

  private:
    bool fill() {
        char temp[4096];
        for (;;) {
            ssize_t n = ::recv(fd_, temp, sizeof temp, 0);
            if (n > 0) {
                buffer_.append(temp, static_cast<size_t>(n));
                return true;
            }
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
    }

    bool sendAll(const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            ssize_t n = ::send(fd_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n > 0) {
                sent += static_cast<size_t>(n);
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                return false;
            }
        }
        return true;
    }

    int port_ = 0;
    int fd_ = -1;
    std::string buffer_;
};

std::string requestText(const std::string& method, const std::string& target,
                        const std::string& body = std::string(),
                        const std::string& connection = "keep-alive") {
    std::string text = method + " " + target + " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
    if (!body.empty()) {
        text += "Content-Type: application/json\r\n";
        text += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    text += "Connection: " + connection + "\r\n\r\n";
    text += body;
    return text;
}

void writeCheckFixture(Fixture& fx) {
    fx.write("proc/stat",
             "cpu  1000 0 500 8000 0 0 0 0\n"
             "cpu0 1000 0 500 8000 0 0 0 0\n");
    fx.write("proc/4242/stat",
             "4242 (fake proc) S 1 4242 4242 0 -1 0 0 0 0 0 100 50 0 0 20 0 1 0 0 0\n");
    fx.write("proc/4242/cmdline", std::string("fake/proc\0--flag\0", 17));
    fx.write("proc/4242/status",
             "Name:\tfake\nUid:\t10123\t10123\t10123\t10123\nThreads:\t4\n");
    fx.write("proc/4242/statm", "1000 250 100 10 0 50 0\n");
    fx.symlink("proc/4242/exe", "/data/app/com.example/base.apk");

    fx.write("sys/class/power_supply/battery/temp", "385\n");
    fx.write("sys/class/power_supply/battery/capacity", "48\n");
    fx.write("sys/class/power_supply/battery/status", "Discharging\n");
    fx.write("sys/class/power_supply/battery/current_now", "-450\n");
    fx.write("sys/class/power_supply/battery/voltage_now", "3630000\n");
    fx.write("sys/class/power_supply/battery/health", "Good\n");
    fx.write("sys/class/power_supply/battery/technology", "Li-ion\n");
    fx.write("sys/class/power_supply/battery/cycle_count", "25\n");
    fx.write("sys/class/power_supply/battery/state_of_health", "100\n");
    fx.write("sys/class/power_supply/battery/charge_full_design", "12070000\n");
    fx.write("sys/class/power_supply/battery/charge_full", "12745000\n");

    fx.write("sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq", "2496000\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq", "883200\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq", "2745600\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy0/cpuinfo_max_freq", "3628800\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy0/scaling_governor", "walt\n");
    fx.write("sys/devices/system/cpu/cpufreq/policy0/affected_cpus", "0 1 2 3 4 5\n");
    fx.write("sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "1900800\n");

    fx.write("sys/class/backlight/panel0-backlight/brightness", "6640\n");
    fx.write("sys/class/backlight/panel0-backlight/max_brightness", "16383\n");

    fx.write("sys/class/thermal/thermal_zone0/type", "cpu-0-0\n");
    fx.write("sys/class/thermal/thermal_zone0/temp", "46500\n");
    fx.write("sys/class/thermal/thermal_zone1/type", "cpu-0-0-0\n");
    fx.write("sys/class/thermal/thermal_zone1/temp", "51500\n");
    fx.write("sys/class/thermal/thermal_zone2/type", "cpu-0-0-1\n");
    fx.write("sys/class/thermal/thermal_zone2/temp", "52300\n");
}

void testHttp() {
    Fixture fx;
    writeCheckFixture(fx);

    auto* app = new App(fx.root());
    // 故意不释放：run() 阻塞在 accept 上，测试进程结束时由内核回收。
    auto* server = new http::Server("127.0.0.1:0", [app](const http::Request& request,
                                                          http::Response& response) {
        app->handle(request, response);
    });

    std::string error;
    CHECK(server->start(error));
    if (server->port() <= 0) {
        reportFailure(__FILE__, __LINE__, "服务未启动: " + error);
        return;
    }
    int port = server->port();
    std::thread([server] { server->run(); }).detach();

    const Asset* index = findAsset("/index.html");
    const Asset* appJs = findAsset("/app.js");
    const Asset* style = findAsset("/style.css");
    CHECK(index != nullptr && appJs != nullptr && style != nullptr);

    TestClient client(port);
    HttpResult result;

    // 1) 首页与静态资源。
    CHECK(client.connectSocket());
    CHECK(client.send(requestText("GET", "/")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 200);
    CHECK_TEXT(result.body, std::string(index->content));
    CHECK_TEXT(result.headers["content-type"], "text/html; charset=utf-8");
    CHECK(result.headers["cache-control"].find("no-cache") != std::string::npos);
    CHECK(std::string(index->content).find("id=\"status-cpu-value\"") != std::string::npos);
    CHECK(std::string(index->content).find("id=\"status-cores\"") != std::string::npos);
    CHECK(std::string(index->content).find("id=\"status-core-count\"") != std::string::npos);
    CHECK(std::string(index->content).find("id=\"status-battery-detail\"") != std::string::npos);
    CHECK(std::string(appJs->content).find("/api/status") != std::string::npos);
    CHECK(std::string(index->content).find("id=\"status-curve-chart\"") != std::string::npos);
    CHECK(std::string(appJs->content).find("buildPowerChartSvg") != std::string::npos);

    // 2) 同一连接继续请求 app.js，验证 keep-alive。
    CHECK(client.send(requestText("GET", "/app.js")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 200);
    CHECK_TEXT(result.body, std::string(appJs->content));
    CHECK_TEXT(result.headers["content-type"], "text/javascript; charset=utf-8");

    CHECK(client.send(requestText("GET", "/style.css")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 200);
    CHECK_TEXT(result.body, std::string(style->content));

    // 3) 404 与 /index.html 的 301。
    CHECK(client.send(requestText("GET", "/nope")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 404);
    CHECK_TEXT(result.body, "404 page not found\n");
    CHECK_TEXT(result.headers["x-content-type-options"], "nosniff");

    CHECK(client.send(requestText("GET", "/index.html")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 301);
    CHECK_TEXT(result.headers["location"], "./");

    // 4) HEAD：有 Content-Length，没有 body。
    CHECK(client.send(requestText("HEAD", "/")));
    CHECK(client.read(result, false));
    CHECK_INT(result.status, 200);
    CHECK_INT(std::atoll(result.headers["content-length"].c_str()),
              static_cast<long long>(index->content.size()));

    // 5) /api/check。
    CHECK(client.send(requestText("GET", "/api/check?window=1")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 200);
    CHECK_TEXT(result.headers["content-type"], "application/json; charset=utf-8");
    CHECK_TEXT(result.headers["cache-control"], "no-store");
    CHECK(!result.body.empty() && result.body.back() == '\n');

    json::Value report;
    CHECK(json::parse(result.body, report, error));
    CHECK(report.type == json::Value::Type::Object);
    CHECK(report.find("generatedAt") != nullptr);
    int window = 0;
    CHECK(report.find("windowSec") != nullptr && report.find("windowSec")->asInt(window));
    CHECK_INT(window, 1);
    const json::Value* service = report.find("service");
    CHECK(service != nullptr);
    bool root = false;
    CHECK(service->find("root") != nullptr && service->find("root")->asBool(root));
    CHECK(root);
    std::string token;
    CHECK(report.find("stopToken") != nullptr && report.find("stopToken")->asString(token));
    CHECK_INT(token.size(), 32);
    const json::Value* battery = report.find("battery");
    CHECK(battery != nullptr);
    CHECK(battery->find("temperature") != nullptr);
    CHECK(battery->find("temperature")->type == json::Value::Type::Number);
    int notAnInt = 0;
    CHECK(!battery->find("temperature")->asInt(notAnInt));  // 38.5 不能被当成 int
    CHECK_DOUBLE(battery->find("temperature")->number, 38.5);
    const json::Value* sensors = report.find("sensors");
    CHECK(sensors != nullptr && sensors->type == json::Value::Type::Array);
    CHECK_INT(sensors->items.size(), 3);
    const json::Value* findings = report.find("findings");
    CHECK(findings != nullptr && findings->items.size() == 1);
    std::string level;
    CHECK(findings->items[0].find("level")->asString(level));
    CHECK_TEXT(level, "ok");
    std::string logText;
    CHECK(report.find("log") != nullptr && report.find("log")->asString(logText));
    CHECK(logText.find("MagicPower 发热自检") != std::string::npos);

    // 5.1) /api/status：首页状态栏。等后台采样线程产出一份结果。
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    CHECK(client.send(requestText("GET", "/api/status")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 200);
    CHECK_TEXT(result.headers["content-type"], "application/json; charset=utf-8");
    CHECK_TEXT(result.headers["cache-control"], "no-store");
    CHECK(json::parse(result.body, report, error));
    CHECK(!result.body.empty() && result.body.back() == '\n');
    const json::Value* cpuStatus = report.find("cpu");
    CHECK(cpuStatus != nullptr);
    bool cpuAvailable = false;
    CHECK(cpuStatus->find("available") != nullptr &&
          cpuStatus->find("available")->asBool(cpuAvailable));
    CHECK(cpuAvailable);
    CHECK(cpuStatus->find("usedPercent") != nullptr &&
          cpuStatus->find("usedPercent")->type == json::Value::Type::Number);
    CHECK_DOUBLE(cpuStatus->find("usedPercent")->number, 0);  // 夹具里 /proc/stat 不变
    const json::Value* statusBattery = report.find("battery");
    CHECK(statusBattery != nullptr);
    CHECK_DOUBLE(statusBattery->find("temperature")->number, 38.5);
    int statusCapacity = 0;
    CHECK(statusBattery->find("capacity")->asInt(statusCapacity));
    CHECK_INT(statusCapacity, 48);
    std::string statusText;
    CHECK(statusBattery->find("status")->asString(statusText));
    CHECK_TEXT(statusText, "Discharging");

    // 每核占用 + 单核频率。
    const json::Value* cores = cpuStatus->find("cores");
    CHECK(cores != nullptr && cores->type == json::Value::Type::Array);
    CHECK_INT(cores->items.size(), 1);
    int coreId = -1;
    CHECK(cores->items[0].find("id")->asInt(coreId));
    CHECK_INT(coreId, 0);
    long long coreFreq = 0;
    CHECK(cores->items[0].find("curFreqKHz")->type == json::Value::Type::Number);
    coreFreq = static_cast<long long>(cores->items[0].find("curFreqKHz")->number);
    CHECK_INT(coreFreq, 1900800);
    CHECK(cores->items[0].find("temperature") != nullptr);
    CHECK_DOUBLE(cores->items[0].find("temperature")->number, 52.3);

    // 柱状图用的每核历史：数组、只存数字，长度不超过 5。
    const json::Value* coreHistory = cores->items[0].find("usedHistory");
    CHECK(coreHistory != nullptr && coreHistory->type == json::Value::Type::Array);
    CHECK(!coreHistory->items.empty() &&
          coreHistory->items.size() <= kCoreHistorySeconds);
    for (const json::Value& point : coreHistory->items) {
        CHECK(point.type == json::Value::Type::Number);
        CHECK_DOUBLE(point.number, 0);  // 夹具里 /proc/stat 不变
    }

    // 调频组。
    const json::Value* clusters = cpuStatus->find("clusters");
    CHECK(clusters != nullptr && clusters->type == json::Value::Type::Array);
    CHECK_INT(clusters->items.size(), 1);
    std::string clusterName;
    CHECK(clusters->items[0].find("name")->asString(clusterName));
    CHECK_TEXT(clusterName, "CPU 0–5");
    CHECK_INT(static_cast<long long>(clusters->items[0].find("curFreqKHz")->number), 2496000);
    CHECK_INT(static_cast<long long>(clusters->items[0].find("hwMaxFreqKHz")->number), 3628800);

    // 电池补充字段与容量换算。
    int designMah = 0;
    int fullMah = 0;
    int remainMah = 0;
    CHECK(statusBattery->find("designCapacityMah")->asInt(designMah));
    CHECK_INT(designMah, 12070);
    CHECK(statusBattery->find("fullCapacityMah")->asInt(fullMah));
    CHECK_INT(fullMah, 12745);
    CHECK(statusBattery->find("currentCapacityMah")->asInt(remainMah));
    CHECK_INT(remainMah, 6118);  // 48% × 12745
    CHECK_DOUBLE(statusBattery->find("voltage")->number, 3.63);
    CHECK_DOUBLE(statusBattery->find("power")->number, 3.63 * 0.45);
    int healthPercent = 0;
    CHECK(statusBattery->find("healthPercent")->asInt(healthPercent));
    CHECK_INT(healthPercent, 100);
    int cycles = 0;
    CHECK(statusBattery->find("cycleCount")->asInt(cycles));
    CHECK_INT(cycles, 25);

    // 温度列表。
    const json::Value* statusSensors = report.find("sensors");
    CHECK(statusSensors != nullptr && statusSensors->items.size() == 3);

    // 屏幕：亮度可读，系统能耗在测试环境不可用。
    const json::Value* screen = report.find("screen");
    CHECK(screen != nullptr);
    int brightnessPercent = -1;
    CHECK(screen->find("brightnessPercent")->asInt(brightnessPercent));
    CHECK_INT(brightnessPercent, 41);
    bool screenPower = true;
    CHECK(screen->find("hasPower")->asBool(screenPower));
    CHECK(!screenPower);
    int screenWindow = 0;
    CHECK(screen->find("windowMinutes")->asInt(screenWindow));
    CHECK_INT(screenWindow, 60);

    // 充电功率：测试环境没有真实电池采样，不可用且空点。
    const json::Value* power = report.find("chargePower");
    CHECK(power != nullptr);
    bool powerAvailable = true;
    CHECK(power->find("available")->asBool(powerAvailable));
    CHECK(!powerAvailable);
    CHECK(power->find("points") != nullptr && power->find("points")->items.empty());

    // 掉电曲线：测试环境没有 dumpsys，不可用且空点。
    const json::Value* discharge = report.find("dischargeCurve");
    CHECK(discharge != nullptr);
    bool dischargeAvailable = true;
    CHECK(discharge->find("available")->asBool(dischargeAvailable));
    CHECK(!dischargeAvailable);
    CHECK(discharge->find("points") != nullptr && discharge->find("points")->items.empty());

    // 5.2) /api/usage：测试环境没有系统 provider，结构仍要完整（7 天、汇总字段）。
    CHECK(client.send(requestText("GET", "/api/usage")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 200);
    CHECK_TEXT(result.headers["content-type"], "application/json; charset=utf-8");
    CHECK(json::parse(result.body, report, error));
    const json::Value* usageAvailable = report.find("available");
    CHECK(usageAvailable != nullptr && usageAvailable->type == json::Value::Type::Bool);
    const json::Value* usageRange = report.find("range");
    CHECK(usageRange != nullptr);
    CHECK(usageRange->find("days") != nullptr);
    const json::Value* usageDays = report.find("days");
    CHECK(usageDays != nullptr && usageDays->items.size() == 7);
    CHECK(usageDays->items[0].find("label") != nullptr);
    const json::Value* usageSlope = report.find("slope");
    CHECK(usageSlope != nullptr && usageSlope->type == json::Value::Type::Object);
    CHECK(usageSlope->find("all") != nullptr);
    CHECK(usageSlope->find("steepest") != nullptr);
    const json::Value* usageSummary = report.find("summary");
    CHECK(usageSummary != nullptr);
    CHECK(usageSummary->find("capacityMah") != nullptr);
    CHECK(usageSummary->find("avgScreenMs") != nullptr);
    CHECK(usageSummary->find("busiest") != nullptr);

    // 6) /api/check 的 window 参数越界时回落到 5 秒。
    CHECK(client.send(requestText("GET", "/api/check?window=99")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 200);
    CHECK(json::parse(result.body, report, error));
    CHECK(report.find("windowSec")->asInt(window));
    CHECK_INT(window, 5);

    // 7) /api/stop 的校验链。
    CHECK(client.send(requestText("GET", "/api/stop")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 405);
    CHECK_TEXT(result.headers["allow"], "POST");
    CHECK(result.body.find("只接受 POST") != std::string::npos);

    CHECK(client.send(requestText("POST", "/api/stop", "notjson")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 400);
    CHECK(result.body.find("请求格式错误") != std::string::npos);

    CHECK(client.send(requestText("POST", "/api/stop", "{\"pid\":\"12\",\"token\":\"x\"}")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 400);
    CHECK(result.body.find("请求格式错误") != std::string::npos);

    CHECK(client.send(requestText("POST", "/api/stop", "{\"pid\":12,\"token\":\"bad\"}")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 403);
    CHECK(result.body.find("校验令牌无效") != std::string::npos);

    // 令牌正确、但 PID 不在最近一次检查名单里：403，且绝不会真的去 kill。
    std::string stopBody =
        "{\"pid\":999999,\"mode\":\"kill\",\"token\":\"" + token + "\",\"force\":false}";
    CHECK(client.send(requestText("POST", "/api/stop", stopBody)));
    CHECK(client.read(result));
    CHECK_INT(result.status, 403);
    CHECK(result.body.find("该 PID 不在最近一次检查的可疑名单里") != std::string::npos);

    // 8) /api/procs 与 /api/procs/stop 的校验链。
    CHECK(client.send(requestText("POST", "/api/procs")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 405);
    CHECK_TEXT(result.body, "只接受 GET\n");
    CHECK_TEXT(result.headers["allow"], "GET");

    CHECK(client.send(requestText("GET", "/api/procs")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 200);
    CHECK(json::parse(result.body, report, error));
    const json::Value* procs = report.find("procs");
    CHECK(procs != nullptr && procs->type == json::Value::Type::Array);
    CHECK_INT(procs->items.size(), 1);
    const json::Value& proc = procs->items[0];
    int pid = 0;
    CHECK(proc.find("pid")->asInt(pid));
    CHECK_INT(pid, 4242);
    std::string name;
    CHECK(proc.find("name")->asString(name));
    CHECK_TEXT(name, "fake/proc");
    int threads = 0;
    CHECK(proc.find("threads")->asInt(threads));
    CHECK_INT(threads, 4);
    CHECK_DOUBLE(proc.find("rssMb")->number, 0.9765625);
    bool system = true;
    CHECK(proc.find("system")->asBool(system));
    CHECK(!system);
    std::string procToken;
    CHECK(report.find("token")->asString(procToken));
    CHECK_INT(procToken.size(), 32);

    CHECK(client.send(requestText("POST", "/api/procs/stop",
                                  "{\"pid\":4242,\"token\":\"bad\"}")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 403);
    CHECK(result.body.find("校验令牌无效") != std::string::npos);

    CHECK(client.send(requestText("POST", "/api/procs/stop",
                                  "{\"pid\":999999,\"token\":\"" + procToken + "\"}")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 403);
    CHECK(result.body.find("该进程不在最近一次列表里") != std::string::npos);

    // 9) 未知接口按静态资源处理，返回 404。
    CHECK(client.send(requestText("GET", "/api/unknown")));
    CHECK(client.read(result));
    CHECK_INT(result.status, 404);
    CHECK_TEXT(result.body, "404 page not found\n");

    // 10) 请求头超过 32 KiB：431 并关闭连接。
    {
        TestClient oversized(port);
        CHECK(oversized.connectSocket());
        std::string big = "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Big: ";
        big.append(40 * 1024, 'a');
        big += "\r\n\r\n";
        CHECK(oversized.send(big));
        CHECK(oversized.read(result, false));
        CHECK_INT(result.status, 431);
    }

    // 11) 请求体超过 1 MiB：413，不读取 body 直接拒绝。
    {
        TestClient hugeBody(port);
        CHECK(hugeBody.connectSocket());
        CHECK(hugeBody.send("POST /api/stop HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                            "Content-Length: 2000000\r\n\r\n"));
        CHECK(hugeBody.read(result, false));
        CHECK_INT(result.status, 413);
    }

    // 12) 流水线：一次发送两个请求，按顺序读回两个响应。
    {
        TestClient pipelined(port);
        CHECK(pipelined.connectSocket());
        CHECK(pipelined.send(requestText("GET", "/app.js") + requestText("GET", "/style.css")));
        CHECK(pipelined.read(result));
        CHECK_INT(result.status, 200);
        CHECK_TEXT(result.body, std::string(appJs->content));
        CHECK(pipelined.read(result));
        CHECK_INT(result.status, 200);
        CHECK_TEXT(result.body, std::string(style->content));
    }

    // 13) 畸形请求行：400 并关闭连接。
    TestClient broken(port);
    CHECK(broken.connectSocket());
    CHECK(broken.send("GARBAGE\r\n\r\n"));
    CHECK(broken.read(result));
    CHECK_INT(result.status, 400);

    // 14) Connection: close 之后连接确实关闭。
    TestClient closing(port);
    CHECK(closing.connectSocket());
    CHECK(closing.send(requestText("GET", "/", "", "close")));
    CHECK(closing.read(result));
    CHECK_INT(result.status, 200);
    CHECK_TEXT(result.headers["connection"], "close");
}

// ---------- 手机使用数据 ----------

void testUsageParsing() {
    const std::string historyOutput =
        "Row: 0 date=1796140800000, name=tv.danmaku.bili, forepower=167958, backpower=227, foretime=485989\n"
        "Row: 1 date=1796140800000, name=display, forepower=84377, backpower=0, foretime=0\n"
        "No result found.\n";
    std::vector<UsageHistoryRow> history;
    CHECK(parseUsageHistory(historyOutput, history));
    CHECK_INT(history.size(), 2);
    CHECK_TEXT(history[0].name, "tv.danmaku.bili");
    CHECK_DOUBLE(history[0].forePower, 167958.0);
    CHECK_INT(history[0].foreTimeMs, 485989);
    CHECK_TEXT(history[1].name, "display");

    const std::string levelOutput =
        "Row: 0 date=1796140800000, level=68, charge=true\n"
        "Row: 1 date=1796142600000, level=80, charge=false\n";
    std::vector<UsageLevelRow> levels;
    CHECK(parseUsageLevels(levelOutput, levels));
    CHECK_INT(levels.size(), 2);
    CHECK(levels[0].charging);
    CHECK_INT(levels[0].level, 68);
    CHECK(!levels[1].charging);
    CHECK_INT(levels[1].level, 80);

    const std::string screenOutput =
        "Row: 0 ontime=1796165785889, offtime=1796174484542\n";
    std::vector<UsageScreenSession> screens;
    CHECK(parseScreenSessions(screenOutput, screens));
    CHECK_INT(screens.size(), 1);
    CHECK_INT(screens[0].offMs - screens[0].onMs, 8698653);

    // 空输出/无关行不能误判成有数据。
    std::vector<UsageHistoryRow> none;
    CHECK(!parseUsageHistory("No result found.\n", none));
    CHECK(none.empty());
}

void testUsageReport() {
    const int64_t nowMs = static_cast<int64_t>(std::time(nullptr)) * 1000;
    UsageReport empty = computeUsageReport(nowMs, 10000, {}, {}, {});
    CHECK_INT(empty.days.size(), 7);
    CHECK(!empty.available);
    CHECK_INT(empty.busiestDay, -1);
    CHECK_INT(empty.days[0].date.size(), 10);

    const int64_t day0 = empty.days[0].dayStartMs;
    const int64_t day1 = empty.days[1].dayStartMs;
    const int64_t day2 = empty.days[2].dayStartMs;
    const int64_t day3 = empty.days[3].dayStartMs;
    const int64_t hour = 3600000LL;

    std::vector<UsageHistoryRow> history = {
        {day1 + hour, "com.a", 3600, 0, hour},
        {day1 + 2 * hour, "com.a", 3600, 0, hour},
        {day2 + hour, "com.b", 1800, 0, hour},
    };
    std::vector<UsageLevelRow> levels = {
        {day0, 60, false},
        {day0 + 1800000, 59, false},
        {day3 + hour, 50, true},
        {day3 + hour + 1800000, 51, true},
        {day3 + 2 * hour, 52, false},
    };
    std::vector<UsageScreenSession> screens = {
        {day0 + 10 * hour, day0 + 12 * hour},
        {day0 + 20 * hour, day0 + 21 * hour},
    };

    UsageReport report = computeUsageReport(nowMs, 10000, history, levels, screens);
    CHECK(report.available);
    CHECK_INT(report.days.size(), 7);
    CHECK_INT(report.days[0].screenOnMs, 3 * hour);
    CHECK_INT(report.days[1].foregroundMs, 2 * hour);
    CHECK_DOUBLE(report.days[1].energyMah, 2.0);
    CHECK_INT(report.days[2].foregroundMs, hour);
    CHECK_DOUBLE(report.days[2].energyMah, 0.5);
    CHECK_INT(report.days[0].levelStart, 60);
    CHECK_INT(report.days[0].levelEnd, 59);
    CHECK_INT(report.days[0].levelMin, 59);
    CHECK_INT(report.days[0].levelMax, 60);
    CHECK_INT(report.days[3].chargeMs, hour);
    CHECK_INT(report.busiestDay, 1);
    CHECK_INT(report.lightestDay, 2);
    CHECK_INT(report.levels.size(), 5);

    CHECK_INT(report.apps.size(), 2);
    CHECK_TEXT(report.apps[0].name, "com.a");
    CHECK_INT(report.apps[0].foregroundMs, 2 * hour);
    CHECK_DOUBLE(report.apps[0].energyMah, 2.0);
    CHECK_TEXT(report.apps[1].name, "com.b");
    CHECK_DOUBLE(report.apps[1].energyMah, 0.5);

    // 日均：(2.0 + 0.5) mAh / 7 天 = 0.4（保留 0.1）。
    CHECK_DOUBLE(report.avgEnergyMah, 0.4);
    CHECK_DOUBLE(report.dailyPercent, 0.0);
    CHECK_INT(report.avgScreenMs, 1542857);

    // 放电斜率：只有 day0 的 60→59（半小时掉 1%，息屏）计入；day3 在充电，排除。
    CHECK_DOUBLE(report.dischargePercentPerHour, 2.0);
    CHECK_DOUBLE(report.screenOffPercentPerHour, 2.0);
    CHECK_DOUBLE(report.screenOnPercentPerHour, 0.0);
    CHECK_DOUBLE(report.dischargeHours, 0.5);
    CHECK_DOUBLE(report.days[0].dischargePercentPerHour, 2.0);
    CHECK(report.days[1].dischargePercentPerHour < 0);
    CHECK_INT(report.fastestDay, 0);
    CHECK_INT(report.slowestDay, 0);
    CHECK_DOUBLE(report.steepest.rate, 2.0);
    CHECK_INT(report.steepest.startMs, day0);
    // 按天拆开：当天掉电 1%，只有息屏区间，亮屏斜率因不足 0.5h 记为无数据。
    CHECK_DOUBLE(report.days[0].dropPercent, 1.0);
    CHECK(report.days[0].screenOnRate < 0);
    CHECK_DOUBLE(report.days[0].screenOffRate, 2.0);
    CHECK_INT(report.maxDropDay, 0);
    CHECK_INT(report.minDropDay, 0);
    CHECK_INT(report.steepest.endMs, day0 + 1800000);
    CHECK(!report.steepest.screenOn);
}

// ---------- 主函数 ----------

void runTest(const char* name, void (*function)()) {
    std::printf("== %s\n", name);
    int before = gFailures;
    function();
    CHECK(gFailures == before);
    if (gFailures != before) std::printf("   ^ 失败\n");
}

}  // namespace

int main() {
    runTest("字符串与整数解析", testStrutil);
    runTest("/proc 与 /sys 解析", testFiles);
    runTest("Top 进程统计", testCollectTop);
    runTest("首页 CPU 状态", testCpuStatus);
    runTest("CPU 状态后台采样", testCpuStatusSampler);
    runTest("电池容量与调频组", testBatteryExtrasAndClusters);
    runTest("屏幕亮度与系统能耗", testScreen);
    runTest("掉电曲线解析", testDischargeCurve);
    runTest("充电功率记录", testChargePowerRecorder);
    runTest("手机使用数据解析", testUsageParsing);
    runTest("手机使用数据汇总", testUsageReport);
    runTest("判定逻辑", testJudge);
    runTest("文本与 JSON 与 Go 版本一致", testGoldenOutputs);
    runTest("JSON 写入", testJsonWriter);
    runTest("JSON 解析", testJsonParser);
    runTest("停止策略", testStopPolicy);
    runTest("停止进程信号", testStopProcess);
    runTest("命令执行", testRunCommand);
    runTest("HTTP 接口", testHttp);

    std::printf("\n%d 项检查，%d 项失败\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
