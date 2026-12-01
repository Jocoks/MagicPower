#include "log.hpp"

#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <mutex>

#include "strutil.hpp"

namespace {

std::mutex& logMutex() {
    static std::mutex m;
    return m;
}

}  // namespace

void logf(const char* format, ...) {
    char message[2048];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof message, format, args);
    va_end(args);

    std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);

    char stamp[32];
    std::strftime(stamp, sizeof stamp, "%Y/%m/%d %H:%M:%S", &tm);

    std::lock_guard<std::mutex> lock(logMutex());
    std::fprintf(stderr, "%s %s\n", stamp, message);
    std::fflush(stderr);
}
