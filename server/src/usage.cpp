#include "usage.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <map>
#include <thread>

#include "json.hpp"

#include "procs.hpp"
#include "strutil.hpp"

namespace {

constexpr int kDays = 7;
constexpr const char* kAuthority = "content://com.hihonor.android.smartpowerprovider";

int64_t localMidnight(int64_t ms) {
    const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
    std::tm tm {};
    localtime_r(&seconds, &tm);
    tm.tm_hour = 0;
    tm.tm_min = 0;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return static_cast<int64_t>(std::mktime(&tm)) * 1000;
}

int64_t addDays(int64_t dayStartMs, int delta) {
    const std::time_t seconds = static_cast<std::time_t>(dayStartMs / 1000);
    std::tm tm {};
    localtime_r(&seconds, &tm);
    tm.tm_mday += delta;
    tm.tm_isdst = -1;
    return static_cast<int64_t>(std::mktime(&tm)) * 1000;
}

std::string formatLocal(int64_t ms, const char* pattern) {
    const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
    std::tm tm {};
    localtime_r(&seconds, &tm);
    char buffer[32] = {0};
    std::strftime(buffer, sizeof buffer, pattern, &tm);
    return buffer;
}


std::string nowText() {
    const std::time_t now = std::time(nullptr);
    std::tm tm {};
    localtime_r(&now, &tm);
    char buffer[32] = {0};
    std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S", &tm);
    return buffer;
}

std::string weekdayText(int64_t ms) {
    static const char* kNames[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
    const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
    std::tm tm {};
    localtime_r(&seconds, &tm);
    const int index = tm.tm_wday;
    return (index >= 0 && index < 7) ? kNames[index] : "";
}

// 解析一行 `Row: 12 date=..., name=..., ...`。字符串值可能带引号。
bool parseContentLine(const std::string& line, std::map<std::string, std::string>& fields) {
    const std::string prefix = "Row: ";
    if (!strutil::startsWith(line, prefix)) return false;

    size_t pos = prefix.size();
    while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9') ++pos;
    if (pos >= line.size() || line[pos] != ' ') return false;
    ++pos;

    while (pos < line.size()) {
        while (pos < line.size() && line[pos] == ' ') ++pos;
        if (pos >= line.size()) break;
        const size_t equal = line.find('=', pos);
        if (equal == std::string::npos) break;
        const std::string key = strutil::trim(line.substr(pos, equal - pos));
        size_t valueStart = equal + 1;
        size_t valueEnd = valueStart;
        if (valueStart < line.size() && line[valueStart] == '"') {
            ++valueStart;
            valueEnd = line.find('"', valueStart);
            if (valueEnd == std::string::npos) valueEnd = line.size();
            fields[key] = line.substr(valueStart, valueEnd - valueStart);
            const size_t comma = line.find(',', valueEnd);
            pos = comma == std::string::npos ? line.size() : comma + 1;
        } else {
            const size_t comma = line.find(',', valueStart);
            valueEnd = comma == std::string::npos ? line.size() : comma;
            fields[key] = strutil::trim(line.substr(valueStart, valueEnd - valueStart));
            pos = comma == std::string::npos ? line.size() : comma + 1;
        }
    }
    return !fields.empty();
}

double parseNumber(const std::string& text) {
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    return (end && end != text.c_str()) ? value : 0.0;
}

int64_t parseInt(const std::string& text) {
    return strutil::parseInt64(strutil::trim(text)).value_or(0);
}

struct AppAggregate {
    int64_t foregroundMs = 0;
    double energyMah = 0;
};

std::string usageJsonImpl(const UsageReport& report) {
    std::string body;
    body.reserve(2048 + report.levels.size() * 40);

    body += "{\"ts\":";
    json::writeString(body, nowText());
    body += ",\"available\":";
    json::writeBool(body, report.available);
    body += ",\"range\":{\"startMs\":";
    json::writeInt(body, report.startMs);
    body += ",\"endMs\":";
    json::writeInt(body, report.endMs);
    body += ",\"start\":";
    json::writeString(body, report.days.empty() ? std::string() : report.days.front().date);
    body += ",\"end\":";
    json::writeString(body, report.days.empty() ? std::string() : report.days.back().date);
    body += ",\"days\":";
    json::writeInt(body, static_cast<int64_t>(report.days.size()));
    body += "}";

    body += ",\"summary\":{\"avgScreenMs\":";
    json::writeNumber(body, report.avgScreenMs);
    body += ",\"avgForegroundMs\":";
    json::writeNumber(body, report.avgForegroundMs);
    body += ",\"avgEnergyMah\":";
    json::writeNumber(body, report.avgEnergyMah);
    body += ",\"capacityMah\":";
    json::writeNumber(body, report.capacityMah);
    body += ",\"dailyPercent\":";
    json::writeNumber(body, report.dailyPercent);
    body += ",\"fullBatteryHours\":";
    json::writeNumber(body, report.fullBatteryHours);
    body += ",\"screenHoursFromFull\":";
    json::writeNumber(body, report.screenHoursFromFull);
    body += ",\"busiest\":";
    json::writeInt(body, report.busiestDay);
    body += ",\"lightest\":";
    json::writeInt(body, report.lightestDay);
    body += "}";

    body += ",\"slope\":{\"all\":";
    json::writeNumber(body, report.dischargePercentPerHour);
    body += ",\"screenOn\":";
    json::writeNumber(body, report.screenOnPercentPerHour);
    body += ",\"screenOff\":";
    json::writeNumber(body, report.screenOffPercentPerHour);
    body += ",\"hours\":";
    json::writeNumber(body, report.dischargeHours);
    body += ",\"fastest\":";
    json::writeInt(body, report.fastestDay);
    body += ",\"slowest\":";
    json::writeInt(body, report.slowestDay);
    body += ",\"maxDrop\":";
    json::writeInt(body, report.maxDropDay);
    body += ",\"minDrop\":";
    json::writeInt(body, report.minDropDay);
    body += ",\"steepest\":{\"startMs\":";
    json::writeInt(body, report.steepest.startMs);
    body += ",\"endMs\":";
    json::writeInt(body, report.steepest.endMs);
    body += ",\"drop\":";
    json::writeNumber(body, report.steepest.drop);
    body += ",\"rate\":";
    json::writeNumber(body, report.steepest.rate);
    body += ",\"screenOn\":";
    json::writeBool(body, report.steepest.screenOn);
    body += "}}";

    body += ",\"days\":[";
    for (size_t i = 0; i < report.days.size(); ++i) {
        const UsageDay& day = report.days[i];
        if (i > 0) body.push_back(',');
        body += "{\"startMs\":";
        json::writeInt(body, day.dayStartMs);
        body += ",\"date\":";
        json::writeString(body, day.date);
        body += ",\"label\":";
        json::writeString(body, day.label);
        body += ",\"weekday\":";
        json::writeString(body, day.weekday);
        body += ",\"screenMs\":";
        json::writeInt(body, day.screenOnMs);
        body += ",\"foregroundMs\":";
        json::writeInt(body, day.foregroundMs);
        body += ",\"energyMah\":";
        json::writeNumber(body, day.energyMah);
        body += ",\"chargeMs\":";
        json::writeInt(body, day.chargeMs);
        body += ",\"levelStart\":";
        json::writeInt(body, day.levelStart);
        body += ",\"levelEnd\":";
        json::writeInt(body, day.levelEnd);
        body += ",\"levelMin\":";
        json::writeInt(body, day.levelMin);
        body += ",\"levelMax\":";
        json::writeInt(body, day.levelMax);
        body += ",\"hasLevel\":";
        json::writeBool(body, day.hasLevel);
        body += ",\"hasUsage\":";
        json::writeBool(body, day.hasUsage);
        body += ",\"dischargeRate\":";
        json::writeNumber(body, day.dischargePercentPerHour > 0 ? day.dischargePercentPerHour : 0);
        body += ",\"dropPercent\":";
        json::writeNumber(body, day.dropPercent);
        body += ",\"screenOnRate\":";
        json::writeNumber(body, day.screenOnRate > 0 ? day.screenOnRate : 0);
        body += ",\"screenOffRate\":";
        json::writeNumber(body, day.screenOffRate > 0 ? day.screenOffRate : 0);
        body += ",\"screenOnHours\":";
        json::writeNumber(body, day.screenOnHours);
        body += ",\"screenOffHours\":";
        json::writeNumber(body, day.screenOffHours);
        body += "}";
    }
    body += "]";

    body += ",\"levels\":[";
    for (size_t i = 0; i < report.levels.size(); ++i) {
        if (i > 0) body.push_back(',');
        body += "{\"t\":";
        json::writeInt(body, report.levels[i].timeMs);
        body += ",\"level\":";
        json::writeInt(body, report.levels[i].level);
        body += ",\"charging\":";
        json::writeBool(body, report.levels[i].charging);
        body += "}";
    }
    body += "]";

    body += ",\"apps\":[";
    for (size_t i = 0; i < report.apps.size(); ++i) {
        if (i > 0) body.push_back(',');
        body += "{\"name\":";
        json::writeString(body, report.apps[i].name);
        body += ",\"foregroundMs\":";
        json::writeInt(body, report.apps[i].foregroundMs);
        body += ",\"energyMah\":";
        json::writeNumber(body, report.apps[i].energyMah);
        body += "}";
    }
    body += "]}\n";
    return body;
}


}  // namespace

bool parseUsageHistory(const std::string& output, std::vector<UsageHistoryRow>& rows) {
    rows.clear();
    for (const std::string& line : strutil::splitChar(output, '\n')) {
        std::map<std::string, std::string> fields;
        if (!parseContentLine(line, fields)) continue;
        auto date = fields.find("date");
        if (date == fields.end()) continue;
        UsageHistoryRow row;
        row.dateMs = parseInt(date->second);
        row.name = fields.count("name") ? fields["name"] : std::string();
        row.forePower = parseNumber(fields.count("forepower") ? fields["forepower"] : "0");
        row.backPower = parseNumber(fields.count("backpower") ? fields["backpower"] : "0");
        row.foreTimeMs = parseInt(fields.count("foretime") ? fields["foretime"] : "0");
        if (row.dateMs > 0) rows.push_back(std::move(row));
    }
    return !rows.empty();
}

bool parseUsageLevels(const std::string& output, std::vector<UsageLevelRow>& rows) {
    rows.clear();
    for (const std::string& line : strutil::splitChar(output, '\n')) {
        std::map<std::string, std::string> fields;
        if (!parseContentLine(line, fields)) continue;
        auto date = fields.find("date");
        if (date == fields.end()) continue;
        UsageLevelRow row;
        row.dateMs = parseInt(date->second);
        row.level = static_cast<int>(parseInt(fields.count("level") ? fields["level"] : "0"));
        row.charging = fields.count("charge") && fields["charge"] == "true";
        if (row.dateMs > 0) rows.push_back(row);
    }
    return !rows.empty();
}

bool parseScreenSessions(const std::string& output, std::vector<UsageScreenSession>& rows) {
    rows.clear();
    for (const std::string& line : strutil::splitChar(output, '\n')) {
        std::map<std::string, std::string> fields;
        if (!parseContentLine(line, fields)) continue;
        auto on = fields.find("ontime");
        auto off = fields.find("offtime");
        if (on == fields.end() || off == fields.end()) continue;
        UsageScreenSession session;
        session.onMs = parseInt(on->second);
        session.offMs = parseInt(off->second);
        if (session.onMs > 0 && session.offMs > session.onMs) rows.push_back(session);
    }
    return !rows.empty();
}

UsageReport computeUsageReport(int64_t nowMs, double capacityMah,
                               const std::vector<UsageHistoryRow>& history,
                               const std::vector<UsageLevelRow>& levels,
                               const std::vector<UsageScreenSession>& screens) {
    UsageReport report;
    report.capacityMah = capacityMah > 0 ? capacityMah : 0;
    const int64_t today = localMidnight(nowMs);
    report.startMs = addDays(today, -kDays);
    report.endMs = today;

    std::vector<int64_t> bounds;
    bounds.reserve(kDays + 1);
    for (int i = 0; i <= kDays; ++i) bounds.push_back(addDays(report.startMs, i));

    report.days.resize(kDays);
    for (int i = 0; i < kDays; ++i) {
        UsageDay& day = report.days[i];
        day.dayStartMs = bounds[i];
        day.date = formatLocal(day.dayStartMs, "%Y-%m-%d");
        day.label = formatLocal(day.dayStartMs, "%m-%d");
        day.weekday = weekdayText(day.dayStartMs);
    }

    auto dayOf = [&](int64_t ms) -> int {
        if (ms < report.startMs || ms >= report.endMs) return -1;
        for (int i = kDays - 1; i >= 0; --i) {
            if (ms >= bounds[i]) return i;
        }
        return -1;
    };

    std::map<std::string, AppAggregate> appTotals;
    for (const UsageHistoryRow& row : history) {
        const int index = dayOf(row.dateMs);
        if (index < 0) continue;
        UsageDay& day = report.days[index];
        day.hasUsage = true;
        day.foregroundMs += std::max<int64_t>(0, row.foreTimeMs);
        const double energyMas =
            std::max(0.0, row.forePower) + std::max(0.0, row.backPower);
        day.energyMah += energyMas / 3600.0;
        if (!row.name.empty()) {
            AppAggregate& app = appTotals[row.name];
            app.foregroundMs += std::max<int64_t>(0, row.foreTimeMs);
            app.energyMah += energyMas / 3600.0;
        }
    }

    std::vector<UsageLevelRow> levelRows;
    levelRows.reserve(levels.size());
    for (const UsageLevelRow& row : levels) {
        if (dayOf(row.dateMs) >= 0) levelRows.push_back(row);
    }
    std::sort(levelRows.begin(), levelRows.end(),
              [](const UsageLevelRow& a, const UsageLevelRow& b) { return a.dateMs < b.dateMs; });

    report.levels.reserve(levelRows.size());
    for (size_t i = 0; i < levelRows.size(); ++i) {
        const UsageLevelRow& row = levelRows[i];
        const int index = dayOf(row.dateMs);
        UsageDay& day = report.days[index];
        if (!day.hasLevel) {
            day.levelStart = row.level;
            day.levelMin = row.level;
            day.levelMax = row.level;
            day.hasLevel = true;
        }
        day.levelEnd = row.level;
        day.levelMin = std::min(day.levelMin, row.level);
        day.levelMax = std::max(day.levelMax, row.level);
        report.levels.push_back(UsageLevelPoint{row.dateMs, row.level, row.charging});

        if (row.charging) {
            const int64_t next = (i + 1 < levelRows.size()) ? levelRows[i + 1].dateMs
                                                           : report.endMs;
            const int64_t from = row.dateMs;
            const int64_t to = std::min(next, bounds[index + 1]);
            if (to > from) day.chargeMs += to - from;
        }
    }

    for (const UsageScreenSession& session : screens) {
        for (int i = 0; i < kDays; ++i) {
            const int64_t from = std::max(session.onMs, bounds[i]);
            const int64_t to = std::min(session.offMs, bounds[i + 1]);
            if (to > from) report.days[i].screenOnMs += to - from;
        }
    }

    // 耗电斜率：电量曲线相邻两个采样点，两端都不在充电、且电量不上升，才算放电。
    // 平坦区间（电量没变）也计入时长，否则会把放电斜率算高。
    // 亮屏/息屏斜率用最小二乘按实际亮屏时长拆分混合区间，不再按 50% 硬归类。
    struct SlopeSums {
        double onHours = 0;
        double offHours = 0;
        double onSquare = 0;
        double offSquare = 0;
        double cross = 0;
        double onDrop = 0;
        double offDrop = 0;
        double drop = 0;
        double hours = 0;
    };
    auto addSlopeSample = [](SlopeSums& sums, double onHours, double offHours, double drop) {
        sums.onHours += onHours;
        sums.offHours += offHours;
        sums.onSquare += onHours * onHours;
        sums.offSquare += offHours * offHours;
        sums.cross += onHours * offHours;
        sums.onDrop += onHours * drop;
        sums.offDrop += offHours * drop;
        sums.drop += drop;
        sums.hours += onHours + offHours;
    };
    auto solveSlope = [](const SlopeSums& sums, double& onRate, double& offRate) {
        const double det = sums.onSquare * sums.offSquare - sums.cross * sums.cross;
        if (det <= 1e-9) return false;
        onRate = (sums.onDrop * sums.offSquare - sums.offDrop * sums.cross) / det;
        offRate = (sums.offDrop * sums.onSquare - sums.onDrop * sums.cross) / det;
        if (onRate < 0) onRate = 0;
        if (offRate < 0) offRate = 0;
        return true;
    };

    SlopeSums slopeAll;
    std::vector<SlopeSums> daySlopes(kDays);
    for (size_t i = 0; i + 1 < levelRows.size(); ++i) {
        const UsageLevelRow& from = levelRows[i];
        const UsageLevelRow& to = levelRows[i + 1];
        if (from.charging || to.charging) continue;
        const double hours = static_cast<double>(to.dateMs - from.dateMs) / 3600000.0;
        if (hours <= 0 || hours > 2.0) continue;
        const double drop = static_cast<double>(from.level) - static_cast<double>(to.level);
        if (drop < 0) continue;  // 充电起止或读数抖动，不算放电

        int64_t onMs = 0;
        for (const UsageScreenSession& session : screens) {
            const int64_t begin = std::max(from.dateMs, session.onMs);
            const int64_t end = std::min(to.dateMs, session.offMs);
            if (end > begin) onMs += end - begin;
        }
        const double onHours = static_cast<double>(onMs) / 3600000.0;
        const double offHours = hours - onHours;
        addSlopeSample(slopeAll, onHours, offHours, drop);

        const int index = dayOf(from.dateMs);
        if (index >= 0) addSlopeSample(daySlopes[index], onHours, offHours, drop);

        if (drop > 0) {
            const double rate = drop / hours;
            if (rate > report.steepest.rate) {
                report.steepest.startMs = from.dateMs;
                report.steepest.endMs = to.dateMs;
                report.steepest.drop = drop;
                report.steepest.rate = rate;
                report.steepest.screenOn = onHours * 2 >= hours;
            }
        }
    }

    report.dischargeHours = slopeAll.hours;
    if (slopeAll.hours > 0) {
        report.dischargePercentPerHour = slopeAll.drop / slopeAll.hours;
        double onRate = report.dischargePercentPerHour;
        double offRate = report.dischargePercentPerHour;
        if (!solveSlope(slopeAll, onRate, offRate)) {
            onRate = offRate = report.dischargePercentPerHour;
        }
        report.screenOnPercentPerHour = slopeAll.onHours >= 0.5 ? onRate : 0;
        report.screenOffPercentPerHour = slopeAll.offHours >= 0.5 ? offRate : 0;
    }

    for (int i = 0; i < kDays; ++i) {
        UsageDay& day = report.days[i];
        const SlopeSums& sums = daySlopes[i];
        day.dropPercent = sums.drop;
        day.screenOnHours = sums.onHours;
        day.screenOffHours = sums.offHours;
        day.dischargePercentPerHour = sums.hours > 0 ? sums.drop / sums.hours : -1;
        if (sums.hours > 0) {
            double onRate = -1;
            double offRate = -1;
            if (!solveSlope(sums, onRate, offRate)) {
                if (sums.onHours > 0 && sums.offHours <= 0) {
                    onRate = sums.drop / sums.onHours;
                } else if (sums.offHours > 0 && sums.onHours <= 0) {
                    offRate = sums.drop / sums.offHours;
                } else {
                    onRate = offRate = sums.drop / sums.hours;
                }
            }
            // 样本太少的时段不硬编一个数：亮屏/息屏不足 0.5 小时就显示 —。
            if (sums.onHours < 0.5) onRate = -1;
            if (sums.offHours < 0.5) offRate = -1;
            day.screenOnRate = onRate;
            day.screenOffRate = offRate;
        }
        const double rate = day.dischargePercentPerHour;
        if (rate <= 0) continue;
        if (report.fastestDay < 0 ||
            rate > report.days[report.fastestDay].dischargePercentPerHour) {
            report.fastestDay = i;
        }
        if (report.slowestDay < 0 ||
            rate < report.days[report.slowestDay].dischargePercentPerHour) {
            report.slowestDay = i;
        }
    }
    for (int i = 0; i < kDays; ++i) {
        if (report.days[i].dropPercent <= 0) continue;
        if (report.maxDropDay < 0 ||
            report.days[i].dropPercent > report.days[report.maxDropDay].dropPercent) {
            report.maxDropDay = i;
        }
        if (report.minDropDay < 0 ||
            report.days[i].dropPercent < report.days[report.minDropDay].dropPercent) {
            report.minDropDay = i;
        }
    }

    double totalEnergy = 0;
    int64_t totalScreen = 0;
    int64_t totalForeground = 0;
    for (const UsageDay& day : report.days) {
        totalEnergy += day.energyMah;
        totalScreen += day.screenOnMs;
        totalForeground += day.foregroundMs;
        if (day.hasUsage && day.energyMah > 0) {
            if (report.busiestDay < 0 ||
                day.energyMah > report.days[report.busiestDay].energyMah) {
                report.busiestDay = static_cast<int>(&day - report.days.data());
            }
            if (report.lightestDay < 0 ||
                day.energyMah < report.days[report.lightestDay].energyMah) {
                report.lightestDay = static_cast<int>(&day - report.days.data());
            }
        }
    }

    report.avgScreenMs = static_cast<double>(totalScreen) / kDays;
    report.avgForegroundMs = static_cast<double>(totalForeground) / kDays;
    report.avgEnergyMah = totalEnergy / kDays;
    if (report.capacityMah > 0) {
        report.dailyPercent = report.avgEnergyMah / report.capacityMah * 100.0;
    }
    if (report.avgEnergyMah > 0) {
        if (report.capacityMah > 0) {
            report.fullBatteryHours = report.capacityMah / report.avgEnergyMah * 24.0;
            report.screenHoursFromFull = report.capacityMah *
                                         (report.avgScreenMs / 3600000.0) /
                                         report.avgEnergyMah;
        }
    }

    std::vector<UsageApp> apps;
    apps.reserve(appTotals.size());
    for (const auto& entry : appTotals) {
        if (entry.second.foregroundMs <= 0) continue;
        apps.push_back(UsageApp{entry.first, entry.second.foregroundMs,
                                entry.second.energyMah});
    }
    std::sort(apps.begin(), apps.end(), [](const UsageApp& a, const UsageApp& b) {
        return a.foregroundMs > b.foregroundMs;
    });
    if (apps.size() > 6) apps.resize(6);
    report.apps = std::move(apps);

    // 只把展示用的数字收敛到 0.1，JSON 不失真到一长串小数。
    for (UsageDay& day : report.days) day.energyMah = std::round(day.energyMah * 10.0) / 10.0;
    for (UsageApp& app : report.apps) app.energyMah = std::round(app.energyMah * 10.0) / 10.0;
    report.avgScreenMs = std::round(report.avgScreenMs);
    report.avgForegroundMs = std::round(report.avgForegroundMs);
    report.avgEnergyMah = std::round(report.avgEnergyMah * 10.0) / 10.0;
    report.dailyPercent = std::round(report.dailyPercent * 10.0) / 10.0;
    report.fullBatteryHours = std::round(report.fullBatteryHours * 10.0) / 10.0;
    report.screenHoursFromFull = std::round(report.screenHoursFromFull * 10.0) / 10.0;
    report.dischargePercentPerHour = std::round(report.dischargePercentPerHour * 100.0) / 100.0;
    report.screenOnPercentPerHour = std::round(report.screenOnPercentPerHour * 100.0) / 100.0;
    report.screenOffPercentPerHour = std::round(report.screenOffPercentPerHour * 100.0) / 100.0;
    report.dischargeHours = std::round(report.dischargeHours * 10.0) / 10.0;
    report.steepest.rate = std::round(report.steepest.rate * 100.0) / 100.0;
    for (UsageDay& day : report.days) {
        if (day.dischargePercentPerHour > 0) {
            day.dischargePercentPerHour =
                std::round(day.dischargePercentPerHour * 100.0) / 100.0;
        }
        if (day.screenOnRate > 0) day.screenOnRate = std::round(day.screenOnRate * 100.0) / 100.0;
        if (day.screenOffRate > 0) day.screenOffRate = std::round(day.screenOffRate * 100.0) / 100.0;
        day.dropPercent = std::round(day.dropPercent * 10.0) / 10.0;
        day.screenOnHours = std::round(day.screenOnHours * 10.0) / 10.0;
        day.screenOffHours = std::round(day.screenOffHours * 10.0) / 10.0;
    }

    for (const UsageDay& day : report.days) {
        if (day.hasUsage || day.hasLevel || day.screenOnMs > 0) {
            report.available = true;
            break;
        }
    }
    return report;
}

UsageReport readUsageReport(const Root& root, int64_t nowMs, double capacityMah) {
    const int64_t today = localMidnight(nowMs);
    const int64_t start = addDays(today, -kDays);
    const int64_t end = today;
    const std::string binary = root.file("/system/bin/content");
    const std::string levelWhere = "date>=" + std::to_string(start) +
                                   " AND date<" + std::to_string(end);
    const std::string screenWhere = "ontime<" + std::to_string(end) +
                                    " AND offtime>" + std::to_string(start);

    std::string historyOut;
    std::string levelOut;
    std::string screenOut;
    // 三条查询互不依赖，并行跑：每条 content 进程启动约 1 秒，串行会明显变慢。
    std::thread historyThread([&] {
        runCommand({binary, "query", "--uri",
                    std::string(kAuthority) + "/batterystatisticshistorysevendays",
                    "--projection", "date,name,forepower,backpower,foretime",
                    "--where", levelWhere},
                   15000, historyOut);
    });
    std::thread levelThread([&] {
        runCommand({binary, "query", "--uri",
                    std::string(kAuthority) + "/batterystatisticslevel",
                    "--projection", "date,level,charge", "--where", levelWhere},
                   15000, levelOut);
    });
    std::thread screenThread([&] {
        runCommand({binary, "query", "--uri", std::string(kAuthority) + "/screenontime",
                    "--projection", "ontime,offtime", "--where", screenWhere},
                   15000, screenOut);
    });
    historyThread.join();
    levelThread.join();
    screenThread.join();

    std::vector<UsageHistoryRow> history;
    std::vector<UsageLevelRow> levels;
    std::vector<UsageScreenSession> screens;
    parseUsageHistory(historyOut, history);
    parseUsageLevels(levelOut, levels);
    parseScreenSessions(screenOut, screens);
    return computeUsageReport(nowMs, capacityMah, history, levels, screens);
}

std::string usageJson(const UsageReport& report) { return usageJsonImpl(report); }
