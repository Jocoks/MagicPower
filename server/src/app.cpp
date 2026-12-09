#include "app.hpp"

#include <sys/random.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <utility>

#include "assets.hpp"
#include "charge.hpp"
#include "json.hpp"
#include "log.hpp"
#include "procfs.hpp"
#include "status.hpp"
#include "stop.hpp"
#include "strutil.hpp"

namespace {

constexpr int kDefaultWindowSec = 5;
constexpr int kProcsSampleMs = 400;
constexpr std::chrono::seconds kProcListTTL{30};
constexpr std::chrono::minutes kSysPkgTTL{5};

std::string formatTime(const char* pattern) {
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    char buffer[64];
    std::strftime(buffer, sizeof buffer, pattern, &tm);
    return buffer;
}

// 均匀抽样到最多 maxPoints 个点（保留首尾），避免一次会话几千个点塞进 JSON。
std::vector<PowerPoint> decimatePowerPoints(const std::vector<PowerPoint>& points,
                                            size_t maxPoints) {
    if (points.size() <= maxPoints) return points;
    std::vector<PowerPoint> out;
    out.reserve(maxPoints);
    const double step =
        static_cast<double>(points.size() - 1) / static_cast<double>(maxPoints - 1);
    for (size_t i = 0; i < maxPoints; ++i) {
        size_t index = static_cast<size_t>(i * step + 0.5);
        if (index >= points.size()) index = points.size() - 1;
        out.push_back(points[index]);
    }
    return out;
}

std::string newToken() {
    unsigned char bytes[16];
    ssize_t got = ::getrandom(bytes, sizeof bytes, 0);
    if (got == static_cast<ssize_t>(sizeof bytes)) {
        static const char kHexDigits[] = "0123456789abcdef";
        std::string token;
        token.reserve(sizeof bytes * 2);
        for (unsigned char byte : bytes) {
            token.push_back(kHexDigits[byte >> 4]);
            token.push_back(kHexDigits[byte & 0x0F]);
        }
        return token;
    }

    // 极端情况下（内核不支持 getrandom）退回高精度时间戳，
    // 仍然保证令牌非空且难以预测到可用程度。
    unsigned long long now = static_cast<unsigned long long>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%016llx", now);
    return buffer;
}

// 取 query 里某个参数的值；'%XX' 会解码，'+' 当空格（与 Go 的 URL.Query 一致）。
std::string queryValue(const std::string& query, const std::string& name) {
    size_t pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        size_t end = amp == std::string::npos ? query.size() : amp;
        std::string pair = query.substr(pos, end - pos);
        if (!pair.empty()) {
            size_t eq = pair.find('=');
            std::string key = eq == std::string::npos ? pair : pair.substr(0, eq);
            if (key == name) {
                std::string value = eq == std::string::npos ? std::string() : pair.substr(eq + 1);
                for (char& c : value) {
                    if (c == '+') c = ' ';
                }
                std::string decoded;
                if (!strutil::urlDecode(value, decoded)) return std::string();
                return decoded;
            }
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return std::string();
}

// 与 Go 的 noCache 中间件同样的三行头，避免升级 APK 后 WebView 还在用旧页面。
void addNoCacheHeaders(http::Response& response) {
    response.headers.push_back({"Cache-Control", "no-cache, no-store, must-revalidate"});
    response.headers.push_back({"Pragma", "no-cache"});
    response.headers.push_back({"Expires", "0"});
}

void writeStopResult(http::Response& response, int status, bool ok, const std::string& message) {
    std::string body;
    body.reserve(128);
    body += "{\"ok\":";
    json::writeBool(body, ok);
    body += ",\"message\":";
    json::writeString(body, message);
    body += "}\n";

    response.status = status;
    response.contentType = "application/json; charset=utf-8";
    response.body = std::move(body);
}

// 与 Go 的 http.Error 一致：纯文本 + nosniff。
void writePlainError(http::Response& response, int status, const std::string& message,
                     const std::string& allow = std::string()) {
    response.status = status;
    response.contentType = "text/plain; charset=utf-8";
    if (!allow.empty()) response.headers.push_back({"Allow", allow});
    response.headers.push_back({"X-Content-Type-Options", "nosniff"});
    response.body = message + "\n";
}

int64_t epochMillisecondsNow() {
    struct timespec ts {};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

}  // namespace

App::App(Root root)
    : root_(std::move(root)),
      cpuSampler_(root_),
      selfPid_(static_cast<int>(::getpid())),
      startAt_(std::chrono::steady_clock::now()),
      stopToken_(newToken()),
      powerRecorder_(root_) {
    cpuSampler_.start();
    powerRecorder_.start();
}

void App::handle(const http::Request& request, http::Response& response) {
    if (request.path == "/api/check") {
        handleCheck(request, response);
        return;
    }
    if (request.path == "/api/status") {
        handleStatus(request, response);
        return;
    }
    if (request.path == "/api/usage") {
        handleUsage(request, response);
        return;
    }
    if (request.path == "/api/stop") {
        handleStop(request, response);
        return;
    }
    if (request.path == "/api/procs") {
        handleProcs(request, response);
        return;
    }
    if (request.path == "/api/procs/stop") {
        handleProcStop(request, response);
        return;
    }
    handleStatic(request, response);
}

void App::handleCheck(const http::Request& request, http::Response& response) {
    int window = kDefaultWindowSec;
    std::string rawWindow = queryValue(request.query, "window");
    if (!rawWindow.empty()) {
        auto parsed = strutil::parseInt64(rawWindow);
        if (parsed && *parsed >= 1 && *parsed <= 30) window = static_cast<int>(*parsed);
    }

    Report report;
    {
        std::lock_guard<std::mutex> lock(analyzeMutex_);
        int uptimeSec = static_cast<int>(
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() -
                                                            startAt_)
                .count());
        report = buildReport(root_, window, selfPid_, uptimeSec);
    }
    report.stopToken = stopToken_;

    // 存下这份结果：停止接口只认它里面被判 danger/warn 的 PID。
    {
        std::lock_guard<std::mutex> lock(reportMutex_);
        lastReport_ = report;
        lastReportAt_ = std::chrono::steady_clock::now();
    }

    response.status = 200;
    response.contentType = "application/json; charset=utf-8";
    response.headers.push_back({"Cache-Control", "no-store"});
    response.body = reportJson(report);
    response.body.push_back('\n');  // 与 Go 的 json.Encoder 一致
}

void App::handleStatus(const http::Request&, http::Response& response) {
    CpuStatus cpu = cpuSampler_.latest();
    Battery battery = readBattery(root_);
    BatteryExtras batteryExtras = readBatteryExtras(root_, battery);
    std::vector<CpuCluster> clusters = readCpuClusters(root_);
    std::vector<long> coreFrequencies =
        readCoreFrequencies(root_, static_cast<int>(cpu.cores.size()));

    ScreenStatus screen = screenStatus();
    const std::vector<PowerPoint> chargePower = powerRecorder_.latest();
    const std::vector<LevelPoint> discharge = dischargeCurve();

    std::vector<Sensor> allSensors = readSensors(root_);
    const std::unordered_map<int, double> coreTemperatures =
        mapCoreTemperatures(allSensors, clusters);
    std::vector<Sensor> sensors = allSensors;
    if (sensors.size() > 3) sensors.resize(3);

    std::string body;
    body.reserve(1024);
    body += "{\"ts\":";
    json::writeString(body, formatTime("%Y-%m-%d %H:%M:%S"));

    body += ",\"cpu\":{\"available\":";
    json::writeBool(body, cpu.available);
    body += ",\"usedPercent\":";
    json::writeNumber(body, cpu.usedPercent);
    body += ",\"usedCores\":";
    json::writeNumber(body, cpu.usedCores);
    body += ",\"totalCores\":";
    json::writeNumber(body, cpu.totalCores);
    body += ",\"kernelPercent\":";
    json::writeNumber(body, cpu.kernelPercent);

    body += ",\"cores\":[";
    for (size_t i = 0; i < cpu.cores.size(); ++i) {
        if (i > 0) body.push_back(',');
        const CoreUsage& core = cpu.cores[i];
        body += "{\"id\":";
        json::writeInt(body, core.id);
        body += ",\"usedPercent\":";
        json::writeNumber(body, core.usedPercent);
        body += ",\"usedHistory\":[";
        for (size_t k = 0; k < core.usedHistory.size(); ++k) {
            if (k > 0) body.push_back(',');
            json::writeNumber(body, core.usedHistory[k]);
        }
        body += "]";
        body += ",\"curFreqKHz\":";
        json::writeInt(body,
                       core.id < static_cast<int>(coreFrequencies.size())
                           ? coreFrequencies[static_cast<size_t>(core.id)]
                           : 0);
        auto temperature = coreTemperatures.find(core.id);
        if (temperature != coreTemperatures.end()) {
            body += ",\"temperature\":";
            json::writeNumber(body, temperature->second);
        }
        body += "}";
    }
    body += "]";

    body += ",\"clusters\":[";
    for (size_t i = 0; i < clusters.size(); ++i) {
        const CpuCluster& cluster = clusters[i];
        if (i > 0) body.push_back(',');
        body += "{\"name\":";
        json::writeString(body, cluster.name);
        body += ",\"tier\":";
        json::writeString(body, cluster.tier);
        body += ",\"cpus\":[";
        for (size_t k = 0; k < cluster.cpus.size(); ++k) {
            if (k > 0) body.push_back(',');
            json::writeInt(body, cluster.cpus[k]);
        }
        body += "]";
        body += ",\"curFreqKHz\":";
        json::writeInt(body, cluster.curFreqKHz);
        body += ",\"minFreqKHz\":";
        json::writeInt(body, cluster.minFreqKHz);
        body += ",\"maxFreqKHz\":";
        json::writeInt(body, cluster.maxFreqKHz);
        body += ",\"hwMaxFreqKHz\":";
        json::writeInt(body, cluster.hwMaxFreqKHz);
        body += ",\"governor\":";
        json::writeString(body, cluster.governor);
        body += "}";
    }
    body += "]}";

    body += ",\"battery\":";
    appendBatteryJson(body, battery, &batteryExtras);

    body += ",\"sensors\":[";
    for (size_t i = 0; i < sensors.size(); ++i) {
        if (i > 0) body.push_back(',');
        body += "{\"type\":";
        json::writeString(body, sensors[i].type);
        body += ",\"temperature\":";
        json::writeNumber(body, sensors[i].temperature);
        body += "}";
    }
    body += "]";

    body += ",\"chargePower\":{\"available\":";
    json::writeBool(body, chargePower.size() >= 2);
    body += ",\"points\":[";
    const std::vector<PowerPoint> powerPoints = decimatePowerPoints(chargePower, 300);
    for (size_t i = 0; i < powerPoints.size(); ++i) {
        if (i > 0) body.push_back(',');
        body += "{\"t\":";
        json::writeInt(body, powerPoints[i].timeMs);
        body += ",\"watts\":";
        json::writeNumber(body, powerPoints[i].watts);
        body += "}";
    }
    body += "]}";

    body += ",\"dischargeCurve\":{\"available\":";
    json::writeBool(body, discharge.size() >= 2);
    body += ",\"points\":[";
    const size_t levelPoints = std::min<size_t>(discharge.size(), 200);
    for (size_t i = 0; i < levelPoints; ++i) {
        if (i > 0) body.push_back(',');
        body += "{\"t\":";
        json::writeInt(body, discharge[i].timeMs);
        body += ",\"percent\":";
        json::writeInt(body, discharge[i].percent);
        body += "}";
    }
    body += "]}";

    body += ",\"screen\":{\"brightnessPercent\":";
    json::writeInt(body, screen.brightnessPercent);
    body += ",\"hasPower\":";
    json::writeBool(body, screen.hasPower);
    body += ",\"watts\":";
    json::writeNumber(body, screen.watts);
    body += ",\"windowMinutes\":";
    json::writeInt(body, screen.windowMinutes);
    body += "}}\n";

    response.status = 200;
    response.contentType = "application/json; charset=utf-8";
    response.headers.push_back({"Cache-Control", "no-store"});
    response.body = std::move(body);
}

void App::handleUsage(const http::Request& request, http::Response& response) {
    const bool refresh = request.query.find("refresh=1") != std::string::npos;
    std::string body;
    {
        std::lock_guard<std::mutex> lock(usageMutex_);
        if (!refresh && usageValid_ &&
            std::chrono::steady_clock::now() - usageAt_ < std::chrono::minutes(5)) {
            body = usageJson_;
        }
    }
    if (body.empty()) {
        Battery battery = readBattery(root_);
        BatteryExtras extras = readBatteryExtras(root_, battery);
        const double capacityMah =
            extras.fullCapacityMah > 0 ? static_cast<double>(extras.fullCapacityMah)
                                       : static_cast<double>(extras.designCapacityMah);
        UsageReport report = readUsageReport(root_, epochMillisecondsNow(), capacityMah);
        body = usageJson(report);
        std::lock_guard<std::mutex> lock(usageMutex_);
        usageJson_ = body;
        usageAt_ = std::chrono::steady_clock::now();
        usageValid_ = true;
    }

    response.status = 200;
    response.contentType = "application/json; charset=utf-8";
    response.headers.push_back({"Cache-Control", "no-store"});
    response.body = std::move(body);
}

void App::handleStop(const http::Request& request, http::Response& response) {
    if (request.method != "POST") {
        response.headers.push_back({"Allow", "POST"});
        writeStopResult(response, 405, false, "只接受 POST");
        return;
    }

    int pid = 0;
    std::string mode;
    std::string token;
    bool force = false;
    bool decoded = true;
    {
        json::Value body;
        std::string error;
        if (!json::parse(request.body, body, error) || body.type != json::Value::Type::Object) {
            writeStopResult(response, 400, false, "请求格式错误");
            return;
        }
        if (const json::Value* value = body.find("pid")) decoded = decoded && value->asInt(pid);
        if (const json::Value* value = body.find("mode")) decoded = decoded && value->asString(mode);
        if (const json::Value* value = body.find("token")) {
            decoded = decoded && value->asString(token);
        }
        if (const json::Value* value = body.find("force")) {
            decoded = decoded && value->asBool(force);
        }
    }
    if (!decoded) {
        writeStopResult(response, 400, false, "请求格式错误");
        return;
    }

    if (token != stopToken_) {
        writeStopResult(response, 403, false, "校验令牌无效，请重新检查后再操作");
        return;
    }
    if (pid <= 0) {
        writeStopResult(response, 400, false, "PID 非法");
        return;
    }

    {
        std::optional<Report> report;
        std::chrono::steady_clock::time_point reportAt;
        {
            std::lock_guard<std::mutex> lock(reportMutex_);
            report = lastReport_;
            reportAt = lastReportAt_;
        }
        StopAllowance allowance =
            stopAllowed(report, reportAt, std::chrono::steady_clock::now(), pid);
        if (!allowance.allowed) {
            writeStopResult(response, 403, false, allowance.reason);
            return;
        }
    }

    std::string reason = protectReason(root_, pid, selfPid_);
    if (!reason.empty()) {
        if (!force) {
            writeStopResult(response, 403, false,
                            "拒绝停止：" + reason + "（可确认后选择强制停止）");
            return;
        }
        if (isCritical(root_, pid, selfPid_)) {
            writeStopResult(response, 403, false, "关键系统进程，禁止停止：" + reason);
            return;
        }
    }

    std::pair<std::string, bool> result = stopProcess(root_, pid, mode);
    writeStopResult(response, result.second ? 200 : 409, result.second, result.first);
    logf("stop pid=%d mode=\"%s\" ok=%s: %s", pid, mode.c_str(), result.second ? "true" : "false",
         result.first.c_str());
}

void App::handleProcs(const http::Request& request, http::Response& response) {
    if (request.method != "GET") {
        writePlainError(response, 405, "只接受 GET", "GET");
        return;
    }

    std::vector<UserProc> procs = listUserProcs(
        root_, kProcsSampleMs, [this] { return systemPackages(); }, selfPid_);

    std::string token = newToken();
    std::unordered_set<int> pids;
    pids.reserve(procs.size());
    for (const UserProc& process : procs) pids.insert(process.pid);

    {
        std::lock_guard<std::mutex> lock(procMutex_);
        procToken_ = token;
        procPids_ = std::move(pids);
        procAt_ = std::chrono::steady_clock::now();
    }

    std::string body;
    body.reserve(4096);
    body += "{\"token\":";
    json::writeString(body, token);
    body += ",\"ts\":";
    json::writeString(body, formatTime("%Y-%m-%d %H:%M:%S"));
    body += ",\"procs\":[";
    for (size_t i = 0; i < procs.size(); ++i) {
        const UserProc& process = procs[i];
        if (i > 0) body.push_back(',');
        body += "{\"pid\":";
        json::writeInt(body, process.pid);
        body += ",\"uid\":";
        json::writeInt(body, process.uid);
        body += ",\"name\":";
        json::writeString(body, process.name);
        body += ",\"cpu\":";
        json::writeNumber(body, process.cpu);
        body += ",\"rssMb\":";
        json::writeNumber(body, process.rssMb);
        body += ",\"threads\":";
        json::writeInt(body, process.threads);
        body += ",\"system\":";
        json::writeBool(body, process.system);
        if (!process.risk.empty()) {
            body += ",\"risk\":";
            json::writeString(body, process.risk);
        }
        body += "}";
    }
    body += "]}\n";

    response.status = 200;
    response.contentType = "application/json; charset=utf-8";
    response.headers.push_back({"Cache-Control", "no-store"});
    response.body = std::move(body);
}

void App::handleProcStop(const http::Request& request, http::Response& response) {
    if (request.method != "POST") {
        response.headers.push_back({"Allow", "POST"});
        writeStopResult(response, 405, false, "只接受 POST");
        return;
    }

    int pid = 0;
    std::string token;
    bool decoded = true;
    {
        json::Value body;
        std::string error;
        if (!json::parse(request.body, body, error) || body.type != json::Value::Type::Object) {
            writeStopResult(response, 400, false, "请求格式错误");
            return;
        }
        if (const json::Value* value = body.find("pid")) decoded = decoded && value->asInt(pid);
        if (const json::Value* value = body.find("token")) {
            decoded = decoded && value->asString(token);
        }
    }
    if (!decoded) {
        writeStopResult(response, 400, false, "请求格式错误");
        return;
    }

    std::string expectedToken;
    std::unordered_set<int> pids;
    std::chrono::steady_clock::time_point listedAt;
    {
        std::lock_guard<std::mutex> lock(procMutex_);
        expectedToken = procToken_;
        pids = procPids_;
        listedAt = procAt_;
    }

    if (token.empty() || token != expectedToken) {
        writeStopResult(response, 403, false, "校验令牌无效，请刷新列表后再操作");
        return;
    }
    if (std::chrono::steady_clock::now() - listedAt > kProcListTTL) {
        writeStopResult(response, 403, false, "列表已过期，请刷新后再操作");
        return;
    }
    if (pid <= 0) {
        writeStopResult(response, 400, false, "PID 非法");
        return;
    }
    if (pids.count(pid) == 0) {
        writeStopResult(response, 403, false, "该进程不在最近一次列表里");
        return;
    }

    std::optional<std::pair<int, int>> status = readUidAndThreads(root_, pid);
    if (!status) {
        writeStopResult(response, 403, false, "进程已不存在");
        return;
    }
    if (status->first < 10000) {
        writeStopResult(response, 403, false, "只允许停止用户级进程（uid ≥ 10000）");
        return;
    }
    if (isCritical(root_, pid, selfPid_)) {
        writeStopResult(response, 403, false, "关键进程，禁止停止");
        return;
    }

    std::pair<std::string, bool> result = stopProcess(root_, pid, "");
    writeStopResult(response, result.second ? 200 : 409, result.second, result.first);
    logf("proc stop pid=%d: %s", pid, result.first.c_str());
}

void App::handleStatic(const http::Request& request, http::Response& response) {
    // Go 的 FileServer 会把 /index.html 301 到 ./，这里保持一致，
    // 避免同一页面有两个可缓存地址。
    if (request.path == "/index.html") {
        addNoCacheHeaders(response);
        response.status = 301;
        response.contentType.clear();
        response.headers.push_back({"Location", "./"});
        return;
    }

    const std::string path = request.path == "/" ? std::string("/index.html") : request.path;
    const Asset* asset = findAsset(path);
    if (asset == nullptr) {
        addNoCacheHeaders(response);
        response.status = 404;
        response.contentType = "text/plain; charset=utf-8";
        response.headers.push_back({"X-Content-Type-Options", "nosniff"});
        response.body = "404 page not found\n";
        return;
    }

    addNoCacheHeaders(response);
    response.status = 200;
    response.contentType = std::string(asset->contentType);
    response.body = std::string(asset->content);
}

std::vector<LevelPoint> App::dischargeCurve() {
    std::lock_guard<std::mutex> lock(chargeMutex_);
    const auto now = std::chrono::steady_clock::now();
    if (!chargeValid_ || now - chargeAt_ > std::chrono::seconds(60)) {
        dischargePoints_ = readDischargeHistory(root_);
        chargeValid_ = true;
        chargeAt_ = now;
    }
    return dischargePoints_;
}

ScreenStatus App::screenStatus() {
    std::lock_guard<std::mutex> lock(screenMutex_);
    auto now = std::chrono::steady_clock::now();
    if (screenValid_ && now - screenAt_ < std::chrono::seconds(60)) return screenCache_;
    screenCache_ = readScreenStatus(root_);
    screenAt_ = now;
    screenValid_ = true;
    return screenCache_;
}

SystemPackages App::systemPackages() {
    {
        std::lock_guard<std::mutex> lock(sysPkgMutex_);
        if (sysPkgValid_ && std::chrono::steady_clock::now() - sysPkgAt_ < kSysPkgTTL) {
            return SystemPackages{sysPkgSet_, true};
        }
    }

    std::string output;
    if (!runCommand({"/system/bin/pm", "list", "packages", "-s"}, 3000, output)) {
        logf("pm list packages -s: 执行失败");
        std::lock_guard<std::mutex> lock(sysPkgMutex_);
        return SystemPackages{sysPkgSet_, sysPkgValid_};
    }

    SystemPackages result;
    result.packages = parsePmOutput(output);
    result.valid = true;
    {
        std::lock_guard<std::mutex> lock(sysPkgMutex_);
        sysPkgSet_ = result.packages;
        sysPkgValid_ = true;
        sysPkgAt_ = std::chrono::steady_clock::now();
    }
    return result;
}
