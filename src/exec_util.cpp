#include "exec_util.h"
#include "logger.h"
#include "sys_util.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using sysutil::FileDescriptor;
using Clock = std::chrono::steady_clock;

constexpr size_t kReadBufferSize = 8192U;
constexpr size_t kSysfsReadBufferSize = 1024U;
constexpr std::chrono::milliseconds kPollInterval{200};
constexpr int kMaxReadsPerDrain = 64; // fairness: don't starve the deadline check

// ─── process plumbing ────────────────────────────────────────────────────

[[nodiscard]]
bool set_nonblocking(int fd) noexcept
{
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

[[nodiscard]]
std::vector<std::string> own_args(std::span<const std::string_view> argv)
{
    std::vector<std::string> out;
    out.reserve(argv.size());
    for (const auto a : argv) {
        out.emplace_back(a);
    }
    return out;
}

// Runs in the forked child: only async-signal-safe calls, never returns.
[[noreturn]]
void run_child(int stdin_fd, int out_wr, char* const* argv) noexcept
{
    int in = stdin_fd;
    if (in < 0) {
        in = ::open("/dev/null", O_RDONLY);
    }
    if (in >= 0) {
        ::dup2(in, STDIN_FILENO);
        if (in > STDERR_FILENO) {
            ::close(in);
        }
    }
    ::dup2(out_wr, STDOUT_FILENO);
    ::dup2(out_wr, STDERR_FILENO);
    if (out_wr > STDERR_FILENO) {
        ::close(out_wr);
    }
    ::execvp(argv[0], argv);
    ::_exit(127);
}

// fork+exec `args` with stdout+stderr merged into a pipe (read end returned in
// `out_rd`, non-blocking) and stdin either /dev/null or a pipe (`in_wr`,
// non-blocking). Returns the pid, or -1.
[[nodiscard]]
pid_t spawn(std::vector<std::string> args, bool with_stdin,
            FileDescriptor& out_rd, FileDescriptor& in_wr) noexcept
{
    if (args.empty()) {
        return -1;
    }

    try {
        int op[2] = {-1, -1};
        if (::pipe2(op, O_CLOEXEC) < 0) {
            Logger::err(std::string("exec_util: pipe2 failed: ") + std::strerror(errno));
            return -1;
        }
        FileDescriptor out_r(op[0]);
        FileDescriptor out_w(op[1]);

        FileDescriptor in_r;
        FileDescriptor in_w;
        if (with_stdin) {
            int ip[2] = {-1, -1};
            if (::pipe2(ip, O_CLOEXEC) < 0) {
                Logger::err(std::string("exec_util: pipe2(stdin) failed: ") + std::strerror(errno));
                return -1;
            }
            in_r.reset(ip[0]);
            in_w.reset(ip[1]);
        }

        std::vector<char*> raw;
        raw.reserve(args.size() + 1U);
        for (auto& a : args) {
            raw.push_back(a.data());
        }
        raw.push_back(nullptr);

        const pid_t pid = ::fork();
        if (pid < 0) {
            Logger::err(std::string("exec_util: fork failed: ") + std::strerror(errno));
            return -1;
        }
        if (pid == 0) {
            run_child(in_r.get(), out_w.get(), raw.data());
        }

        out_w.reset();
        in_r.reset();
        static_cast<void>(set_nonblocking(out_r.get()));
        if (in_w.valid()) {
            static_cast<void>(set_nonblocking(in_w.get()));
        }
        out_rd = std::move(out_r);
        in_wr = std::move(in_w);
        return pid;
    } catch (...) {
        return -1;
    }
}

// Non-blocking reap. True when the child is gone (exit_code filled; -1 when
// it died from a signal or waitpid failed).
[[nodiscard]]
bool try_reap(pid_t pid, int& exit_code) noexcept
{
    int status = 0;
    pid_t r;
    do {
        r = ::waitpid(pid, &status, WNOHANG);
    } while (r < 0 && errno == EINTR);

    if (r == 0) {
        return false;
    }
    if (r < 0) {
        exit_code = -1;
        return true;
    }
    exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return true;
}

void kill_and_reap(pid_t pid) noexcept
{
    static_cast<void>(::kill(pid, SIGKILL));
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
}

// Read whatever is available right now from a non-blocking fd. Returns false
// once the writer side is closed (EOF) or the fd is unusable.
[[nodiscard]]
bool drain_fd(int fd, std::string& out, size_t cap) noexcept
{
    try {
        char buf[kReadBufferSize];
        for (int i = 0; i < kMaxReadsPerDrain; ++i) {
            const ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n > 0) {
                const auto got = static_cast<size_t>(n);
                if (out.size() < cap) {
                    out.append(buf, std::min(got, cap - out.size()));
                }
                continue;
            }
            if (n == 0) {
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            return errno == EAGAIN || errno == EWOULDBLOCK;
        }
        return true;
    } catch (...) {
        return false;
    }
}

// Ignore SIGPIPE while feeding a child's stdin; restore on scope exit.
class SigPipeGuard {
public:
    SigPipeGuard() noexcept
    {
        struct sigaction ign {};
        ign.sa_handler = SIG_IGN;
        sigemptyset(&ign.sa_mask);
        active_ = ::sigaction(SIGPIPE, &ign, &old_) == 0;
    }
    SigPipeGuard(const SigPipeGuard&) = delete;
    SigPipeGuard& operator=(const SigPipeGuard&) = delete;
    ~SigPipeGuard() noexcept
    {
        if (active_) {
            static_cast<void>(::sigaction(SIGPIPE, &old_, nullptr));
        }
    }

private:
    struct sigaction old_ {};
    bool active_ = false;
};

[[nodiscard]]
ExecResult exec_impl(std::span<const std::string_view> argv,
                     std::string_view input,
                     std::chrono::seconds timeout) noexcept
{
    ExecResult result;
    if (argv.empty()) {
        return result;
    }

    try {
        const bool has_input = !input.empty();
        std::optional<SigPipeGuard> sigpipe;
        if (has_input) {
            sigpipe.emplace();
        }

        FileDescriptor out_rd;
        FileDescriptor in_wr;
        const pid_t pid = spawn(own_args(argv), has_input, out_rd, in_wr);
        if (pid < 0) {
            return result;
        }

        const bool bounded = timeout.count() > 0;
        const auto deadline = bounded ? Clock::now() + timeout : Clock::time_point::max();

        size_t in_off = 0U;
        bool out_open = true;
        bool reaped = false;
        bool timed_out = false;
        int exit_code = -1;

        while (out_open) {
            int wait_ms = static_cast<int>(kPollInterval.count());
            if (bounded) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - Clock::now());
                if (left.count() <= 0) {
                    timed_out = true;
                    break;
                }
                wait_ms = static_cast<int>(std::min<long long>(wait_ms, left.count()));
            }

            struct pollfd pfds[2];
            nfds_t nfds = 0;
            pfds[nfds++] = {out_rd.get(), POLLIN, 0};
            const bool feeding = in_wr.valid() && in_off < input.size();
            if (feeding) {
                pfds[nfds++] = {in_wr.get(), POLLOUT, 0};
            }

            const int rc = ::poll(pfds, nfds, wait_ms);
            if (rc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }

            if (rc == 0) {
                // Idle. The child may already be gone while a grandchild
                // keeps the pipe open — don't wait for an EOF that never comes.
                if (try_reap(pid, exit_code)) {
                    reaped = true;   // read below: skips the post-EOF wait
                    static_cast<void>(drain_fd(out_rd.get(), result.stdout_str, kDefaultMaxOutputBytes));
                    break;
                }
                continue;
            }

            if ((pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                if (!drain_fd(out_rd.get(), result.stdout_str, kDefaultMaxOutputBytes)) {
                    out_open = false;
                }
            }

            if (nfds == 2 && (pfds[1].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
                const ssize_t w = ::write(in_wr.get(), input.data() + in_off, input.size() - in_off);
                if (w > 0) {
                    in_off += static_cast<size_t>(w);
                } else if (w < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                    in_off = input.size(); // child closed stdin early — stop feeding
                }
                if (in_off >= input.size()) {
                    in_wr.reset(); // EOF for the child
                }
            }
        }

        in_wr.reset();

        if (!reaped && !timed_out) {
            // Output closed; the child should be exiting. Wait for it, but
            // never past the deadline (a child can close stdout and hang).
            int backoff_ms = 1;
            for (;;) {
                if (try_reap(pid, exit_code)) {
                    break;
                }
                if (bounded && Clock::now() >= deadline) {
                    timed_out = true;
                    break;
                }
                ::poll(nullptr, 0, backoff_ms);
                backoff_ms = std::min(backoff_ms * 2, 20);
            }
        }

        if (timed_out) {
            Logger::warn("exec_util: command timed out, killing: " + std::string(argv[0]));
            kill_and_reap(pid);
            result.exit_code = -1;
            return result;
        }

        result.exit_code = exit_code;
        return result;
    } catch (...) {
        return ExecResult{};
    }
}

struct BatchChild {
    pid_t pid = -1;
    FileDescriptor read_fd;
    Clock::time_point deadline;
    size_t result_index = 0U;
    bool eof = false;
};

} // namespace

