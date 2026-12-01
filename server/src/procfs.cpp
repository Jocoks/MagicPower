#include "procfs.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "strutil.hpp"

namespace {

constexpr const char* kBatteryDir = "/sys/class/power_supply/battery";
constexpr const char* kThermalDir = "/sys/class/thermal";

std::string procPath(int pid, const char* leaf) {
    return "/proc/" + std::to_string(pid) + "/" + leaf;
}

std::optional<int64_t> readIntFile(const std::string& path) {
    std::string text = readTrim(path);
    if (text.empty()) return std::nullopt;
    return strutil::parseInt64(text);
}

bool isAllDigits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    return true;
}

}  // namespace

long clockTicks() {
    long ticks = sysconf(_SC_CLK_TCK);
    return ticks > 0 ? ticks : 100;
}

long pageSizeBytes() {
    long size = sysconf(_SC_PAGESIZE);
    return size > 0 ? size : 4096;
}

bool readWholeFile(const std::string& path, std::string& out) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    out.clear();
    char buffer[8192];
    for (;;) {
        ssize_t n = ::read(fd, buffer, sizeof buffer);
        if (n > 0) {
            out.append(buffer, static_cast<size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            ::close(fd);
            return false;
        }
    }
    ::close(fd);
    return true;
}

std::string readTrim(const std::string& path) {
    std::string text;
    if (!readWholeFile(path, text)) return std::string();
    return strutil::trim(text);
}

Battery readBattery(const Root& root) {
    Battery b;
    b.unit = "mA";
    b.status = readTrim(root.file(std::string(kBatteryDir) + "/status"));

    // 节点名是 temp（不是 temperature），单位 0.1℃。
    if (auto n = readIntFile(root.file(std::string(kBatteryDir) + "/temp"))) {
        b.temperature = static_cast<double>(*n) / 10.0;
    }
    if (auto n = readIntFile(root.file(std::string(kBatteryDir) + "/capacity"))) {
        b.capacity = static_cast<int>(*n);
    }
    b.charging = b.status == "Charging" || b.status == "Full";

    // 荣耀 BRT-AN00 的 current_now 单位是 mA，标准 Linux 是 µA。
    // 只在绝对值大到不可能是 mA 时才按 µA 换算，避免把 1840mA 当成 1.8mA。
    if (auto n = readIntFile(root.file(std::string(kBatteryDir) + "/current_now"))) {
        int64_t value = *n;
        int64_t absolute = value < 0 ? -value : value;
        if (absolute > 100000) {
            value /= 1000;
            b.unit = "mA(由µA换算)";
        }
        b.current = static_cast<int>(value);
    }
    return b;
}

BatteryExtras readBatteryExtras(const Root& root, const Battery& battery) {
    BatteryExtras extras;
    const std::string dir = std::string(kBatteryDir);

    if (auto value = readIntFile(root.file(dir + "/voltage_now"))) {
        extras.voltageMilliVolts = static_cast<int>(*value / 1000);  // µV → mV
        const double volts = static_cast<double>(extras.voltageMilliVolts) / 1000.0;
        const int64_t current = battery.current;
        const double amps = static_cast<double>(current < 0 ? -current : current) / 1000.0;
        extras.powerWatts = volts * amps;
    }
    if (auto value = readIntFile(root.file(dir + "/charge_full_design"))) {
        extras.designCapacityMah = static_cast<int>(*value / 1000);
    }
    if (auto value = readIntFile(root.file(dir + "/charge_full"))) {
        extras.fullCapacityMah = static_cast<int>(*value / 1000);
    }
    if (extras.fullCapacityMah > 0) {
        extras.currentCapacityMah =
            static_cast<int>((static_cast<long long>(battery.capacity) * extras.fullCapacityMah +
                              50) /
                             100);
    }

    extras.health = readTrim(root.file(dir + "/health"));
    extras.technology = readTrim(root.file(dir + "/technology"));
    if (auto value = readIntFile(root.file(dir + "/cycle_count"))) {
        extras.cycleCount = static_cast<int>(*value);
    }
    if (auto value = readIntFile(root.file(dir + "/state_of_health"))) {
        extras.healthPercent = static_cast<int>(*value);
    }
    return extras;
}

