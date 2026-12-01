#include "screen.hpp"

#include <dirent.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>

#include "procfs.hpp"
#include "procs.hpp"
#include "strutil.hpp"

namespace {

constexpr int64_t kWindowMs = 60LL * 60 * 1000;
constexpr int kWindowMinutes = 60;
constexpr const char* kPowerHistoryUri =
    "content://com.hihonor.android.smartpowerprovider/batterystatisticshistory";

bool extractValue(const std::string& field, const std::string& key, std::string& value) {
    const std::string prefix = key + "=";
    size_t pos = field.find(prefix);
    if (pos == std::string::npos) return false;
    size_t begin = pos + prefix.size();
    size_t end = field.find_first_of(" \t", begin);
    value = field.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
    return !value.empty();
}

// /sys/class/backlight/*/brightness ÷ max_brightness。不同机型节点名不同，逐个尝试。
int readBrightnessPercent(const Root& root) {
    const std::string base = "/sys/class/backlight";
    DIR* dir = ::opendir(root.file(base).c_str());
    if (dir == nullptr) return -1;

    std::vector<std::string> names;
    while (struct dirent* entry = ::readdir(dir)) {
        std::string name = entry->d_name;
        if (name == "." || name == "..") continue;
        names.push_back(name);
    }
    ::closedir(dir);
    std::sort(names.begin(), names.end());

    for (const std::string& name : names) {
        const std::string dirPath = base + "/" + name;
        auto brightness = strutil::parseInt64(readTrim(root.file(dirPath + "/brightness")));
        auto maximum = strutil::parseInt64(readTrim(root.file(dirPath + "/max_brightness")));
        if (!brightness || !maximum || *maximum <= 0) continue;

        int percent = static_cast<int>((*brightness * 100 + *maximum / 2) / *maximum);
        return std::min(100, std::max(0, percent));
    }
    return -1;
}

int64_t nowMilliseconds() {
    struct timespec now {};
    ::clock_gettime(CLOCK_REALTIME, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

}  // namespace

std::vector<DisplayEnergyRow> parseDisplayEnergyRows(const std::string& output) {
    std::vector<DisplayEnergyRow> rows;
    for (const std::string& line : strutil::splitChar(output, '\n')) {
        if (!strutil::startsWith(line, "Row:")) continue;

        DisplayEnergyRow row;
        bool hasDate = false;
        for (const std::string& field : strutil::splitChar(line, ',')) {
            const std::string trimmed = strutil::trim(field);
            std::string value;
            if (extractValue(trimmed, "date", value)) {
                if (auto date = strutil::parseInt64(value)) {
                    row.date = *date;
                    hasDate = true;
                }
            } else if (extractValue(trimmed, "forepower", value)) {
                row.fore = std::strtod(value.c_str(), nullptr);
            } else if (extractValue(trimmed, "backpower", value)) {
                row.back = std::strtod(value.c_str(), nullptr);
            }
        }
        if (hasDate) rows.push_back(row);
    }
    return rows;
}

double averageScreenWatts(const std::vector<DisplayEnergyRow>& rows, int64_t windowMs) {
    if (rows.empty() || windowMs <= 0) return 0;
    double energy = 0;
    for (const DisplayEnergyRow& row : rows) energy += row.fore + row.back;
    if (energy <= 0) return 0;
    return energy * 3.6 / static_cast<double>(windowMs);
}

ScreenStatus readScreenStatus(const Root& root) {
    ScreenStatus status;
    status.windowMinutes = kWindowMinutes;
    status.brightnessPercent = readBrightnessPercent(root);

    const int64_t cutoff = nowMilliseconds() - kWindowMs;
    std::string where = "name=\"display\" AND date>=" + std::to_string(cutoff);

    std::string output;
    // 命令路径也走 Root：单元测试用伪造根目录时会自然拿到"不存在"，
    // 不会去真的查系统管家。
    const std::vector<std::string> argv = {
        root.file("/system/bin/content"), "query", "--uri", kPowerHistoryUri, "--projection",
        "name:date:forepower:backpower", "--where", where,
    };
    if (!runCommand(argv, 5000, output)) return status;

    std::vector<DisplayEnergyRow> rows = parseDisplayEnergyRows(output);
    if (rows.empty()) return status;

    status.hasPower = true;
    status.watts = averageScreenWatts(rows, kWindowMs);
    return status;
}
