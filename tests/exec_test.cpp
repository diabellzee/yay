// Host-side tests for exec_util (deadline, stdin feeding, batch).
//
//   g++ -std=c++20 -I src tests/exec_test.cpp src/exec_util.cpp src/logger.cpp -o /tmp/exec_test

#include "exec_util.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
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

using Clock = std::chrono::steady_clock;
double secs_since(Clock::time_point t0)
{
    return std::chrono::duration<double>(Clock::now() - t0).count();
}

void test_basic()
{
    auto r = exec_cmd({"echo", "hi"});
    CHECK(r.ok());
    CHECK(r.stdout_str == "hi\n");

    r = exec_cmd({"sh", "-c", "echo out; echo err 1>&2; exit 3"});
    CHECK(r.exit_code == 3);
    CHECK(r.stdout_str.find("out") != std::string::npos);
    CHECK(r.stdout_str.find("err") != std::string::npos);   // stderr merged

    r = exec_cmd({"/nonexistent/yay-binary"});
    CHECK(r.exit_code == 127);
}

void test_stdin_is_devnull()
{
    // `cat` would block forever on an inherited terminal/pipe; with stdin on
    // /dev/null it sees EOF at once.
    const auto t0 = Clock::now();
    const auto r = exec_cmd({"sh", "-c", "cat; echo done"}, 5);
    CHECK(r.ok());
    CHECK(r.stdout_str == "done\n");
    CHECK(secs_since(t0) < 3.0);
}

void test_timeout_chatty_child()
{
    // Output never goes idle: the old "count idle poll intervals" timeout
    // would never have fired for this.
    const auto t0 = Clock::now();
    const auto r = exec_cmd({"sh", "-c", "while :; do echo x; done"}, 1);
    CHECK(r.exit_code == -1);
    CHECK(secs_since(t0) < 4.0);
    CHECK(r.stdout_str.size() <= kDefaultMaxOutputBytes);   // capped, not unbounded
}

void test_timeout_closed_stdout_hang()
{
    // Child closes stdout/stderr and then hangs: EOF is seen, but the wait
    // for exit must still honour the deadline.
    const auto t0 = Clock::now();
    const auto r = exec_cmd({"sh", "-c", "exec >&- 2>&-; sleep 30"}, 1);
    CHECK(r.exit_code == -1);
    CHECK(secs_since(t0) < 4.0);
}

void test_stdin_feed()
{
    const std::vector<std::string_view> cat{"cat"};
    auto r = exec_cmd_stdin(std::span<const std::string_view>(cat), "hello", std::chrono::seconds(5));
    CHECK(r.ok());
    CHECK(r.stdout_str == "hello");

    // Larger than a pipe buffer: only works if reading and writing overlap.
    const std::string big(300000, 'a');
    r = exec_cmd_stdin(std::span<const std::string_view>(cat), big, std::chrono::seconds(10));
    CHECK(r.ok());
    CHECK(r.stdout_str.size() == big.size());

    // Child that never reads stdin: bounded by the timeout, no hang, no SIGPIPE kill.
    const std::vector<std::string_view> sleeper{"sleep", "30"};
    const auto t0 = Clock::now();
    r = exec_cmd_stdin(std::span<const std::string_view>(sleeper), big, std::chrono::seconds(1));
    CHECK(r.exit_code == -1);
    CHECK(secs_since(t0) < 4.0);

    // Child that exits without reading: writing to a dead pipe must not kill us.
    const std::vector<std::string_view> truer{"true"};
    r = exec_cmd_stdin(std::span<const std::string_view>(truer), big, std::chrono::seconds(5));
    CHECK(r.ok());
}

void test_batch()
{
    std::vector<std::vector<std::string>> cmds;
    for (int i = 0; i < 20; ++i) {
        cmds.push_back({"sh", "-c", "echo n" + std::to_string(i)});
    }
    const auto res = exec_batch(cmds, 4);
    CHECK(res.size() == 20U);
    bool ordered = true;
    for (int i = 0; i < 20; ++i) {
        ordered = ordered && res[static_cast<size_t>(i)].ok() &&
                  res[static_cast<size_t>(i)].stdout_str == "n" + std::to_string(i) + "\n";
    }
    CHECK(ordered);

    // One wedged item is killed individually; the rest are unaffected.
    std::vector<std::vector<std::string>> mix{
        {"sh", "-c", "echo a"}, {"sleep", "30"}, {"sh", "-c", "echo c"}, {"sh", "-c", "exit 2"}};
    const auto t0 = Clock::now();
    const auto r2 = exec_batch(mix, 4, std::chrono::seconds(1), std::chrono::seconds(20));
    CHECK(r2[0].ok() && r2[0].stdout_str == "a\n");
    CHECK(r2[1].exit_code == -1);
    CHECK(r2[2].ok() && r2[2].stdout_str == "c\n");
    CHECK(r2[3].exit_code == 2);
    CHECK(secs_since(t0) < 5.0);

    // Whole-batch budget: running children are killed, unstarted ones fail.
    std::vector<std::vector<std::string>> slow(6, std::vector<std::string>{"sleep", "30"});
    const auto t1 = Clock::now();
    const auto r3 = exec_batch(slow, 2, std::chrono::seconds(30), std::chrono::seconds(1));
    bool all_failed = true;
    for (const auto& r : r3) all_failed = all_failed && !r.ok();
    CHECK(all_failed);
    CHECK(secs_since(t1) < 5.0);

    CHECK(exec_batch(std::span<const std::vector<std::string>>{}).empty());
}

void test_sysfs()
{
    const fs::path f = fs::temp_directory_path() / ("yay_exec_test_" + std::to_string(::getpid()));
    { std::ofstream(f, std::ios::trunc) << "0"; }   // sysfs nodes pre-exist; write never creates
    CHECK(sysfs_write(f.string(), "42"));
    CHECK(sysfs_read(f.string()) == "42");
    { std::ofstream(f, std::ios::trunc) << "abc\n"; }
    CHECK(sysfs_read(f.string()) == "abc");   // trailing newline trimmed
    CHECK(sysfs_read("/nonexistent/yay").empty());
    fs::remove(f);
}
} // namespace

int main()
{
    test_basic();
    test_stdin_is_devnull();
    test_timeout_chatty_child();
    test_timeout_closed_stdout_hang();
    test_stdin_feed();
    test_batch();
    test_sysfs();
    std::printf("%d checks, %d failed\n", g_total, g_failed);
    return g_failed == 0 ? 0 : 1;
}
