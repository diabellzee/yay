#include "logger.h"
#include "sys_util.h"

#if __has_include(<android/log.h>)
#include <android/log.h>
#define YAY_HAS_ANDROID_LOG 1
#else
#define YAY_HAS_ANDROID_LOG 0
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using sysutil::FileDescriptor;

constexpr std::string_view kDefaultTag = "yay";
constexpr size_t kMaxLogBytes = 256U * 1024U;
constexpr mode_t kLogFileMode = 0600;

// stat()/fstat() are throttled: a burst of lines costs one write() each, and
// the "was my file rotated away by another process?" check runs at most once
// per interval (a daemon that logs rarely still re-checks on every line).
constexpr long long kMaintenanceIntervalMs = 1000;

// Debug lines (and their logcat traffic) are opt-in: `touch /data/adb/yay/debug`.
constexpr const char* kDebugFlagPath = "/data/adb/yay/debug";

struct LoggerState {
    std::mutex mutex;
    std::string tag{kDefaultTag};
    std::string path;
    FileDescriptor file;
    bool debug = false;
    unsigned long long approx_size = 0ULL;
    long long last_maintenance_ms = -kMaintenanceIntervalMs;
};

LoggerState& state() noexcept
{
    static LoggerState log_state;
    return log_state;
}

[[nodiscard]]
long long monotonic_ms() noexcept
{
    struct timespec ts {};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<long long>(ts.tv_sec) * 1000LL + ts.tv_nsec / 1000000LL;
}

#if YAY_HAS_ANDROID_LOG
constexpr android_LogPriority android_priority(LogLevel level) noexcept
{
    switch (level) {
        case LogLevel::DEBUG:
            return ANDROID_LOG_DEBUG;
        case LogLevel::INFO:
            return ANDROID_LOG_INFO;
        case LogLevel::WARN:
            return ANDROID_LOG_WARN;
        case LogLevel::ERR:
            return ANDROID_LOG_ERROR;
    }
    return ANDROID_LOG_DEFAULT;
}
#endif

constexpr char level_prefix(LogLevel level) noexcept
{
    switch (level) {
        case LogLevel::DEBUG:
            return 'D';
        case LogLevel::INFO:
            return 'I';
        case LogLevel::WARN:
            return 'W';
        case LogLevel::ERR:
            return 'E';
    }
    return '?';
}

std::string_view basename(std::string_view path) noexcept
{
    const auto slash = path.find_last_of('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1U);
}

void rotate_files(const std::string& path) noexcept
{
    try {
        const std::string one = path + ".1";
        const std::string two = path + ".2";
        static_cast<void>(::rename(one.c_str(), two.c_str()));
        static_cast<void>(::rename(path.c_str(), one.c_str()));
    } catch (...) {
    }
}

void open_log_file(LoggerState& s) noexcept
{
    s.file.reset();
    s.approx_size = 0ULL;
    if (s.path.empty()) {
        return;
    }

    struct stat st {};
    if (::stat(s.path.c_str(), &st) == 0 && st.st_size >= 0 &&
        static_cast<unsigned long long>(st.st_size) >= kMaxLogBytes) {
        rotate_files(s.path);
    }

    s.file.reset(::open(
        s.path.c_str(),
        O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC,
        kLogFileMode));

    if (s.file.valid() && ::fstat(s.file.get(), &st) == 0 && st.st_size >= 0) {
        s.approx_size = static_cast<unsigned long long>(st.st_size);
    }
}

// Another process (yay_apply --rotate-log / --full) may have renamed our
// file away: our fd then points at run.log.1 and new lines would land there.
[[nodiscard]]
bool file_was_rotated_away(const LoggerState& s) noexcept
{
    struct stat on_disk {};
    struct stat ours {};
    if (::stat(s.path.c_str(), &on_disk) != 0) {
        return true;
    }
    if (::fstat(s.file.get(), &ours) != 0) {
        return true;
    }
    return on_disk.st_ino != ours.st_ino || on_disk.st_dev != ours.st_dev;
}

void maintain(LoggerState& s) noexcept
{
    if (s.path.empty()) {
        return;
    }

    const long long now = monotonic_ms();
    if (s.file.valid() && now - s.last_maintenance_ms < kMaintenanceIntervalMs) {
        return;
    }
    s.last_maintenance_ms = now;

    if (s.file.valid() && file_was_rotated_away(s)) {
        s.file.reset();
    }
    // Only the process that still owns the live file rotates it, so two
    // writers noticing "too big" at once don't rotate twice.
    if (s.file.valid() && s.approx_size >= kMaxLogBytes) {
        rotate_files(s.path);
        s.file.reset();
    }
    if (!s.file.valid()) {
        open_log_file(s);
    }
}

void write_file_log(
    LoggerState& s,
    LogLevel level,
    std::string_view msg,
    const std::source_location& location)
{
    maintain(s);
    if (!s.file.valid()) {
        return;
    }

    std::array<char, 32U> timestamp {};
    const std::time_t now = std::time(nullptr);
    struct tm local {};
    if (::localtime_r(&now, &local) == nullptr ||
        std::strftime(timestamp.data(), timestamp.size(), "%m-%d %H:%M:%S", &local) == 0U) {
        timestamp[0] = '\0';
    }

    // One buffer, one write(): O_APPEND makes it atomic, so lines from
    // yay_apply / yay_dns / yay_net / yay_watch can never interleave.
    std::string line;
    line.reserve(msg.size() + 64U);
    line += '[';
    line += timestamp.data();
    line += ' ';
    line += level_prefix(level);
    line += ' ';
    line += basename(location.file_name());
    line += ':';
    line += std::to_string(location.line());
    line += "] ";
    line += msg;
    line += '\n';

    if (sysutil::write_all(s.file.get(), line)) {
        s.approx_size += line.size();
    }
}

} // namespace

void Logger::init(std::string_view tag, std::string_view log_file) noexcept
{
    try {
        auto& log_state = state();
        std::lock_guard lock(log_state.mutex);

        log_state.tag = tag.empty() ? std::string(kDefaultTag) : std::string(tag);
        log_state.path = std::string(log_file);
        log_state.debug = ::access(kDebugFlagPath, F_OK) == 0;
        log_state.last_maintenance_ms = -kMaintenanceIntervalMs;
        open_log_file(log_state);
    } catch (...) {
    }
}

void Logger::rotate(std::string_view log_file) noexcept
{
    try {
        if (!log_file.empty()) {
            rotate_files(std::string(log_file));
        }
    } catch (...) {
    }
}

void Logger::log(
    LogLevel level,
    std::string_view msg,
    const std::source_location& location) noexcept
{
    try {
        auto& log_state = state();
        std::lock_guard lock(log_state.mutex);

        if (level == LogLevel::DEBUG && !log_state.debug) {
            return;
        }

#if YAY_HAS_ANDROID_LOG
        // Routine INFO lines stay in run.log (root-only). logcat — a shared,
        // observable channel that also costs a logd round-trip per line — only
        // carries warnings/errors, unless debug logging is switched on.
        if (level >= LogLevel::WARN || log_state.debug) {
        const size_t capped_size = std::min(
            msg.size(),
            static_cast<size_t>(std::numeric_limits<int>::max()));
        __android_log_print(
            android_priority(level),
            log_state.tag.c_str(),
            "%.*s",
            static_cast<int>(capped_size),
            msg.data());
        }
#endif

        write_file_log(log_state, level, msg, location);
    } catch (...) {
    }
}