std::vector<Sensor> readSensors(const Root& root) {
    std::vector<Sensor> out;

    DIR* dir = ::opendir(root.file(kThermalDir).c_str());
    if (dir == nullptr) return out;

    while (struct dirent* entry = ::readdir(dir)) {
        std::string name = entry->d_name;
        if (!strutil::startsWith(name, "thermal_zone")) continue;

        std::string zoneDir = root.file(std::string(kThermalDir) + "/" + name);
        std::string type = readTrim(zoneDir + "/type");
        if (type.empty()) continue;

        // trip/lvl/bcl 是过温跳闸阈值和电量门限，不是温度读数：
        // 本机 cpu-hw-trip-0/1 恒为 105℃，直接读会误报“105℃ 过热”。
        std::string lowered = strutil::lower(type);
        if (lowered.find("trip") != std::string::npos ||
            lowered.find("lvl") != std::string::npos ||
            lowered.find("bcl") != std::string::npos) {
            continue;
        }

        auto raw = readIntFile(zoneDir + "/temp");
        if (!raw) continue;
        out.push_back(Sensor{type, static_cast<double>(*raw) / 1000.0});
    }
    ::closedir(dir);

    std::sort(out.begin(), out.end(), [](const Sensor& a, const Sensor& b) {
        if (a.temperature != b.temperature) return a.temperature > b.temperature;
        return a.type < b.type;
    });
    return out;
}

namespace {

// 解析 "cpu..." 行里紧跟名字的 8 个计数。
void parseCpuTimes(const std::string& line, CpuTimes& out) {
    std::vector<std::string> fields = strutil::splitWhitespace(line);
    for (int i = 0; i < 8 && static_cast<size_t>(i + 1) < fields.size(); ++i) {
        if (auto value = strutil::parseInt64(fields[i + 1])) out.v[i] = *value;
    }
}

}  // namespace

std::optional<CpuTimes> readCpuStat(const Root& root) {
    std::optional<CpuSample> sample = readCpuSample(root);
    if (!sample) return std::nullopt;
    return sample->total;
}

namespace {

// 把 "0 1 2 3 4 5" 压缩成 "0–5"，"6 7" 压缩成 "6–7"。
std::string compactCpuList(const std::string& list) {
    std::vector<int> ids;
    for (const std::string& token : strutil::splitWhitespace(list)) {
        if (auto value = strutil::parseInt64(token)) ids.push_back(static_cast<int>(*value));
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());

    std::string out;
    for (size_t i = 0; i < ids.size();) {
        size_t last = i;
        while (last + 1 < ids.size() && ids[last + 1] == ids[last] + 1) ++last;

        if (!out.empty()) out += ",";
        if (last > i) {
            out += std::to_string(ids[i]) + "–" + std::to_string(ids[last]);
        } else {
            for (size_t k = i; k <= last; ++k) {
                if (k > i) out += ",";
                out += std::to_string(ids[k]);
            }
        }
        i = last + 1;
    }
    return out;
}

// 按核数与硬件最高频率给调频组归类，纯展示用：
//   * 核数 <= 2 且最高频率 >= 3.0GHz 的最快一档是"超大核"（prime）；
//   * 其余最高频率 >= 2.2GHz 的算"大核"；
//   * 更低的是"小核"。
// 只有一组时不贴标签（单簇设备没有层级可分）。
void classifyClusters(std::vector<CpuCluster>& clusters) {
    if (clusters.size() < 2) return;

    auto effectiveMax = [](const CpuCluster& cluster) {
        return cluster.hwMaxFreqKHz > 0 ? cluster.hwMaxFreqKHz : cluster.maxFreqKHz;
    };

    size_t fastest = 0;
    for (size_t i = 1; i < clusters.size(); ++i) {
        if (effectiveMax(clusters[i]) > effectiveMax(clusters[fastest])) fastest = i;
    }

    if (clusters[fastest].cpus.size() <= 2 && effectiveMax(clusters[fastest]) >= 3000000) {
        clusters[fastest].tier = "超大核";
    }

    for (CpuCluster& cluster : clusters) {
        if (!cluster.tier.empty()) continue;
        cluster.tier = effectiveMax(cluster) >= 2200000 ? "大核" : "小核";
    }
}

}  // namespace

