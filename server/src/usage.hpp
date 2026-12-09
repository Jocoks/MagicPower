#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "paths.hpp"

// 「手机使用数据」页的数据：都是系统管家 smartpowerprovider 的 7 天统计，
// 用 root 执行 `content query` 读取，不做本地估算。
//
//   batterystatisticshistorysevendays  每小时、每应用的耗电（mA·s）与前台时长（ms）
//   batterystatisticslevel             每 30 分钟的电量与充电状态
//   screenontime                       亮屏区间
struct UsageHistoryRow {
    int64_t dateMs = 0;
    std::string name;
    double forePower = 0;   // mA·s
    double backPower = 0;   // mA·s
    int64_t foreTimeMs = 0;
};

struct UsageLevelRow {
    int64_t dateMs = 0;
    int level = 0;
    bool charging = false;
};

struct UsageScreenSession {
    int64_t onMs = 0;
    int64_t offMs = 0;
};

struct UsageDay {
    int64_t dayStartMs = 0;
    std::string date;      // 2026-12-02
    std::string label;     // 12-02
    std::string weekday;   // 周三
    int64_t screenOnMs = 0;
    int64_t foregroundMs = 0;
    double energyMah = 0;
    int64_t chargeMs = 0;
    int levelStart = -1;
    int levelEnd = -1;
    int levelMin = -1;
    int levelMax = -1;
    bool hasLevel = false;
    bool hasUsage = false;
    double dischargePercentPerHour = -1;  // 当天放电区间的平均斜率；没有放电区间时为 -1
    double dropPercent = 0;               // 当天放电区间累计掉电（百分点）
    double screenOnRate = -1;             // 当天亮屏放电斜率 %/h；亮屏不足 0.5h 为 -1
    double screenOffRate = -1;            // 当天息屏放电斜率 %/h；息屏不足 0.5h 为 -1
    double screenOnHours = 0;
    double screenOffHours = 0;
};

struct UsageApp {
    std::string name;
    int64_t foregroundMs = 0;
    double energyMah = 0;
};

struct UsageLevelPoint {
    int64_t timeMs = 0;
    int level = 0;
    bool charging = false;
};

// 最陡的一段放电（相邻两个电量点之间）。
struct UsageSteepest {
    int64_t startMs = 0;
    int64_t endMs = 0;
    double drop = 0;   // 百分点
    double rate = 0;   // %/h
    bool screenOn = false;
};

struct UsageReport {
    bool available = false;
    int64_t startMs = 0;
    int64_t endMs = 0;
    double capacityMah = 0;
    std::vector<UsageDay> days;        // 7 天，旧 → 新
    std::vector<UsageLevelPoint> levels;
    std::vector<UsageApp> apps;        // 前台时长前几名
    double avgScreenMs = 0;
    double avgForegroundMs = 0;
    double avgEnergyMah = 0;
    double dailyPercent = 0;
    double fullBatteryHours = 0;       // 容量 / 日均耗电
    double screenHoursFromFull = 0;    // 容量 / 每小时亮屏耗电
    int busiestDay = -1;
    int lightestDay = -1;

    // 电量曲线斜率：只统计两端都非充电、且电量不上升的区间。
    double dischargePercentPerHour = 0;
    double screenOnPercentPerHour = 0;
    double screenOffPercentPerHour = 0;
    double dischargeHours = 0;
    int fastestDay = -1;
    int slowestDay = -1;
    int maxDropDay = -1;
    int minDropDay = -1;
    UsageSteepest steepest;
};

// 解析 `content query` 的输出（形如 `Row: 0 date=... name=...`）。
bool parseUsageHistory(const std::string& output, std::vector<UsageHistoryRow>& rows);
bool parseUsageLevels(const std::string& output, std::vector<UsageLevelRow>& rows);
bool parseScreenSessions(const std::string& output, std::vector<UsageScreenSession>& rows);

// nowMs 之前的 7 个完整日（不含今天），逐日汇总。capacityMah 为 0 时不算百分比/续航。
UsageReport computeUsageReport(int64_t nowMs, double capacityMah,
                               const std::vector<UsageHistoryRow>& history,
                               const std::vector<UsageLevelRow>& levels,
                               const std::vector<UsageScreenSession>& screens);

// 查询三张系统表并汇总；任何一张表读不到都不影响其余数据。
UsageReport readUsageReport(const Root& root, int64_t nowMs, double capacityMah);

// /api/usage 的 JSON（与前端字段一一对应）。
std::string usageJson(const UsageReport& report);
