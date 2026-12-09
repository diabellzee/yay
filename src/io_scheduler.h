#pragma once
#include "json_config.h"

#include <string_view>

struct IOResult {
    int  configured = 0;
    int  skipped    = 0;
    int  failed     = 0;
};

enum class SchedulerState { Absent, Available, Active };

// Classify `sched` against a sysfs scheduler list such as
// "none [mq-deadline] kyber". Whole-token match only: "deadline" is NOT found
// inside "mq-deadline", and a later stand-alone "deadline" still is. The
// bracketed entry is the active one.
[[nodiscard]]
SchedulerState scheduler_state(std::string_view available, std::string_view sched) noexcept;

// Real storage queues only: loop/ram/zram/dm-*/nbd/sr and the mmcblk boot &
// rpmb partitions are never given a scheduler preference.
[[nodiscard]]
bool is_tunable_block_device(std::string_view dev) noexcept;

IOResult apply_io_scheduler(const Json& cfg);
