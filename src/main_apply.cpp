#include "daemon_util.h"
#include "exec_util.h"
#include "game_mode.h"
#include "io_scheduler.h"
#include "json_config.h"
#include "logger.h"
#include "rules_engine.h"
#include "sys_util.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <optional>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

// ─── Data paths — all under /data/adb/yay/ ───────────────────────────────────
static constexpr const char* LOG_FILE      = "/data/adb/yay/run.log";
static constexpr const char* RULES_JSON    = "/data/adb/yay/config/rules.json";
static constexpr const char* GAME_JSON     = "/data/adb/yay/config/game_config.json";
static constexpr const char* IO_JSON       = "/data/adb/yay/config/io_config.json";
static constexpr const char* NET_JSON      = "/data/adb/yay/config/net_config.json";
// Component disable / appops overrides are persistent Android-side state, so
// rules.json is tracked by a hash (fast path) AND a journal of what was
// actually applied (diff, revert) — see rules_engine.h. Game mode and the
// I/O scheduler are runtime state Android resets every boot: they always
// re-apply, no hash involved.
static constexpr const char* RULES_HASH    = "/data/adb/yay/cache/rules.hash";
static constexpr const char* RULES_JOURNAL = "/data/adb/yay/cache/rules.applied.json";
static constexpr const char* APPLY_LOCK    = "/data/adb/yay/cache/apply.lock";
static constexpr const char* FSTRIM_STAMP  = "/data/adb/yay/cache/fstrim.stamp";

static constexpr long long kFstrimMinIntervalSec = 3LL * 24LL * 3600LL;
static constexpr int       kFstrimDelayMs        = 180 * 1000;
static constexpr int       kLockWaitSec          = 120;

// Exit codes. 0 = everything applied, 1 = ran but something failed (partial),
// 2 = a config could not be loaded/validated, 64 = bad usage, 75 = busy.
static constexpr int kExitOk = 0, kExitPartial = 1, kExitConfig = 2, kExitUsage = 64, kExitBusy = 75;

namespace {

enum class Mode { None, Boot, Rules, Game, Cleanup, Io, Full, Revert, RotateLog, Post };

void usage()
{
    std::fputs(
        "usage: yay_apply <mode> [options]\n"
        "  --boot           io scheduler + rules + game downscale (boot-time work)\n"
        "  --rules          apply rules.json   [--force] [--dry-run] [--config PATH]\n"
        "  --game           game downscale + log cleanup\n"
        "  --cleanup        game log cleanup only\n"
        "  --io             I/O scheduler tuning\n"
        "  --full           everything, forced (module install)\n"
        "  --revert         undo everything the rules journal applied  [--dry-run]\n"
        "  --rotate-log     rotate run.log (run.log -> .1 -> .2)\n",
        stderr);
}

// Serialises concurrent applies (UI button + inotify watcher + boot).
class ApplyLock {
public:
    ApplyLock() = default;
    ApplyLock(const ApplyLock&) = delete;
    ApplyLock& operator=(const ApplyLock&) = delete;
    ~ApplyLock() { release(); }

