#include "io_scheduler.h"
#include "exec_util.h"
#include "logger.h"
#include "sys_util.h"

#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <string>
#include <vector>

namespace {

constexpr int kMaxReadAheadKb = 4096;

} // namespace

SchedulerState scheduler_state(std::string_view available, std::string_view sched) noexcept
{
    if (sched.empty()) return SchedulerState::Absent;

    size_t pos = 0U;
    while (pos < available.size()) {
        while (pos < available.size() && available[pos] == ' ') ++pos;
        const size_t start = pos;
        while (pos < available.size() && available[pos] != ' ') ++pos;
        if (pos == start) break;

        std::string_view token = available.substr(start, pos - start);
        bool active = false;
        if (token.size() >= 2U && token.front() == '[' && token.back() == ']') {
            token = token.substr(1U, token.size() - 2U);
            active = true;
        }
        if (token == sched) {
            return active ? SchedulerState::Active : SchedulerState::Available;
        }
    }
    return SchedulerState::Absent;
}

bool is_tunable_block_device(std::string_view dev) noexcept
{
    const auto starts = [&](std::string_view p) { return dev.substr(0, p.size()) == p; };

    if (starts("ram") || starts("zram") || starts("dm-") || starts("nbd") || starts("sr")) {
        return false;
    }
    if (starts("mmcblk") &&
        (dev.find("boot") != std::string_view::npos || dev.find("rpmb") != std::string_view::npos)) {
        return false;
    }
    return true;
}

namespace {

// Returns true when `sched` is (now) the active scheduler. An already-active
// scheduler is left alone: re-writing it makes the kernel re-run the elevator
// switch, which freezes and drains the queue for nothing.
bool try_write_scheduler(const std::string& qdir, const std::string& sched, bool& wrote)
{
    wrote = false;
    const std::string sched_path = qdir + "/scheduler";
    const std::string available = sysfs_read(sched_path);
    if (available.empty()) return false;

    switch (scheduler_state(available, sched)) {
        case SchedulerState::Absent:
            return false;
        case SchedulerState::Active:
            return true;
        case SchedulerState::Available:
            break;
    }

    if (!sysfs_write(sched_path, sched)) return false;
    wrote = true;
    return true;
}

} // namespace

IOResult apply_io_scheduler(const Json& cfg) {
    IOResult res;

    std::vector<std::string> pref_order = {"kyber", "mq-deadline", "deadline", "cfq"};

    if (cfg.contains("scheduler_preference") && cfg["scheduler_preference"].is_array()) {
        pref_order.clear();
        for (auto& s : cfg["scheduler_preference"])
            if (s.is_string()) pref_order.push_back(s.get<std::string>());
    }

    // read_ahead_kb: optional, applied to real block devices only. Clamped:
    // a typo (or a huge value) must not turn into megabytes of read-ahead
    // per queue.
    std::string read_ahead;
    if (cfg.contains("read_ahead_kb") && cfg["read_ahead_kb"].is_number_integer()) {
        const long long raw = cfg["read_ahead_kb"].get<long long>();
        const int clamped = static_cast<int>(std::clamp<long long>(raw, 0, kMaxReadAheadKb));
        if (clamped != raw) {
            Logger::warn("io_scheduler: read_ahead_kb=" + std::to_string(raw) +
                         " out of range, using " + std::to_string(clamped));
        }
        read_ahead = std::to_string(clamped);
    }

    sysutil::DirHandle dir(opendir("/sys/block"));
    if (!dir.valid()) {
        Logger::err("io_scheduler: cannot open /sys/block");
        return res;
    }

    struct dirent* entry;
    while ((entry = readdir(dir.get())) != nullptr) {
        if (entry->d_name[0] == '.') continue;

        const std::string dev = entry->d_name;
        const std::string qdir = std::string("/sys/block/") + dev + "/queue";

        // loop*: no scheduling needed, set none + disable stats
        if (dev.rfind("loop", 0) == 0) {
            bool wrote = false;
            if (try_write_scheduler(qdir, "none", wrote)) {
                res.configured++;
            }
            static_cast<void>(sysfs_write(qdir + "/iostats", "0"));
            static_cast<void>(sysfs_write(qdir + "/add_random", "0"));
            continue;
        }

        // Skip virtual/memory-backed devices and boot/rpmb partitions.
        if (!is_tunable_block_device(dev)) {
            res.skipped++;
            continue;
        }

        // Real storage: first available scheduler wins
        bool set = false;
        for (const auto& sched : pref_order) {
            bool wrote = false;
            if (try_write_scheduler(qdir, sched, wrote)) {
                Logger::debug("io_scheduler: " + dev + " -> " + sched +
                              (wrote ? "" : " (already active)"));
                set = true;
                break;
            }
        }

        if (!set) {
            Logger::warn("io_scheduler: " + dev + " — no suitable scheduler");
            res.failed++;
        } else {
            res.configured++;
        }

        // Disable iostat accounting (reduces per-I/O overhead)
        static_cast<void>(sysfs_write(qdir + "/iostats", "0"));
        // Don't contribute to kernel entropy pool from block events
        static_cast<void>(sysfs_write(qdir + "/add_random", "0"));

        if (!read_ahead.empty())
            static_cast<void>(sysfs_write(qdir + "/read_ahead_kb", read_ahead));
    }

    Logger::info("io_scheduler: configured=" + std::to_string(res.configured) +
                 " skipped="    + std::to_string(res.skipped)    +
                 " failed="     + std::to_string(res.failed));
    return res;
}
