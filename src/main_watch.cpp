// yay_watch — inotify watcher: re-applies a config the moment its file changes.
//
//   yay_watch --start   detach and run in the background (idempotent)
//   yay_watch --stop    stop the running instance
//   yay_watch --run     run in the foreground (debugging)
//
// Zero polling: one poll() with no timeout over {inotify fd, signal pipe}.
// Applies are serialised by yay_apply's own lock; the watcher never runs two
// at once and a SIGTERM during an apply stops the child instead of waiting.

#include "daemon_util.h"
#include "logger.h"

#include <sys/stat.h>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/inotify.h>
#include <sys/wait.h>
#include <unistd.h>

static constexpr const char* CONFIG_DIR = "/data/adb/yay/config";
static constexpr const char* LOG_FILE   = "/data/adb/yay/run.log";
static constexpr const char* LOCK_PATH  = "/data/adb/yay/cache/yay_watch.lock";
static constexpr const char* YAY_APPLY  = "/data/adb/modules/yay/bin/yay_apply";
static constexpr int         DEBOUNCE_MS = 1500;
// The flag lives in /data/adb/yay (persistent across module updates). The old
// location inside the module directory is wiped on every update, so it is
// only honoured as a legacy fallback; service.sh/customize.sh migrate it.
static constexpr const char* WATCH_CONFIG_FLAG        = "/data/adb/yay/enable_watch";
static constexpr const char* WATCH_CONFIG_FLAG_LEGACY = "/data/adb/modules/yay/enable_watch";

namespace {

using Clock = std::chrono::steady_clock;

struct FileMode {
    const char* name;
    const char* mode;
};

// Order matters when several files change in one debounce window.
constexpr FileMode MAPPINGS[] = {
    {"rules.json",       "--rules"},
    {"game_config.json", "--game"},
    {"io_config.json",   "--io"},
};
constexpr std::size_t kModeCount = sizeof(MAPPINGS) / sizeof(MAPPINGS[0]);

bool flag_exists(const char* path)
{
    return ::access(path, F_OK) == 0;
}

// Run `yay_apply <mode>` and wait for it — but stay responsive to a stop
// request: on SIGTERM the child is terminated instead of being waited for.
void spawn_apply(const daemon_util::Signals& sig, const char* mode)
{
    const pid_t pid = ::fork();
    if (pid < 0) {
        Logger::err(std::string("watch: fork failed: ") + std::strerror(errno));
        return;
    }
    if (pid == 0) {
        ::setsid();
        const int dn = ::open("/dev/null", O_RDWR);
        if (dn >= 0) {
            ::dup2(dn, STDIN_FILENO);
            ::dup2(dn, STDOUT_FILENO);
            ::dup2(dn, STDERR_FILENO);
            if (dn > STDERR_FILENO) ::close(dn);
        }
        ::execl(YAY_APPLY, YAY_APPLY, mode, static_cast<char*>(nullptr));
        ::_exit(127);
    }

    int status = 0;
    for (;;) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            Logger::info(std::string("watch: yay_apply ") + mode + " exit=" + std::to_string(code));
            return;
        }
        if (r < 0 && errno != EINTR) {
            Logger::warn(std::string("watch: waitpid failed: ") + std::strerror(errno));
            return;
        }
        if (daemon_util::Signals::stop_requested()) {
            Logger::info(std::string("watch: stop requested — terminating yay_apply ") + mode);
            static_cast<void>(::kill(pid, SIGTERM));
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            return;
        }
        struct pollfd p {sig.fd(), POLLIN, 0};
        if (::poll(&p, 1, 250) > 0 && (p.revents & POLLIN) != 0) {
            sig.drain();
        }
    }
}

// Collect the modes whose file changed. Returns false when the watched
// directory itself went away (IN_IGNORED) — the watch is dead then.
bool scan_events(const char* buf, ssize_t len, bool (&pending)[kModeCount])
{
    bool dir_alive = true;
    const char* p = buf;
    const char* end = buf + len;
    while (p + sizeof(struct inotify_event) <= end) {
        const auto* ev = reinterpret_cast<const struct inotify_event*>(p);
        p += sizeof(struct inotify_event) + ev->len;

        if ((ev->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) != 0U) {
            dir_alive = false;
            continue;
        }
        if (ev->len == 0U) continue;
        for (std::size_t i = 0; i < kModeCount; ++i) {
            if (std::strcmp(ev->name, MAPPINGS[i].name) == 0) {
                pending[i] = true;
            }
        }
    }
    return dir_alive;
}

