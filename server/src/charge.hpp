#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "paths.hpp"

// 系统记录的电量变化点：BatteryStats 的 Battery History 里最后一次放电区间。
// 历史行是系统自己记的（每次电量变化一条），不做本地插值。
struct LevelPoint {
    int64_t timeMs = 0;
    int percent = 0;
};

// 解析 `dumpsys batterystats --history` 的输出，返回最后一次连续放电区间。
// nowMs 用来补年份（历史行里没有年份）。
std::vector<LevelPoint> parseDischargeHistory(const std::string& output, int64_t nowMs);

// 执行 dumpsys 并解析；失败时返回空。
std::vector<LevelPoint> readDischargeHistory(const Root& root);
