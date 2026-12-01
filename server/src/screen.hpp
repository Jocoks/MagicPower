#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "paths.hpp"

// 屏幕亮度 + 系统统计的屏幕功耗。
//
// 屏幕功耗不是电流表实测：Android / 厂商都不提供面板瞬时功率，这里用系统管家
// smartpowerprovider 里 display 的小时级能耗行，取最近一个统计窗口的能耗除以时长。
// LSPosed 模块给耗电排行标注屏幕功率时用的就是这份数据与同一个换算公式。
struct ScreenStatus {
    int brightnessPercent = -1;  // -1 表示读不到亮度
    bool hasPower = false;
    double watts = 0;
    int windowMinutes = 60;
};

struct DisplayEnergyRow {
    int64_t date = 0;  // 毫秒时间戳
    double fore = 0;
    double back = 0;
};

// 解析 `content query` 的输出，例如：
//   Row: 0 name=display, date=1796081400000, forepower=228335, backpower=0
std::vector<DisplayEnergyRow> parseDisplayEnergyRows(const std::string& output);

// 与 LSPosed 模块同一公式：energy * 3.6 / windowMs。
double averageScreenWatts(const std::vector<DisplayEnergyRow>& rows, int64_t windowMs);

ScreenStatus readScreenStatus(const Root& root);