    [[nodiscard]] bool acquire(int wait_sec)
    {
        fd_.reset(::open(APPLY_LOCK, O_RDWR | O_CREAT | O_CLOEXEC, 0600));
        if (!fd_.valid()) {
            // No cache dir yet: better to run unserialised than not at all.
            Logger::warn("yay: cannot open apply lock — continuing without it");
            return true;
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(wait_sec);
        for (;;) {
            if (::flock(fd_.get(), LOCK_EX | LOCK_NB) == 0) {
                return true;
            }
            if (errno != EWOULDBLOCK && errno != EINTR) {
                return true; // lock facility broken: don't block real work
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            ::poll(nullptr, 0, 200);
        }
    }

    void release() { fd_.reset(); } // closing drops the flock

private:
    sysutil::FileDescriptor fd_;
};

// Load a config file and reject it outright if it doesn't have the expected
// shape for `kind` (see validate_config_shape): a structurally wrong config
// never reaches the apply layer.
[[nodiscard]]
std::optional<Json> load_and_validate(const char* path, ConfigKind kind)
{
    auto cfg = load_json(path);
    if (!cfg) {
        Logger::err(std::string("yay: cannot load ") + path);
        return std::nullopt;
    }

    std::string error;
    if (!validate_config_shape(*cfg, kind, &error)) {
        Logger::err(std::string("yay: ") + path + " failed shape validation: " + error);
        return std::nullopt;
    }
    return cfg;
}

// yay_net owns the TCP congestion control while it is enabled.
[[nodiscard]]
bool net_engine_enabled()
{
    const auto cfg = load_json(NET_JSON);
    return cfg && cfg->is_object() && json_bool(*cfg, "enabled", false);
}

// Last line of defence: one stage failing (an unexpected exception from any
// config shape we did not anticipate) must not take the other stages — or the
// whole boot pass — down with it via std::terminate.
template <typename Fn>
int guarded(const char* stage, Fn&& fn)
{
    try {
        return fn();
    } catch (const std::exception& e) {
        Logger::err(std::string("yay: ") + stage + " aborted by exception: " + e.what());
    } catch (...) {
        Logger::err(std::string("yay: ") + stage + " aborted by unknown exception");
    }
    std::fprintf(stderr, "yay_apply: %s failed unexpectedly (see run.log)\n", stage);
    return kExitPartial;
}

// ─── io ──────────────────────────────────────────────────────────────────────
// I/O scheduler state resets on every reboot, so this always runs at boot.
int run_io(bool set_tcp)
{
    auto cfg = load_and_validate(IO_JSON, ConfigKind::IoConfig);
    if (cfg) {
        static_cast<void>(apply_io_scheduler(*cfg));
    } else {
        Json defaults = {{"scheduler_preference", {"kyber", "mq-deadline", "deadline"}}};
        static_cast<void>(apply_io_scheduler(defaults));
    }

    // TCP congestion control: cubic is well-tested on mobile. Only touched at
    // boot/full (not on every io_config.json edit) and never while yay_net
    // manages it, so the two can't fight over the knob.
    if (set_tcp && !net_engine_enabled()) {
        constexpr const char* kCur   = "/proc/sys/net/ipv4/tcp_congestion_control";
        constexpr const char* kAvail = "/proc/sys/net/ipv4/tcp_available_congestion_control";
        if (sysfs_read(kCur) != "cubic" &&
            sysfs_read(kAvail).find("cubic") != std::string::npos) {
            static_cast<void>(sysfs_write(kCur, "cubic"));
        }
    }
    return kExitOk;
}

// ─── rules ───────────────────────────────────────────────────────────────────
int run_rules(bool force, bool dry_run, const char* config_path)
{
    const char* src = config_path != nullptr ? config_path : RULES_JSON;
    Logger::info(std::string("yay: --rules") + (force ? " --force" : "") +
                 (dry_run ? " --dry-run" : "") +
                 (config_path != nullptr ? std::string(" --config ") + config_path : std::string()));

    auto cfg = load_and_validate(src, ConfigKind::Rules);
    if (!cfg) {
        std::fprintf(stderr, "yay: cannot load or validate %s (see run.log)\n", src);
        return kExitConfig;
    }
    (*cfg)["_source_path"] = src;

    const RulesResult res = apply_rules(*cfg, RULES_HASH, RULES_JOURNAL, force, dry_run);
    if (!dry_run) {
        if (res.skipped) {
            std::puts("rules: unchanged");
        } else {
            std::printf("rules: applied=%d reverted=%d kept=%d failed=%d\n",
                        res.components_ok + res.appops_ok, res.reverted, res.unchanged, res.failed);
        }
    }
    return res.failed > 0 ? kExitPartial : kExitOk;
}

int run_revert(bool dry_run)
{
    Logger::info(std::string("yay: --revert") + (dry_run ? " --dry-run" : ""));
    const RulesResult res = revert_rules(RULES_JOURNAL, RULES_HASH, dry_run);
    if (!dry_run) {
        std::printf("rules: reverted=%d failed=%d\n", res.reverted, res.failed);
    }
    return res.failed > 0 ? kExitPartial : kExitOk;
}

// ─── game ────────────────────────────────────────────────────────────────────
int run_game(bool downscale, bool cleanup)
{
    Logger::info(std::string("yay: --game") + (downscale && cleanup ? "" : (cleanup ? " (cleanup)" : " (downscale)")));
    auto cfg = load_and_validate(GAME_JSON, ConfigKind::GameConfig);
    if (!cfg) {
        std::fprintf(stderr, "yay: cannot load or validate %s (see run.log)\n", GAME_JSON);
        return kExitConfig;
    }
    const GameResult res = apply_game_mode(*cfg, downscale, cleanup);
    std::printf("game: downscale=%d logs_cleaned=%d failed=%d\n",
                res.downscale_set, res.logs_cleaned, res.failed);
    return res.failed > 0 ? kExitPartial : kExitOk;
}

// ─── fstrim ──────────────────────────────────────────────────────────────────
// Android already runs fstrim from idle maintenance; a boot-time trim is only
// a safety net, so it is throttled (once per 3 days), delayed well past the
// post-boot I/O storm, and fully detached from the caller's stdio.
int fstrim_job()
{
    ::poll(nullptr, 0, kFstrimDelayMs);
    const auto r = exec_cmd({"cmd", "sm", "fstrim"}, 300);
    static_cast<void>(sysutil::write_file(FSTRIM_STAMP, "1\n"));
    Logger::info(std::string("yay: fstrim exit=") + std::to_string(r.exit_code));
    return 0;
}

void maybe_fstrim()
{
    struct stat st {};
    const long long now = static_cast<long long>(std::time(nullptr));
    if (::stat(FSTRIM_STAMP, &st) == 0) {
        const long long mtime = static_cast<long long>(st.st_mtime);
        if (mtime <= now && now - mtime < kFstrimMinIntervalSec) {
            Logger::debug("yay: fstrim skipped (recent)");
            return;
        }
    }
    if (!daemon_util::detach_and_run(fstrim_job)) {
        Logger::warn("yay: could not schedule fstrim");
    }
}

} // namespace

// ─── entry point ─────────────────────────────────────────────────────────────
int main(int argc, char* argv[])
{
    // Everything yay creates (logs, caches, status files) is root-only by default.
    ::umask(077);

    Mode mode = Mode::None;
    bool force = false;
    bool dry_run = false;
    const char* config_path = nullptr;

    const auto set_mode = [&](Mode m) {
        if (mode != Mode::None) {
            std::fputs("yay_apply: only one mode may be given\n", stderr);
            return false;
        }
        mode = m;
        return true;
    };

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        bool ok = true;
        if      (std::strcmp(a, "--boot")      == 0) ok = set_mode(Mode::Boot);
        else if (std::strcmp(a, "--rules")     == 0) ok = set_mode(Mode::Rules);
        else if (std::strcmp(a, "--game")      == 0) ok = set_mode(Mode::Game);
        else if (std::strcmp(a, "--cleanup")   == 0) ok = set_mode(Mode::Cleanup);
        else if (std::strcmp(a, "--io")        == 0) ok = set_mode(Mode::Io);
        else if (std::strcmp(a, "--full")      == 0) ok = set_mode(Mode::Full);
        else if (std::strcmp(a, "--revert")    == 0) ok = set_mode(Mode::Revert);
        else if (std::strcmp(a, "--rotate-log")== 0) ok = set_mode(Mode::RotateLog);
        else if (std::strcmp(a, "--post")      == 0) ok = set_mode(Mode::Post); // legacy
        else if (std::strcmp(a, "--force")     == 0) force = true;
        else if (std::strcmp(a, "--dry-run")   == 0) dry_run = true;
        else if (std::strcmp(a, "--config")    == 0 && i + 1 < argc) config_path = argv[++i];
        else {
            std::fprintf(stderr, "yay_apply: unknown argument: %s\n", a);
            ok = false;
        }
        if (!ok) {
            usage();
            return kExitUsage;
        }
    }

