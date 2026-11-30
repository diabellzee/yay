#include "logger.h"
#include "exec_util.h"

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <sys/inotify.h>
#include <sys/wait.h>
#include <poll.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>

static constexpr const char* CONFIG_DIR = "/data/adb/yay/config";
static constexpr const char* LOG_FILE   = "/data/adb/yay/run.log";
static constexpr const char* YAY_APPLY  = "/data/adb/modules/yay/bin/yay_apply";
static constexpr int         DEBOUNCE_MS = 1500;
// The flag lives in /data/adb/yay (persistent across module updates). The old
// location inside the module directory is wiped on every update — silently
// turning the watcher off — so it is only honoured as a legacy fallback;
// service.sh/customize.sh migrate it.
static constexpr const char* WATCH_CONFIG_FLAG        = "/data/adb/yay/enable_watch";
static constexpr const char* WATCH_CONFIG_FLAG_LEGACY = "/data/adb/modules/yay/enable_watch";

static bool flag_exists(const char* path) {
    return access(path, F_OK) == 0;
}

static volatile sig_atomic_t g_stop = 0;

// Self-pipe: the handler writes a byte so a poll() with NO timeout wakes for
// SIGTERM/SIGINT. That replaces the old "poll(5000) just to re-check g_stop"
// tick, which woke the process every 5 s forever — 17k wakeups/day doing
// nothing — and still had a window where a signal landing between the
// g_stop check and poll() was only noticed on the next tick.
static int g_sig_wr = -1;
static void on_signal(int) {
    const int saved = errno;
    g_stop = 1;
    if (g_sig_wr >= 0) {
        const char c = 0;
        static_cast<void>(!write(g_sig_wr, &c, 1));
    }
    errno = saved;
}

struct FileMode {
    const char* name;
    const char* mode;
};

static const FileMode MAPPINGS[] = {
    {"rules.json",       "--rules"},
    {"game_config.json", "--game"},
    {"io_config.json",   "--io"},
};

constexpr size_t kModeCount = sizeof(MAPPINGS) / sizeof(MAPPINGS[0]);

static void spawn_apply(const char* mode) {
    Logger::info(std::string("yay_watch: spawning yay_apply ") + mode);

    pid_t pid = fork();
    if (pid < 0) {
        Logger::err("yay_watch: fork failed");
        return;
    }
    if (pid == 0) {
        setsid();
        // Close stdin and redirect stdout/stderr to /dev/null so the
        // child does not inherit the watcher's log fd. yay_apply opens
        // its own log via Logger::init — inheriting our fd would cause
        // interleaved, non-atomic writes to run.log from two processes.
        int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        execl(YAY_APPLY, YAY_APPLY, mode, nullptr);
        _exit(127);
    }

    // Wait for completion — watcher is already async from main flow
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) { status = -1; break; }
    }
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    Logger::info(std::string("yay_watch: yay_apply ") + mode +
                 " exit=" + std::to_string(code));
}

// Scan one inotify read buffer for events matching a known config filename.
// Marks every match in `triggered` (does NOT stop at the first one) — a
// single editor save batch, or a sync tool touching multiple files close
// together, can legitimately produce events for more than one of
// rules.json / game_config.json / io_config.json in the same read().
// Returns true if at least one new mode was newly marked.
static bool scan_events(const char* buf, ssize_t len, std::array<bool, kModeCount>& triggered) {
    bool any_new = false;
    const char* ptr = buf;
    while (ptr < buf + len) {
        auto* ev = reinterpret_cast<const struct inotify_event*>(ptr);
        ptr += sizeof(struct inotify_event) + ev->len;
        if (ev->len == 0) continue;

        for (size_t i = 0; i < kModeCount; ++i) {
            if (strcmp(ev->name, MAPPINGS[i].name) == 0) {
                if (!triggered[i]) any_new = true;
                triggered[i] = true;
            }
        }
    }
    return any_new;
}