int run_daemon()
{
    Logger::init("yay_watch", LOG_FILE);

    if (!flag_exists(WATCH_CONFIG_FLAG) && !flag_exists(WATCH_CONFIG_FLAG_LEGACY)) {
        Logger::info("watch: not enabled — exiting");
        return 0;
    }

    const daemon_util::Fd lock = daemon_util::acquire_lock(LOCK_PATH);
    if (!lock.valid()) {
        Logger::info("watch: already running");
        return 0;
    }

    daemon_util::Signals sig;
    if (!sig.install()) {
        Logger::err("watch: cannot install signal handlers");
        return 1;
    }

    const int ifd = ::inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    if (ifd < 0) {
        Logger::err(std::string("watch: inotify_init1 failed: ") + std::strerror(errno));
        return 1;
    }
    const daemon_util::Fd ifd_guard(ifd);

    // IN_CLOSE_WRITE covers in-place writes; IN_MOVED_TO covers the atomic
    // tmp+rename saves the WebUI and save_json() perform.
    const int wd = ::inotify_add_watch(
        ifd, CONFIG_DIR, IN_CLOSE_WRITE | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF);
    if (wd < 0) {
        Logger::err(std::string("watch: inotify_add_watch(") + CONFIG_DIR + ") failed: " +
                    std::strerror(errno));
        return 1;
    }

    Logger::info(std::string("watch: started, watching ") + CONFIG_DIR);

    bool pending[kModeCount] = {};
    bool any_pending = false;
    Clock::time_point last_event{};
    alignas(struct inotify_event) char buf[4096];

    while (!daemon_util::Signals::stop_requested()) {
        int timeout_ms = -1;
        if (any_pending) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now() - last_event).count();
            timeout_ms = elapsed >= DEBOUNCE_MS ? 0 : static_cast<int>(DEBOUNCE_MS - elapsed);
        }

        struct pollfd pfds[2] = {{ifd, POLLIN, 0}, {sig.fd(), POLLIN, 0}};
        const int rc = ::poll(pfds, 2, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            Logger::err(std::string("watch: poll failed: ") + std::strerror(errno));
            return 1;
        }

        if ((pfds[1].revents & POLLIN) != 0) {
            sig.drain();
            static_cast<void>(daemon_util::Signals::take_reload()); // SIGHUP: nothing to reload
            continue;
        }

        if ((pfds[0].revents & POLLIN) != 0) {
            for (;;) {
                const ssize_t n = ::read(ifd, buf, sizeof(buf));
                if (n <= 0) break; // EAGAIN / EOF
                if (!scan_events(buf, n, pending)) {
                    Logger::err("watch: config directory vanished — exiting");
                    return 1;
                }
                for (std::size_t i = 0; i < kModeCount; ++i) {
                    if (pending[i] && !any_pending) {
                        any_pending = true;
                    }
                }
                last_event = Clock::now();
            }
            continue;
        }

        if (rc == 0 && any_pending) {
            bool todo[kModeCount];
            for (std::size_t i = 0; i < kModeCount; ++i) {
                todo[i] = pending[i];
                pending[i] = false;
            }
            any_pending = false;

            for (std::size_t i = 0; i < kModeCount; ++i) {
                if (!todo[i]) continue;
                if (daemon_util::Signals::stop_requested()) break;
                Logger::info(std::string("watch: change detected -> yay_apply ") + MAPPINGS[i].mode);
                spawn_apply(sig, MAPPINGS[i].mode);
            }
        }
    }

    Logger::info("watch: stopping");
    return 0;
}

int cmd_start()
{
    const pid_t holder = daemon_util::lock_holder(LOCK_PATH);
    if (holder > 1) {
        std::printf("yay_watch: already running (pid %d)\n", static_cast<int>(holder));
        return 0;
    }
    if (!flag_exists(WATCH_CONFIG_FLAG) && !flag_exists(WATCH_CONFIG_FLAG_LEGACY)) {
        std::puts("yay_watch: not enabled");
        return 3;
    }
    if (!daemon_util::detach_and_run(run_daemon)) {
        std::fputs("yay_watch: failed to start\n", stderr);
        return 1;
    }
    std::puts("yay_watch: started");
    return 0;
}

int cmd_stop()
{
    const pid_t holder = daemon_util::lock_holder(LOCK_PATH);
    if (holder <= 1) {
        std::puts("yay_watch: not running");
        return 0;
    }

    static_cast<void>(::kill(holder, SIGTERM));
    for (int i = 0; i < 60 && daemon_util::lock_holder(LOCK_PATH) > 1; ++i) {
        ::poll(nullptr, 0, 100);
    }
    if (daemon_util::lock_holder(LOCK_PATH) > 1) {
        static_cast<void>(::kill(holder, SIGKILL));
        ::poll(nullptr, 0, 200);
    }
    std::puts("yay_watch: stopped");
    return 0;
}

} // namespace

int main(int argc, char* argv[])
{
    // Everything yay creates (logs, caches, status files) is root-only by default.
    ::umask(077);

    const char* mode = argc > 1 ? argv[1] : "--run";

    if (std::strcmp(mode, "--start") == 0) return cmd_start();
    if (std::strcmp(mode, "--stop") == 0)  return cmd_stop();
    if (std::strcmp(mode, "--run") == 0)   return run_daemon();

    std::fprintf(stderr, "usage: %s [--start | --stop | --run]\n", argv[0]);
    return 64;
}