ExecResult exec_cmd(
    std::span<const std::string_view> argv,
    std::chrono::seconds timeout) noexcept
{
    return exec_impl(argv, {}, timeout);
}

ExecResult exec_cmd(
    std::initializer_list<std::string_view> argv,
    int timeout_sec) noexcept
{
    return exec_impl(
        std::span<const std::string_view>(argv.begin(), argv.size()),
        {},
        std::chrono::seconds(timeout_sec));
}

ExecResult exec_cmd_stdin(
    std::span<const std::string_view> argv,
    std::string_view input,
    std::chrono::seconds timeout) noexcept
{
    return exec_impl(argv, input, timeout);
}

std::vector<ExecResult> exec_batch(
    std::span<const std::vector<std::string>> commands,
    size_t max_concurrent,
    std::chrono::seconds item_timeout,
    std::chrono::seconds total_budget,
    size_t max_consecutive_spawn_failures) noexcept
{
    std::vector<ExecResult> results(commands.size());
    if (commands.empty()) {
        return results;
    }

    try {
        const auto batch_deadline = Clock::now() + total_budget;
        const size_t concurrency =
            std::max<size_t>(1U, std::min(max_concurrent, commands.size()));
        const size_t spawn_failure_limit =
            std::max<size_t>(1U, max_consecutive_spawn_failures);

        std::vector<BatchChild> in_flight;
        in_flight.reserve(concurrency);

        size_t next_to_start = 0U;
        size_t consecutive_spawn_failures = 0U;
        bool spawn_circuit_open = false;

        // A run of back-to-back fork()/pipe2() failures means the system is
        // out of fds or process slots: stop hammering it and fail the rest.
        auto try_start_next = [&]() noexcept {
            while (in_flight.size() < concurrency && next_to_start < commands.size()) {
                if (Clock::now() >= batch_deadline) {
                    return;
                }
                if (spawn_circuit_open) {
                    results[next_to_start] = ExecResult{-1, {}};
                    ++next_to_start;
                    continue;
                }

                BatchChild child;
                child.result_index = next_to_start;
                FileDescriptor unused_stdin;
                child.pid = spawn(commands[next_to_start], false, child.read_fd, unused_stdin);
                child.deadline = Clock::now() + item_timeout;

                if (child.pid < 0) {
                    results[next_to_start] = ExecResult{-1, {}};
                    ++next_to_start;
                    if (++consecutive_spawn_failures >= spawn_failure_limit) {
                        Logger::err(
                            "exec_util: " + std::to_string(consecutive_spawn_failures) +
                            " consecutive spawn failures — aborting remaining spawns in this batch");
                        spawn_circuit_open = true;
                    }
                    continue;
                }

                consecutive_spawn_failures = 0U;
                in_flight.push_back(std::move(child));
                ++next_to_start;
            }
        };

        try_start_next();

        std::vector<struct pollfd> pfds;
        pfds.reserve(concurrency);

        while (!in_flight.empty()) {
            if (Clock::now() >= batch_deadline) {
                break;
            }

            // Children that already closed their output only await reaping:
            // poll briefly instead of sleeping the full interval for them.
            bool any_eof = false;
            pfds.resize(in_flight.size());
            for (size_t i = 0; i < in_flight.size(); ++i) {
                any_eof = any_eof || in_flight[i].eof;
                pfds[i] = {in_flight[i].eof ? -1 : in_flight[i].read_fd.get(), POLLIN, 0};
            }

            const int wait_ms = any_eof ? 5 : static_cast<int>(kPollInterval.count());
            const int ret = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), wait_ms);
            if (ret < 0 && errno != EINTR) {
                Logger::err("exec_util: batch poll error");
                break;
            }

            if (ret > 0) {
                for (size_t i = 0U; i < in_flight.size(); ++i) {
                    if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                        continue;
                    }
                    auto& child = in_flight[i];
                    if (!drain_fd(child.read_fd.get(),
                                  results[child.result_index].stdout_str,
                                  kDefaultMaxOutputBytes)) {
                        child.eof = true;
                    }
                }
            }

            const auto now = Clock::now();
            for (size_t i = 0U; i < in_flight.size();) {
                auto& child = in_flight[i];
                int exit_code = -1;
                bool done = false;

                if (try_reap(child.pid, exit_code)) {
                    static_cast<void>(drain_fd(child.read_fd.get(),
                                               results[child.result_index].stdout_str,
                                               kDefaultMaxOutputBytes));
                    results[child.result_index].exit_code = exit_code;
                    done = true;
                } else if (now >= child.deadline) {
                    Logger::warn("exec_util: batch item timed out, killing");
                    kill_and_reap(child.pid);
                    results[child.result_index].exit_code = -1;
                    done = true;
                }

                if (done) {
                    if (i + 1U != in_flight.size()) {
                        in_flight[i] = std::move(in_flight.back());
                    }
                    in_flight.pop_back();
                } else {
                    ++i;
                }
            }

            try_start_next();
        }

        // Budget exhausted / poll error: nothing may be left running, and
        // anything unstarted is reported as failed — never as success.
        if (!in_flight.empty()) {
            Logger::warn("exec_util: batch budget exhausted, killing " +
                         std::to_string(in_flight.size()) + " in-flight command(s)");
            for (auto& child : in_flight) {
                kill_and_reap(child.pid);
                results[child.result_index].exit_code = -1;
            }
            in_flight.clear();
        }
        for (size_t i = next_to_start; i < commands.size(); ++i) {
            results[i] = ExecResult{-1, {}};
        }
    } catch (...) {
        Logger::err("exec_util: exception in exec_batch");
    }

    return results;
}

bool sysfs_write(std::string_view path, std::string_view value) noexcept
{
    try {
        const std::string owned(path);
        FileDescriptor fd(::open(owned.c_str(), O_WRONLY | O_CLOEXEC));
        if (!fd.valid()) {
            return false;
        }
        return sysutil::write_all(fd.get(), value);
    } catch (...) {
        return false;
    }
}

std::string sysfs_read(std::string_view path) noexcept
{
    try {
        const std::string owned(path);
        FileDescriptor fd(::open(owned.c_str(), O_RDONLY | O_CLOEXEC));
        if (!fd.valid()) {
            return {};
        }

        char buf[kSysfsReadBufferSize];
        ssize_t n;
        do {
            n = ::read(fd.get(), buf, sizeof(buf) - 1U);
        } while (n < 0 && errno == EINTR);
        if (n <= 0) {
            return {};
        }

        std::string out(buf, static_cast<size_t>(n));
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
            out.pop_back();
        }
        return out;
    } catch (...) {
        return {};
    }
}