    // Strict flag/mode pairing: a typo must never fall through to a real apply.
    if (mode == Mode::None ||
        (dry_run && mode != Mode::Rules && mode != Mode::Revert) ||
        (force && mode != Mode::Rules) ||
        (config_path != nullptr && mode != Mode::Rules)) {
        usage();
        return kExitUsage;
    }

    if (mode == Mode::Post) {
        std::puts("yay_apply: --post is obsolete (properties are loaded from system.prop)");
        return kExitOk;
    }
    if (mode == Mode::RotateLog) {
        Logger::rotate(LOG_FILE);
        return kExitOk;
    }
    // --full starts a new session (module install/update): fresh log file.
    if (mode == Mode::Full) {
        Logger::rotate(LOG_FILE);
    }

    Logger::init("yay", LOG_FILE);

    ApplyLock lock;
    if (!dry_run && !lock.acquire(kLockWaitSec)) {
        Logger::err("yay: another apply is still running — giving up");
        std::fputs("yay_apply: busy (another apply is running)\n", stderr);
        return kExitBusy;
    }

    int rc = kExitOk;
    switch (mode) {
        case Mode::Boot:
            Logger::info("yay: --boot");
            rc = std::max({guarded("io", [] { return run_io(true); }),
                           guarded("rules", [] { return run_rules(false, false, nullptr); }),
                           guarded("game", [] { return run_game(true, false); })});
            Logger::info("yay: --boot done");
            break;
        case Mode::Full:
            Logger::info("yay: --full");
            rc = std::max({guarded("io", [] { return run_io(true); }),
                           guarded("rules", [] { return run_rules(true, false, nullptr); }),
                           guarded("game", [] { return run_game(true, true); })});
            Logger::info("yay: --full done");
            break;
        case Mode::Rules:   rc = guarded("rules",   [&] { return run_rules(force, dry_run, config_path); }); break;
        case Mode::Game:    rc = guarded("game",    [] { return run_game(true, true); });                    break;
        case Mode::Cleanup: rc = guarded("cleanup", [] { return run_game(false, true); });                   break;
        case Mode::Io:      rc = guarded("io",      [] { return run_io(false); });                           break;
        case Mode::Revert:  rc = guarded("revert",  [&] { return run_revert(dry_run); });                    break;
        default: break;
    }

    // The detached fstrim child must not inherit (and hold) the apply lock.
    lock.release();
    if (mode == Mode::Boot) {
        maybe_fstrim();
    }
    return rc;
}