std::unordered_map<int, double> mapCoreTemperatures(const std::vector<Sensor>& sensors,
                                                   const std::vector<CpuCluster>& clusters) {
    std::unordered_map<int, double> temperatures;
    if (clusters.empty()) return temperatures;

    // 热区里的簇序号按核号从小到大排列；调频组同样排序后再取下标。
    std::vector<const CpuCluster*> ordered;
    ordered.reserve(clusters.size());
    for (const CpuCluster& cluster : clusters) {
        if (!cluster.cpus.empty()) ordered.push_back(&cluster);
    }
    std::sort(ordered.begin(), ordered.end(), [](const CpuCluster* a, const CpuCluster* b) {
        return a->cpus.front() < b->cpus.front();
    });

    for (const Sensor& sensor : sensors) {
        int clusterIndex = 0;
        int coreIndex = 0;
        int sensorIndex = 0;
        // 只认 "cpu-0-5-1" 这种三段数字；"cpu-0-0" 和 "cpu-hw-trip-0" 会解析失败。
        if (std::sscanf(sensor.type.c_str(), "cpu-%d-%d-%d", &clusterIndex, &coreIndex,
                        &sensorIndex) != 3) {
            continue;
        }
        if (clusterIndex < 0 || clusterIndex >= static_cast<int>(ordered.size())) continue;
        const std::vector<int>& cpus = ordered[static_cast<size_t>(clusterIndex)]->cpus;
        if (coreIndex < 0 || coreIndex >= static_cast<int>(cpus.size())) continue;

        const int core = cpus[static_cast<size_t>(coreIndex)];
        auto it = temperatures.find(core);
        if (it == temperatures.end() || sensor.temperature > it->second) {
            temperatures[core] = sensor.temperature;
        }
    }
    return temperatures;
}

std::vector<long> readCoreFrequencies(const Root& root, int coreCount) {
    std::vector<long> frequencies;
    if (coreCount <= 0) return frequencies;
    frequencies.reserve(static_cast<size_t>(coreCount));
    for (int id = 0; id < coreCount; ++id) {
        const std::string path =
            "/sys/devices/system/cpu/cpu" + std::to_string(id) + "/cpufreq/scaling_cur_freq";
        frequencies.push_back(static_cast<long>(readIntFile(root.file(path)).value_or(0)));
    }
    return frequencies;
}

std::vector<CpuCluster> readCpuClusters(const Root& root) {
    const std::string base = "/sys/devices/system/cpu/cpufreq";
    std::vector<CpuCluster> clusters;

    DIR* dir = ::opendir(root.file(base).c_str());
    if (dir == nullptr) return clusters;

    struct Entry {
        int policy;
        std::string name;
    };
    std::vector<Entry> entries;
    while (struct dirent* entry = ::readdir(dir)) {
        std::string name = entry->d_name;
        if (!strutil::startsWith(name, "policy")) continue;
        auto number = strutil::parseInt64(name.substr(6));
        if (!number || *number < 0 || *number > 1024) continue;
        entries.push_back(Entry{static_cast<int>(*number), name});
    }
    ::closedir(dir);
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.policy < b.policy; });

    for (const Entry& entry : entries) {
        const std::string clusterDir = base + "/" + entry.name;
        auto current = readIntFile(root.file(clusterDir + "/scaling_cur_freq"));
        if (!current) continue;  // 没有 cpufreq 的组（例如离线核）跳过

        CpuCluster cluster;
        cluster.curFreqKHz = static_cast<long>(*current);
        cluster.minFreqKHz =
            static_cast<long>(readIntFile(root.file(clusterDir + "/scaling_min_freq")).value_or(0));
        cluster.maxFreqKHz =
            static_cast<long>(readIntFile(root.file(clusterDir + "/scaling_max_freq")).value_or(0));
        cluster.hwMaxFreqKHz =
            static_cast<long>(readIntFile(root.file(clusterDir + "/cpuinfo_max_freq")).value_or(0));
        cluster.governor = readTrim(root.file(clusterDir + "/scaling_governor"));

        const std::string cpuList = readTrim(root.file(clusterDir + "/affected_cpus"));
        for (const std::string& token : strutil::splitWhitespace(cpuList)) {
            if (auto id = strutil::parseInt64(token)) {
                cluster.cpus.push_back(static_cast<int>(*id));
            }
        }
        const std::string compact = compactCpuList(cpuList);
        cluster.name = compact.empty() ? "CPU" : "CPU " + compact;
        clusters.push_back(std::move(cluster));
    }

    classifyClusters(clusters);
    return clusters;
}

