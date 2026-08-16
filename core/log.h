#pragma once
// Leveled logging to stderr.
//
// stderr and not a log file, because siphond runs as a systemd user unit and
// journald already captures stderr with timestamps, rotation and `journalctl
// --user -u siphond -f`. A second log file would be a worse copy of that.
//
// One rule this module exists to make easy: **never log a header value.**
// siphon handles session cookies and bearer tokens by design, and a debug log
// that quotes them turns a convenience feature into a credential leak that
// outlives the session. Log header *names* -- see redact() -- and log them at
// debug level only.

#include <format>
#include <string>
#include <string_view>

namespace siphon {

enum class LogLevel { Error = 0, Warn, Info, Debug, Trace };

// Level comes from $SIPHON_LOG (error|warn|info|debug|trace), default info.
// Read once, on first use.
LogLevel log_level();
void set_log_level(LogLevel level);

void log_write(LogLevel level, std::string_view message);

template <typename... Args>
void log_at(LogLevel level, std::format_string<Args...> fmt, Args&&... args) {
    if (level > log_level()) return;
    log_write(level, std::format(fmt, std::forward<Args>(args)...));
}

#define LOG_ERROR(...) ::siphon::log_at(::siphon::LogLevel::Error, __VA_ARGS__)
#define LOG_WARN(...)  ::siphon::log_at(::siphon::LogLevel::Warn,  __VA_ARGS__)
#define LOG_INFO(...)  ::siphon::log_at(::siphon::LogLevel::Info,  __VA_ARGS__)
#define LOG_DEBUG(...) ::siphon::log_at(::siphon::LogLevel::Debug, __VA_ARGS__)
#define LOG_TRACE(...) ::siphon::log_at(::siphon::LogLevel::Trace, __VA_ARGS__)

// "Cookie: <96 bytes>" -- enough to debug "was the header there and did it
// survive the hop", which is every question worth asking about a replayed
// header, without putting the credential itself in a file.
std::string redact(std::string_view header_name, std::string_view value);

}  // namespace siphon
