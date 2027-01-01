#include "core/log.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <unistd.h>

namespace emboss {
namespace {

struct Logger {
    std::FILE* file = nullptr;
    std::mutex mutex;

    Logger() {
        const char* path = std::getenv("EMBOSS_LOG");
        if (path && *path) {
            file = std::fopen(path, "a");
            if (file) std::setvbuf(file, nullptr, _IOLBF, 0);
        }
    }
    ~Logger() {
        if (file) std::fclose(file);
    }
};

Logger& logger() {
    static Logger instance;
    return instance;
}

}  // namespace

void log_line(const char* format, ...) {
    Logger& l = logger();
    if (!l.file) return;
    std::lock_guard<std::mutex> lock(l.mutex);
    char stamp[32];
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
    std::fprintf(l.file, "%s pid=%d ", stamp, int(getpid()));
    va_list args;
    va_start(args, format);
    std::vfprintf(l.file, format, args);
    va_end(args);
    std::fputc('\n', l.file);
    std::fflush(l.file);
}

}  // namespace emboss
