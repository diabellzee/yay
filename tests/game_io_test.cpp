// Host-side tests for the pure helpers of game_mode / io_scheduler.
//
//   g++ -std=c++20 -I src -I <nlohmann> tests/game_io_test.cpp src/game_mode.cpp \
//       src/io_scheduler.cpp src/exec_util.cpp src/json_config.cpp src/logger.cpp -o /tmp/game_io_test

#include "game_mode.h"
#include "io_scheduler.h"

#include <cstdio>

namespace {
int g_failed = 0, g_total = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_total;                                                               \
        if (!(cond)) {                                                           \
            ++g_failed;                                                          \
            std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

void test_purge_guard()
{
    const std::string pkg = "com.garena.game.df";
    const std::string root = "/data/media/0/Android/data/";

    CHECK(is_safe_purge_target(root + pkg + "/files/log", pkg));
    CHECK(is_safe_purge_target("/data/media/0/Android/obb/" + pkg + "/logs", pkg));

    // The package must be the FIRST segment: another app's dir containing a
    // sub-directory named like this package used to pass.
    CHECK(!is_safe_purge_target(root + "com.other.app/" + pkg + "/logs", pkg));
    CHECK(!is_safe_purge_target(root + "com.other.app/files/" + pkg, pkg));
    // Another app's directory outright.
    CHECK(!is_safe_purge_target(root + "com.other.app/files/log", pkg));
    // A package that merely starts with the same text.
    CHECK(!is_safe_purge_target(root + pkg + "x/files", pkg));

    // The app root itself / nothing below it.
    CHECK(!is_safe_purge_target(root + pkg, pkg));
    CHECK(!is_safe_purge_target(root + pkg + "/", pkg));
    CHECK(!is_safe_purge_target(root + pkg + "//files", pkg));

    // Traversal, wrong roots, relative paths, bad package names.
    CHECK(!is_safe_purge_target(root + pkg + "/../com.other.app/x", pkg));
    CHECK(!is_safe_purge_target("/sdcard/Android/data/" + pkg + "/files", pkg));
    CHECK(!is_safe_purge_target("/data/media/0/DCIM/" + pkg + "/x", pkg));
    CHECK(!is_safe_purge_target("Android/data/" + pkg + "/x", pkg));
    CHECK(!is_safe_purge_target("", pkg));
    CHECK(!is_safe_purge_target(root + "a/b", "a/b"));
    CHECK(!is_safe_purge_target(root + "x/y", ""));
}

void test_scheduler_state()
{
    CHECK(scheduler_state("none [mq-deadline] kyber bfq", "kyber") == SchedulerState::Available);
    CHECK(scheduler_state("none [mq-deadline] kyber bfq", "mq-deadline") == SchedulerState::Active);
    CHECK(scheduler_state("none [mq-deadline] kyber bfq", "none") == SchedulerState::Available);
    CHECK(scheduler_state("none [mq-deadline] kyber bfq", "bfq") == SchedulerState::Available);

    // Whole tokens only: "deadline" is not inside "mq-deadline" ...
    CHECK(scheduler_state("none [mq-deadline] kyber", "deadline") == SchedulerState::Absent);
    // ... but a later stand-alone "deadline" IS found (first-occurrence bug).
    CHECK(scheduler_state("none [mq-deadline] deadline cfq", "deadline") == SchedulerState::Available);
    CHECK(scheduler_state("[deadline] cfq", "deadline") == SchedulerState::Active);

    CHECK(scheduler_state("", "kyber") == SchedulerState::Absent);
    CHECK(scheduler_state("none kyber", "") == SchedulerState::Absent);
    CHECK(scheduler_state("none  kyber ", "kyber") == SchedulerState::Available);
}

void test_block_devices()
{
    CHECK(is_tunable_block_device("sda"));
    CHECK(is_tunable_block_device("mmcblk0"));
    CHECK(is_tunable_block_device("nvme0n1"));
    CHECK(!is_tunable_block_device("zram0"));
    CHECK(!is_tunable_block_device("ram3"));
    CHECK(!is_tunable_block_device("dm-5"));
    CHECK(!is_tunable_block_device("nbd0"));
    CHECK(!is_tunable_block_device("sr0"));
    CHECK(!is_tunable_block_device("mmcblk0boot0"));
    CHECK(!is_tunable_block_device("mmcblk0rpmb"));
}
} // namespace

int main()
{
    test_purge_guard();
    test_scheduler_state();
    test_block_devices();
    std::printf("%d checks, %d failed\n", g_total, g_failed);
    return g_failed == 0 ? 0 : 1;
}