std::optional<CpuSample> readCpuSample(const Root& root) {
    std::string text;
    if (!readWholeFile(root.file("/proc/stat"), text)) return std::nullopt;

    CpuSample sample;
    bool haveTotal = false;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        std::string line = text.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = (eol == std::string::npos) ? text.size() : eol + 1;

        if (strutil::startsWith(line, "cpu ")) {
            parseCpuTimes(line, sample.total);
            haveTotal = true;
            continue;
        }
        if (!strutil::startsWith(line, "cpu")) continue;

        // cpuN：取 N 作为下标。N 后面的字符必须是空白，避免把 "cpufreq" 之类误认。
        size_t index = 3;
        int id = 0;
        bool digits = false;
        while (index < line.size() && line[index] >= '0' && line[index] <= '9') {
            id = id * 10 + (line[index] - '0');
            if (id > 4096) break;
            ++index;
            digits = true;
        }
        if (!digits || id > 4096) continue;
        if (index >= line.size() || (line[index] != ' ' && line[index] != '\t')) continue;

        if (sample.cores.size() <= static_cast<size_t>(id)) sample.cores.resize(id + 1);
        parseCpuTimes(line, sample.cores[id]);
    }

    if (!haveTotal) return std::nullopt;
    return sample;
}

std::optional<ProcTimes> readProcStat(const Root& root, int pid) {
    std::string text;
    if (!readWholeFile(root.file(procPath(pid, "stat")), text)) return std::nullopt;

    // comm 字段可能含空格和右括号，必须从最后一个 ')' 之后切分。
    size_t idx = text.rfind(')');
    if (idx == std::string::npos || idx + 1 >= text.size()) return std::nullopt;

    // 切分后剩余字段: [0]=state [1]=ppid ... [11]=utime [12]=stime。
    std::vector<std::string> fields = strutil::splitWhitespace(text.substr(idx + 1));
    if (fields.size() < 13) return std::nullopt;

    auto ppid = strutil::parseInt64(fields[1]);
    if (!ppid) return std::nullopt;

    ProcTimes times;
    times.ppid = static_cast<int>(*ppid);
    times.utime = strutil::parseInt64(fields[11]).value_or(0);
    times.stime = strutil::parseInt64(fields[12]).value_or(0);
    return times;
}

std::unordered_map<int, ProcTimes> snapshot(const Root& root) {
    std::unordered_map<int, ProcTimes> out;

    DIR* dir = ::opendir(root.file("/proc").c_str());
    if (dir == nullptr) return out;

    while (struct dirent* entry = ::readdir(dir)) {
        std::string name = entry->d_name;
        if (!isAllDigits(name)) continue;

        auto parsed = strutil::parseInt64(name);
        if (!parsed || *parsed <= 0 || *parsed > INT_MAX) continue;
        int pid = static_cast<int>(*parsed);

        if (auto times = readProcStat(root, pid)) out.emplace(pid, *times);
    }
    ::closedir(dir);
    return out;
}

std::string procName(const Root& root, int pid) {
    std::string cmdline;
    if (readWholeFile(root.file(procPath(pid, "cmdline")), cmdline)) {
        // cmdline 用 '\0' 分隔参数，末尾自带一个 '\0'，换成空格后 trim 掉。
        for (char& c : cmdline) {
            if (c == '\0') c = ' ';
        }
        std::string text = strutil::trim(cmdline);
        if (!text.empty()) return truncateRunes(text, 72);
    }
    return strutil::trim(readTrim(root.file(procPath(pid, "comm"))));
}

