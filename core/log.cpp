#include "core/log.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace siphon {
namespace {

std::atomic<LogLevel> g_level{LogLevel::Info};
std::once_flag g_init;

LogLevel parse_level(const char* s) {
    if (!s || !*s) return LogLevel::Info;
    if (!std::strcmp(s, "error")) return LogLevel::Error;
    if (!std::strcmp(s, "warn"))  return LogLevel::Warn;
    if (!std::strcmp(s, "info"))  return LogLevel::Info;
    if (!std::strcmp(s, "debug")) return LogLevel::Debug;
    if (!std::strcmp(s, "trace")) return LogLevel::Trace;
    return LogLevel::Info;
}

const char* tag(LogLevel l) {
    switch (l) {
        case LogLevel::Error: return "ERR ";
        case LogLevel::Warn:  return "WARN";
        case LogLevel::Info:  return "INFO";
        case LogLevel::Debug: return "DBG ";
        case LogLevel::Trace: return "TRC ";
    }
    return "????";
}

}  // namespace

LogLevel log_level() {
    std::call_once(g_init, [] {
        g_level.store(parse_level(std::getenv("SIPHON_LOG")),
                      std::memory_order_relaxed);
    });
    return g_level.load(std::memory_order_relaxed);
}

void set_log_level(LogLevel level) {
    (void)log_level();  // run the env init first so it cannot clobber this
    g_level.store(level, std::memory_order_relaxed);
}

void log_write(LogLevel level, std::string_view message) {
    // journald stamps the line itself, but a bare monotonic-ish wall clock is
    // still wanted when someone runs siphond in a terminal to watch it.
    const auto now = std::chrono::system_clock::now();
    // One fwrite per line: two threads logging at once interleave characters
    // otherwise, and a torn log line during a concurrency bug is the worst
    // possible time to lose the log.
    const std::string line =
        std::format("{:%H:%M:%S} {} {}\n",
                    std::chrono::floor<std::chrono::milliseconds>(
                        std::chrono::current_zone()->to_local(now)),
                    tag(level), message);
    std::fwrite(line.data(), 1, line.size(), stderr);
}

std::string redact(std::string_view header_name, std::string_view value) {
    return std::format("{}: <{} bytes>", header_name, value.size());
}

}  // namespace siphon