int main(int /*argc*/, char* /*argv*/[]) {
    Logger::init("yay_watch", LOG_FILE);
    Logger::info("yay_watch: starting");

    int sigpipe[2] = {-1, -1};
    if (pipe2(sigpipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        Logger::err("yay_watch: pipe2 failed");
        _exit(1);
    }
    g_sig_wr = sigpipe[1];

    struct sigaction sa {};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT,  &sa, nullptr);

    const bool config_watch_enabled =
        flag_exists(WATCH_CONFIG_FLAG) || flag_exists(WATCH_CONFIG_FLAG_LEGACY);

    if (!config_watch_enabled) {
        // Shouldn't normally happen — service.sh only starts yay_watch at
        // all when this sentinel is present — but if it was removed
        // between that check and this process actually starting (e.g.
        // toggled off in the webui mid-boot), exit cleanly rather than
        // idle forever doing nothing.
        Logger::info("yay_watch: config-watch not enabled, exiting");
        _exit(0);
    }

    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) {
        Logger::err("yay_watch: inotify_init1 failed");
        _exit(1);
    }

    // Watch the config directory — survives atomic editor saves (rename-on-write)
    int wd = inotify_add_watch(ifd, CONFIG_DIR, IN_CLOSE_WRITE | IN_MOVED_TO);
    if (wd < 0) {
        Logger::err(std::string("yay_watch: cannot watch ") + CONFIG_DIR);
        close(ifd);
        _exit(1);
    }

    // Buffer for inotify events. A single read() can return multiple events;
    // the kernel coalesces bursts. One event slot (sizeof header + NAME_MAX)
    // is only enough for a single event — with two files saved in quick
    // succession the second event would silently be dropped from that read().
    // 64 slots is far more than we will ever see in one burst but still tiny
    // in absolute terms (~4 KB on most systems).
    alignas(struct inotify_event)
    char buf[64 * (sizeof(struct inotify_event) + NAME_MAX + 1)];

    struct pollfd pfds[2] = {
        {ifd, POLLIN, 0},
        {sigpipe[0], POLLIN, 0},
    };

    Logger::info(std::string("yay_watch: watching ") + CONFIG_DIR);

    while (!g_stop) {
        // Sleep until inotify has something or a stop signal arrives.
        int ret = poll(pfds, 2, -1);
        if (ret < 0) {
            if (errno == EINTR) continue;
            Logger::err("yay_watch: poll error");
            break;
        }
        if (pfds[1].revents & POLLIN) break;   // stop requested
        if (!(pfds[0].revents & POLLIN)) continue;

        ssize_t len = read(ifd, buf, sizeof(buf));
        if (len <= 0) continue;

        std::array<bool, kModeCount> triggered{};
        scan_events(buf, len, triggered);

        bool any_triggered = false;
        for (bool t : triggered) any_triggered |= t;
        if (!any_triggered) continue;

        // Debounce: drain further events until quiet for DEBOUNCE_MS.
        // Handles editors that write multiple events per save, and keeps
        // scanning the drained events too — a file that changes again
        // during the debounce window, or a second config file that only
        // changes a moment later (e.g. a sync tool touching files one at
        // a time), still gets picked up instead of silently missed.
        Logger::debug("yay_watch: change detected, debouncing...");
        bool stopping = false;
        while (true) {
            int d = poll(pfds, 2, DEBOUNCE_MS);
            if (d <= 0) break;
            if (pfds[1].revents & POLLIN) { stopping = true; break; }
            const auto drained = read(ifd, buf, sizeof(buf));
            if (drained > 0) {
                scan_events(buf, drained, triggered);
            }
        }
        if (stopping) break;   // shutting down: don't start an apply now

        for (size_t i = 0; i < kModeCount; ++i) {
            if (triggered[i]) {
                spawn_apply(MAPPINGS[i].mode);
            }
        }
    }

    Logger::info("yay_watch: stopping");
    // No inotify_rm_watch(): closing the inotify fd releases every watch, and
    // the call's second parameter is `int` in glibc but `uint32_t` in bionic,
    // so there is no spelling of it that is warning-free on both.
    close(ifd);
    _exit(0);
}