std::string truncateRunes(const std::string& text, size_t maxRunes) {
    // Go 版本是 string([]rune(s)[:max]) + "…"：按码点截断，非法 UTF-8 字节
    // 每个会变成一个 U+FFFD。这里用同样的口径，避免 bin 参数里混入垃圾字节时
    // 截出来的长度和原文不一样。
    std::string out;
    out.reserve(text.size());
    size_t runes = 0;
    size_t i = 0;
    while (i < text.size() && runes < maxRunes) {
        uint32_t codePoint = 0;
        size_t length = strutil::utf8Decode(text, i, codePoint);
        if (length == 0) {
            out += "\xEF\xBF\xBD";  // U+FFFD
            i += 1;
        } else {
            out.append(text, i, length);
            i += length;
        }
        ++runes;
    }
    if (i >= text.size()) return text;  // 没有截断，原样返回（与 Go 一致）
    return out + "…";
}

std::optional<int> readUid(const Root& root, int pid) {
    std::string text;
    if (!readWholeFile(root.file(procPath(pid, "status")), text)) return std::nullopt;

    for (const std::string& line : strutil::splitChar(text, '\n')) {
        if (!strutil::startsWith(line, "Uid:")) continue;
        std::vector<std::string> fields = strutil::splitWhitespace(line);
        if (fields.size() < 2) return std::nullopt;
        auto uid = strutil::parseInt64(fields[1]);
        if (!uid) return std::nullopt;
        return static_cast<int>(*uid);
    }
    return std::nullopt;
}

bool hasUserPayload(const Root& root, int pid) {
    auto inUserSpace = [](const std::string& path) {
        return strutil::startsWith(path, "/data/") || strutil::startsWith(path, "/storage/") ||
               strutil::startsWith(path, "/sdcard/") || strutil::startsWith(path, "/mnt/");
    };

    char target[PATH_MAX];
    ssize_t n = ::readlink(root.file(procPath(pid, "exe")).c_str(), target, sizeof target - 1);
    if (n > 0) {
        target[n] = '\0';
        if (inUserSpace(target)) return true;
    }

    std::string cmdline;
    if (!readWholeFile(root.file(procPath(pid, "cmdline")), cmdline)) return false;
    for (const std::string& arg : strutil::splitChar(cmdline, '\0')) {
        if (inUserSpace(arg)) return true;
    }
    return false;
}

std::optional<std::pair<int, int>> readUidAndThreads(const Root& root, int pid) {
    std::string text;
    if (!readWholeFile(root.file(procPath(pid, "status")), text)) return std::nullopt;

    int uid = 0;
    int threads = 0;
    for (const std::string& line : strutil::splitChar(text, '\n')) {
        if (strutil::startsWith(line, "Uid:")) {
            std::vector<std::string> fields = strutil::splitWhitespace(line);
            if (fields.size() >= 2) {
                if (auto value = strutil::parseInt64(fields[1])) uid = static_cast<int>(*value);
            }
        } else if (strutil::startsWith(line, "Threads:")) {
            std::vector<std::string> fields = strutil::splitWhitespace(line);
            if (fields.size() >= 2) {
                if (auto value = strutil::parseInt64(fields[1])) threads = static_cast<int>(*value);
            }
        }
    }
    return std::make_pair(uid, threads);
}

std::string procLabel(const Root& root, int pid) {
    std::string cmdline;
    if (readWholeFile(root.file(procPath(pid, "cmdline")), cmdline)) {
        std::vector<std::string> fields = strutil::splitChar(cmdline, '\0');
        if (!fields.empty() && !fields[0].empty()) return truncateRunes(fields[0], 64);
    }
    return readTrim(root.file(procPath(pid, "comm")));
}

double readRssMb(const Root& root, int pid) {
    std::string text;
    if (!readWholeFile(root.file(procPath(pid, "statm")), text)) return 0;

    std::vector<std::string> fields = strutil::splitWhitespace(text);
    if (fields.size() < 2) return 0;

    auto pages = strutil::parseInt64(fields[1]);
    if (!pages) return 0;
    return static_cast<double>(*pages * pageSizeBytes()) / (1024.0 * 1024.0);
}
