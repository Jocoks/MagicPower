#include "charge.hpp"

#include <cstdlib>
#include <ctime>

#include "procs.hpp"
#include "strutil.hpp"

namespace {

int64_t nowMilliseconds() {
    struct timespec now {};
    ::clock_gettime(CLOCK_REALTIME, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

// BatteryStats 的历史时间戳是设备本地时间（不带年份/时区），用 mktime 按本地时区换算。
int64_t epochMilliseconds(int year, int month, int day, int hour, int minute, int second,
                          int millisecond) {
    std::tm tm {};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    tm.tm_isdst = -1;
    const std::time_t seconds = std::mktime(&tm);
    return static_cast<int64_t>(seconds) * 1000 + millisecond;
}

// 解析一行：`  11-30 19:53:06.170 065 status=charging plug=usb ...`
bool parseHistoryLine(const std::string& line, int64_t year, int64_t& timeMs, int& level,
                      std::string& rest) {
    size_t pos = line.find_first_not_of(' ');
    if (pos == std::string::npos) return false;

    // MM-DD HH:MM:SS.mmm
    if (line.size() < pos + 18) return false;
    auto digits = [&](size_t offset, size_t length) -> int {
        int value = 0;
        for (size_t i = 0; i < length; ++i) {
            char c = line[pos + offset + i];
            if (c < '0' || c > '9') return -1;
            value = value * 10 + (c - '0');
        }
        return value;
    };
    if (line[pos + 2] != '-' || line[pos + 5] != ' ' || line[pos + 8] != ':' ||
        line[pos + 11] != ':' || line[pos + 14] != '.') {
        return false;
    }
    const int month = digits(0, 2);
    const int day = digits(3, 2);
    const int hour = digits(6, 2);
    const int minute = digits(9, 2);
    const int second = digits(12, 2);
    const int millisecond = digits(15, 3);
    if (month < 1 || month > 12 || day < 1 || day > 31 || hour < 0 || hour > 23 ||
        minute < 0 || minute > 59 || second < 0 || second > 60 || millisecond < 0) {
        return false;
    }

    // 空格 + 电量（三位数，例如 065）
    size_t levelStart = pos + 18;
    while (levelStart < line.size() && line[levelStart] == ' ') ++levelStart;
    int value = 0;
    size_t levelEnd = levelStart;
    while (levelEnd < line.size() && line[levelEnd] >= '0' && line[levelEnd] <= '9') {
        value = value * 10 + (line[levelEnd] - '0');
        ++levelEnd;
    }
    if (levelEnd == levelStart || value > 100) return false;

    timeMs = epochMilliseconds(static_cast<int>(year), month, day, hour, minute, second,
                               millisecond);
    level = value;
    rest = line.substr(levelEnd);
    return true;
}

bool hasToken(const std::string& text, const char* token) {
    return text.find(token) != std::string::npos;
}

struct Sample {
    int64_t timeMs;
    int percent;
    bool charging;
};

// 找最后一段指定状态的连续区间（充电或放电），按电量变化去重。
std::vector<LevelPoint> lastRun(const std::vector<Sample>& samples, bool charging) {
    size_t end = 0;
    bool found = false;
    for (size_t i = samples.size(); i-- > 0;) {
        if (samples[i].charging == charging) {
            end = i;
            found = true;
            break;
        }
    }
    if (!found) return {};

    size_t start = end;
    while (start > 0 && samples[start - 1].charging == charging) --start;

    std::vector<LevelPoint> points;
    for (size_t i = start; i <= end; ++i) {
        if (points.empty() || points.back().percent != samples[i].percent) {
            points.push_back(LevelPoint{samples[i].timeMs, samples[i].percent});
        }
    }
    return points;
}

}  // namespace

std::vector<LevelPoint> parseDischargeHistory(const std::string& output, int64_t nowMs) {
    // 历史行没有年份：先用当前年补，若落到未来再回退一年。
    int64_t year = 1970;
    {
        std::time_t seconds = static_cast<std::time_t>(nowMs / 1000);
        std::tm tm {};
        localtime_r(&seconds, &tm);
        year = tm.tm_year + 1900;
    }

    bool inHistory = false;
    bool charging = false;
    std::vector<Sample> samples;

    for (const std::string& line : strutil::splitChar(output, '\n')) {
        if (!inHistory) {
            if (line.find("Battery History") != std::string::npos) inHistory = true;
            continue;
        }

        int64_t timeMs = 0;
        int level = 0;
        std::string rest;
        if (!parseHistoryLine(line, year, timeMs, level, rest)) {
            // 历史段里夹着 STATS 详情、空行和其它段，跳过而不是中断。
            continue;
        }
        if (timeMs > nowMs + 2LL * 24 * 60 * 60 * 1000) {
            // 跨年：历史行是上一年的。
            year -= 1;
            if (!parseHistoryLine(line, year, timeMs, level, rest)) continue;
        }

        if (hasToken(rest, "status=charging") || hasToken(rest, "status=full")) {
            charging = true;
        } else if (hasToken(rest, "status=discharging") || hasToken(rest, "status=not-charging")) {
            charging = false;
        }
        if (hasToken(rest, "plug=ac") || hasToken(rest, "plug=usb") ||
            hasToken(rest, "plug=wireless")) {
            charging = true;
        } else if (hasToken(rest, "plug=none")) {
            charging = false;
        }

        if (samples.empty() || samples.back().percent != level ||
            samples.back().charging != charging) {
            samples.push_back(Sample{timeMs, level, charging});
        }
    }

    return lastRun(samples, false);
}

std::vector<LevelPoint> readDischargeHistory(const Root& root) {
    std::string output;
    const std::vector<std::string> argv = {root.file("/system/bin/dumpsys"), "batterystats",
                                           "--history"};
    if (!runCommand(argv, 8000, output)) return {};
    return parseDischargeHistory(output, nowMilliseconds());
}
