// yay_dns — Auto Private DNS.
//
// Switches Android's Private DNS (DNS-over-TLS) endpoint by the type of the
// active connection:
//
//   Wi-Fi        -> wifi_host   (personal NextDNS endpoint)
//   Mobile data  -> mobile_host (default: Cloudflare — passes carrier SNI/DPI
//                                filters that selectively block NextDNS)
//
// Design constraints (see README "Auto Private DNS"):
//
//  * Zero polling. The daemon blocks in poll() with an infinite timeout on a
//    NETLINK_ROUTE socket subscribed to link + address changes. When the
//    network is stable it is asleep — no timers, no wakeups. The only timed
//    poll() is the short debounce window after a burst of events, and the
//    one-shot "wait for Settings Provider" loop right after boot.
//  * No VPN/TUN, no packet interception. The only thing it ever does is
//    write Settings.Global private_dns_mode / private_dns_specifier via
//    `cmd settings`; the kernel/netd keep handling all traffic natively.
//  * Manual changes win. See decide() in dns_policy.cpp for the exact rule.
//  * Single instance via a POSIX record lock (released by the kernel on any
//    kind of process death, so there is never a stale lockfile to clean up).

#include "daemon_util.h"
#include "dns_policy.h"
#include "exec_util.h"
#include "json_config.h"
#include "logger.h"
#include "netlink_util.h"

#include <sys/stat.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <climits>
#include <span>
#include <string>

#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace {

constexpr const char* kConfigPath = "/data/adb/yay/config/dns_config.json";
constexpr const char* kLogFile    = "/data/adb/yay/run.log";
constexpr const char* kLockPath   = "/data/adb/yay/cache/yay_dns.lock";

constexpr const char* kKeyMode = "private_dns_mode";
constexpr const char* kKeyHost = "private_dns_specifier";

// `cmd settings` is not up the instant boot_completed fires on every ROM.
constexpr int kSettingsReadyTries   = 60;
constexpr int kSettingsReadyStepMs  = 2000;

// A write that did not stick is retried a few times with a short backoff
// before giving up until the next network event.
constexpr int kApplyAttempts = 3;

// Continuous flapping must still converge: never delay evaluation past
// this many debounce windows after the first event of a burst.
constexpr int kMaxDebounceStretch = 5;

// ─── shared plumbing (daemon_util / netlink_util) ───────────────────────────

using daemon_util::Fd;
using daemon_util::Signals;

[[nodiscard]] Fd acquire_lock() { return daemon_util::acquire_lock(kLockPath); }
[[nodiscard]] pid_t lock_holder() noexcept { return daemon_util::lock_holder(kLockPath); }

// ─── config ──────────────────────────────────────────────────────────────────

enum class CfgState { Ok, Disabled, Invalid };

[[nodiscard]]
CfgState load_config(AutoDnsConfig& out, std::string* err)
{
    const auto j = load_json(kConfigPath);
    if (!j) {
        if (err) *err = std::string("cannot load ") + kConfigPath;
        return CfgState::Invalid;
    }

    std::string why;
    if (!validate_config_shape(*j, ConfigKind::DnsConfig, &why)) {
        if (err) *err = "shape validation failed: " + why;
        return CfgState::Invalid;
    }

    auto parsed = parse_dns_config(*j, &why);
    if (!parsed) {
        if (err) *err = why;
        return CfgState::Invalid;
    }

    out = std::move(*parsed);
    return out.enabled ? CfgState::Ok : CfgState::Disabled;
}

// ─── Settings.Global access (via `cmd settings`, no shell involved) ─────────

[[nodiscard]]
std::string trim_ws(std::string s)
{
    const auto not_space = [](unsigned char c) { return std::isspace(c) == 0; };
    s.erase(s.begin(), std::find_if(s.begin(), s.end(),
        [&](char c) { return not_space(static_cast<unsigned char>(c)); }));
    s.erase(std::find_if(s.rbegin(), s.rend(),
        [&](char c) { return not_space(static_cast<unsigned char>(c)); }).base(), s.end());
    return s;
}

// Turn one `cmd settings get` result into a value.
// nullopt = could not read (service not up yet, error). "" = key unset.
[[nodiscard]]
std::optional<std::string> parse_setting(const ExecResult& r)
{
    if (!r.ok()) {
        return std::nullopt;
    }
    std::string s = trim_ws(r.stdout_str);
    if (s == "null") {
        s.clear();
    }
    // exec_cmd merges stderr into stdout. A genuine value is one token; if
    // there is whitespace inside, something else got printed — don't trust it.
    if (std::any_of(s.begin(), s.end(),
            [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; })) {
        return std::nullopt;
    }
    return s;
}

[[nodiscard]]
std::optional<std::string> settings_get(const char* key)
{
    return parse_setting(exec_cmd({"cmd", "settings", "get", "global", key}, 5));
}

// Read several keys CONCURRENTLY. Each `cmd settings get` is a process spawn
// plus a binder round-trip into system_server and is latency-bound, not
// CPU-bound, so N reads in parallel cost about one. This sits on the
// handover critical path (debounce -> read -> write -> verify), where the
// DNS is broken until the write lands, so every serial spawn counts.
[[nodiscard]]
std::vector<std::optional<std::string>> settings_get_many(std::span<const char* const> keys)
{
    std::vector<std::vector<std::string>> cmds;
    cmds.reserve(keys.size());
    for (const char* key : keys) {
        cmds.push_back({"cmd", "settings", "get", "global", key});
    }

    const auto results = exec_batch(
        cmds, keys.size(), std::chrono::seconds(5), std::chrono::seconds(10));

    std::vector<std::optional<std::string>> out;
    out.reserve(results.size());
    for (const auto& r : results) {
        out.push_back(parse_setting(r));
    }
    return out;
}

[[nodiscard]]
bool settings_put(const char* key, const std::string& value)
{
    return exec_cmd({"cmd", "settings", "put", "global", key, value}, 5).ok();
}

[[nodiscard]]
std::optional<DnsSetting> read_current()
{
    static constexpr std::array<const char*, 2> kKeys{kKeyMode, kKeyHost};
    auto v = settings_get_many(kKeys);
    if (v.size() != kKeys.size() || !v[0] || !v[1]) {
        return std::nullopt;
    }
    return DnsSetting{std::move(*v[0]), std::move(*v[1])};
}

// Specifier first, mode second: when the mode flips to "hostname" the
// specifier is already the right one, so the system never briefly tries to
// validate a stale host. If mode is already "hostname" only the specifier
// write happens — that alone makes ConnectivityService re-resolve.
struct Wrote {
    bool host = false;
    bool mode = false;
};

[[nodiscard]]
bool write_target(const DnsSetting& cur, const DnsSetting& target, Wrote& wrote)
{
    wrote = {};
    if (cur.host != target.host) {
        if (!settings_put(kKeyHost, target.host)) {
            return false;
        }
        wrote.host = true;
    }
    if (cur.mode != target.mode) {
        if (!settings_put(kKeyMode, target.mode)) {
            return false;
        }
        wrote.mode = true;
    }
    return true;
}

// Read back ONLY what was written, in parallel. On the usual handover the
// mode is already "hostname", so this is one spawn instead of two serial
// ones for a full re-read.
[[nodiscard]]
bool verify_written(const DnsSetting& target, const Wrote& wrote)
{
    std::array<const char*, 2> keys{};
    size_t n = 0;
    if (wrote.host) keys[n++] = kKeyHost;
    if (wrote.mode) keys[n++] = kKeyMode;
    if (n == 0) {
        return true;
    }

    const auto v = settings_get_many(std::span<const char* const>(keys.data(), n));
    if (v.size() != n) {
        return false;
    }

    for (size_t i = 0; i < n; ++i) {
        if (!v[i]) {
            return false;
        }
        const bool is_host = (keys[i] == kKeyHost);
        const DnsSetting probe{is_host ? target.mode : *v[i], is_host ? *v[i] : target.host};
        if (!same_setting(probe, target)) {
            return false;
        }
    }
    return true;
}

// Write + verify. Only a verified write counts as applied.
[[nodiscard]]
bool apply_verified(const Signals& sig, DnsSetting cur, const DnsSetting& target)
{
    for (int attempt = 1; attempt <= kApplyAttempts && !Signals::stop_requested(); ++attempt) {
        Wrote wrote;
        if (write_target(cur, target, wrote) && verify_written(target, wrote)) {
            return true;
        }

        // Something did not stick: re-read the real state to base the next
        // attempt on, instead of assuming.
        if (const auto now = read_current()) {
            if (same_setting(*now, target)) {
                return true;
            }
            cur = *now;
        }
        Logger::warn("yay_dns: write attempt " + std::to_string(attempt) + "/" +
                     std::to_string(kApplyAttempts) + " did not stick");
        if (attempt < kApplyAttempts && daemon_util::wait_ms(sig, 500 * attempt)) {
            break;
        }
    }
    return false;
}

// ─── network detection ───────────────────────────────────────────────────────

// Which kind of network currently has a usable address? When both are up,
// cfg.prefer_cellular decides (default: the SIM wins, so the carrier-safe
// profile is in effect whenever mobile data is actually available).
// Which of the two networks have a usable address right now. Pure
// getifaddrs() — no process spawned — so it is cheap enough to call on
// every netlink event.
void scan_interfaces(const AutoDnsConfig& cfg, bool& wifi, bool& cell)
{
    wifi = false;
    cell = false;

    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) {
        return;
    }

    for (const ifaddrs* p = list; p != nullptr; p = p->ifa_next) {
        if (p->ifa_addr == nullptr || p->ifa_name == nullptr) {
            continue;
        }
        if ((p->ifa_flags & IFF_UP) == 0U) {
            continue;
        }

        const IfaceClass cls = classify_iface(p->ifa_name, cfg);
        if (cls == IfaceClass::Other) {
            continue;
        }
        // Carrier state is reliable on the station iface; mobile ifaces
        // (rmnet/ccmni/seth) are not consistent about IFF_RUNNING across
        // vendors, so for those the usable address is the signal.
        if (cls == IfaceClass::Wifi && (p->ifa_flags & IFF_RUNNING) == 0U) {
            continue;
        }

        bool usable = false;
        if (p->ifa_addr->sa_family == AF_INET) {
            const auto* sin = reinterpret_cast<const sockaddr_in*>(p->ifa_addr);
            usable = usable_ipv4(sin->sin_addr.s_addr);
        } else if (p->ifa_addr->sa_family == AF_INET6) {
            const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(p->ifa_addr);
            usable = usable_ipv6(sin6->sin6_addr);
        }

        if (usable) {
            (cls == IfaceClass::Wifi ? wifi : cell) = true;
        }
    }

    ::freeifaddrs(list);
}

[[nodiscard]]
NetKind detect_network(const AutoDnsConfig& cfg)
{
    bool wifi = false;
    bool cell = false;
    scan_interfaces(cfg, wifi, cell);

    // Only when BOTH are up does the mobile-data toggle matter. A phone with
    // mobile data switched off still keeps an IMS/VoLTE cellular interface
    // with an address; without this check "cellular wins" would then pin the
    // DNS to the mobile profile forever, even while on Wi-Fi.
    bool data_off = false;
    if (wifi && cell && cfg.prefer_cellular) {
        const auto md = settings_get("mobile_data");
        data_off = md.has_value() && *md == "0";
    }

    return pick_network(wifi, cell, cfg.prefer_cellular, data_off);
}

[[nodiscard]]
const char* net_name(NetKind k) noexcept
{
    switch (k) {
        case NetKind::Wifi:     return "wifi";
        case NetKind::Cellular: return "cellular";
        case NetKind::None:     return "none";
    }
    return "none";
}

[[nodiscard]]
std::string fmt(const DnsSetting& s)
{
    return (s.mode.empty() ? std::string("unset") : s.mode) +
           (s.host.empty() ? std::string() : (" " + s.host));
}

// ─── one evaluation ──────────────────────────────────────────────────────────

// What the last evaluation concluded, so an event that did not change the
// kind of network (v6 address/lifetime churn, a second address on the same
// iface, ...) costs nothing — no `cmd settings` processes at all. Re-reading
// Settings in that case could only ever (a) find nothing to do or (b) notice
// a manual change, which decide() would respect anyway.
struct EvalMemo {
    NetKind net = NetKind::None;
    bool settled = false; // last pass ended InSync / Applied / HoldManual
};

// Look at the network, compare with Settings, act per decide().
// Returns a one-line summary (also logged when something changed).
std::string evaluate(const Signals& sig, Tracker& tr, EvalMemo& memo, const AutoDnsConfig& cfg)
{
    const NetKind net = detect_network(cfg);
    if (net == NetKind::None) {
        memo.settled = false; // coming back from no-network must re-check
        return "no usable network — Private DNS left untouched";
    }
    if (memo.settled && net == memo.net) {
        return std::string("net=") + net_name(net) + " unchanged — nothing to do";
    }
    memo.net = net;
    memo.settled = false;

    const auto cur = read_current();
    if (!cur) {
        Logger::warn("yay_dns: Settings not readable, will retry on next network event");
        return "settings not readable";
    }

    const Decision d = decide(tr, net, *cur, cfg);
    const std::string prefix = std::string("net=") + net_name(net) + " ";

    switch (d.verdict) {
        case Verdict::NoNetwork:
            return "no usable network";

        case Verdict::InSync:
            memo.settled = true;
            if (d.resumed) {
                const std::string msg = prefix + "settings back on module profile, "
                                        "automation resumed (" + fmt(d.target) + ")";
                Logger::info("yay_dns: " + msg);
                return msg;
            }
            return prefix + "already " + fmt(d.target);

        case Verdict::HoldManual: {
            memo.settled = true;
            const std::string msg = prefix + "manual Private DNS (" + fmt(*cur) +
                                    ") — automation paused";
            if (d.entered_hold) {
                Logger::info("yay_dns: " + msg + " until it returns to a module profile or reboot");
            }
            return msg;
        }

        case Verdict::Apply: {
            if (apply_verified(sig, *cur, d.target)) {
                note_applied(tr, d.target);
                memo.settled = true;
                const std::string msg = prefix + fmt(*cur) + " -> " + fmt(d.target) +
                                        (d.resumed ? " (resumed)" : "");
                Logger::info("yay_dns: " + msg);
                return msg;
            }
            const std::string msg = prefix + "failed to apply " + fmt(d.target);
            Logger::err("yay_dns: " + msg);
            return msg;
        }
    }
    return "unknown";
}

// ─── daemon ──────────────────────────────────────────────────────────────────

[[nodiscard]]
int run_daemon()
{
    Logger::init("yay_dns", kLogFile);

    Fd lock = acquire_lock();
    if (!lock.valid()) {
        Logger::info("yay_dns: another instance is already running, exiting");
        return 0;
    }

    AutoDnsConfig cfg;
    {
        std::string err;
        switch (load_config(cfg, &err)) {
            case CfgState::Ok:
                break;
            case CfgState::Disabled:
                Logger::info("yay_dns: disabled in dns_config.json, exiting");
                return 0;
            case CfgState::Invalid:
                Logger::err("yay_dns: " + err + " — exiting");
                return 1;
        }
    }

    // Signals: self-pipe, handlers installed before anything blocks.
    Signals sig;
    if (!sig.install()) {
        Logger::err("yay_dns: cannot install signal handlers");
        return 1;
    }

    // Subscribe BEFORE the first evaluation so a change that lands while
    // we are still waiting on Settings is not lost.
    Fd nl(netlink_util::open_route_socket());
    if (!nl.valid()) {
        Logger::err("yay_dns: cannot open NETLINK_ROUTE socket");
        return 1;
    }

    Logger::info("yay_dns: started (wifi=" + cfg.wifi_host + ", mobile=" + cfg.mobile_host +
                 ", debounce=" + std::to_string(cfg.debounce_ms) + "ms)");

    // Boot: `cmd settings` may not answer yet even after boot_completed.
    // Bounded one-shot wait — this is the only startup polling there is.
    bool ready = false;
    for (int i = 0; i < kSettingsReadyTries && !Signals::stop_requested(); ++i) {
        if (settings_get(kKeyMode)) {
            ready = true;
            break;
        }
        if (daemon_util::wait_ms(sig, kSettingsReadyStepMs)) {
            break;
        }
    }
    if (!ready && !Signals::stop_requested()) {
        Logger::warn("yay_dns: Settings Provider not ready after waiting, "
                     "continuing — will retry on the next network event");
    }

    using clock = std::chrono::steady_clock;
    // Window for the burst in progress. Cellular-only -> the urgent
    // direction (see AutoDnsConfig::cellular_debounce_ms); anything else ->
    // the full flap-resistant window. Re-derived on every relevant event, so
    // a burst that ends up on Wi-Fi stretches back to the long window.
    const auto window = [&cfg] {
        bool wifi = false;
        bool cell = false;
        scan_interfaces(cfg, wifi, cell);
        const int ms = (cell && !wifi) ? std::min(cfg.cellular_debounce_ms, cfg.debounce_ms)
                                       : cfg.debounce_ms;
        return std::chrono::milliseconds(ms);
    };

    Tracker tr;
    EvalMemo memo;
    bool pending = true;               // initial evaluation, immediately
    bool quit = false;
    auto first = clock::now();         // first event of the current burst
    auto deadline = first;

    while (!Signals::stop_requested() && !quit) {
        if (Signals::take_reload()) {
            AutoDnsConfig fresh;
            std::string err;
            switch (load_config(fresh, &err)) {
                case CfgState::Ok:
                    cfg = std::move(fresh);
                    memo.settled = false; // new hosts/prefer: must re-check
                    Logger::info("yay_dns: config reloaded (wifi=" + cfg.wifi_host +
                                 ", mobile=" + cfg.mobile_host + ")");
                    pending = true;
                    first = clock::now();
                    deadline = first;
                    break;
                case CfgState::Disabled:
                    Logger::info("yay_dns: disabled in dns_config.json, exiting");
                    quit = true;
                    break;
                case CfgState::Invalid:
                    Logger::err("yay_dns: reload rejected: " + err + " — keeping previous config");
                    break;
            }
            if (quit) {
                break;
            }
        }

        // Idle: timeout -1 == sleep until the kernel has something to say.
        int timeout_ms = -1;
        if (pending) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - clock::now()).count();
            timeout_ms = left > 0 ? static_cast<int>(std::min<long long>(left, INT_MAX)) : 0;
        }

        pollfd fds[2] = {
            {nl.get(), POLLIN, 0},
            {sig.fd(), POLLIN, 0},
        };
        const int rc = ::poll(fds, 2, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            Logger::err("yay_dns: poll failed");
            break;
        }

        if ((fds[1].revents & POLLIN) != 0) {
            sig.drain();
        }

        if ((fds[0].revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
            const bool changed = netlink_util::drain_route_events(
                nl.get(), [&cfg](std::string_view name) {
                    return classify_iface(name, cfg) != IfaceClass::Other;
                });
            if (changed) {
                const auto now = clock::now();
                if (!pending) {
                    pending = true;
                    first = now;
                }
                // Trailing-edge debounce, capped so endless flapping still
                // converges on a decision instead of deferring forever.
                const auto w = window();
                deadline = std::min(now + w, first + w * kMaxDebounceStretch);
            }
        }

        if (pending && clock::now() >= deadline) {
            pending = false;
            static_cast<void>(evaluate(sig, tr, memo, cfg));
        }
    }

    Logger::info("yay_dns: stopping");
    return 0;
}

// ─── CLI commands ────────────────────────────────────────────────────────────

// Detach a daemon, or — if one is already running — make it reload its
// config. Idempotent, so the WebUI can call it on every "Save".
int cmd_start()
{
    const pid_t running = lock_holder();
    if (running > 0) {
        ::kill(running, SIGHUP);
        std::puts("yay_dns: already running, config reloaded");
        return 0;
    }

    AutoDnsConfig cfg;
    std::string err;
    switch (load_config(cfg, &err)) {
        case CfgState::Ok:
            break;
        case CfgState::Disabled:
            std::fputs("yay_dns: disabled in dns_config.json\n", stderr);
            return 3;
        case CfgState::Invalid:
            std::fprintf(stderr, "yay_dns: %s\n", err.c_str());
            return 2;
    }

    if (!daemon_util::detach_and_run(run_daemon)) {
        std::fputs("yay_dns: fork failed\n", stderr);
        return 1;
    }
    std::puts("yay_dns: started");
    return 0;
}

int cmd_stop()
{
    const pid_t pid = lock_holder();
    if (pid <= 0) {
        std::puts("yay_dns: not running");
        return 0;
    }
    ::kill(pid, SIGTERM);
    for (int i = 0; i < 60 && lock_holder() > 0; ++i) {
        ::poll(nullptr, 0, 100);
    }
    if (lock_holder() > 0) {
        // Mid-evaluation (a `cmd settings` call): don't leave it running.
        ::kill(pid, SIGKILL);
        ::poll(nullptr, 0, 200);
    }
    std::puts(lock_holder() > 0 ? "yay_dns: could not be stopped" : "yay_dns: stopped");
    return lock_holder() > 0 ? 1 : 0;
}

// Evaluate and apply once, without a daemon (debugging / "apply now").
// Uses a fresh Tracker, so it adopts the current setting like a fresh boot.
int cmd_once()
{
    Logger::init("yay_dns", kLogFile);

    AutoDnsConfig cfg;
    std::string err;
    switch (load_config(cfg, &err)) {
        case CfgState::Ok:
            break;
        case CfgState::Disabled:
            std::fputs("yay_dns: disabled in dns_config.json\n", stderr);
            return 3;
        case CfgState::Invalid:
            std::fprintf(stderr, "yay_dns: %s\n", err.c_str());
            return 2;
    }

    Tracker tr;
    EvalMemo memo;
    const Signals sig; // never install()ed: no signal fd, wait_ms() just sleeps
    std::puts(evaluate(sig, tr, memo, cfg).c_str());
    return 0;
}

int cmd_status()
{
    AutoDnsConfig cfg;
    std::string err;
    const CfgState st = load_config(cfg, &err);

    Json j;
    j["running"] = lock_holder() > 0;
    j["enabled"] = (st == CfgState::Ok);
    if (st == CfgState::Invalid) {
        j["config_error"] = err;
    } else {
        j["wifi_host"] = cfg.wifi_host;
        j["mobile_host"] = cfg.mobile_host;
        j["network"] = net_name(detect_network(cfg));
    }

    if (const auto cur = read_current()) {
        j["current"] = {{"mode", cur->mode}, {"host", cur->host}};
    } else {
        j["current"] = nullptr;
    }

    std::puts(j.dump().c_str());
    return 0;
}

} // namespace

int main(int argc, char* argv[])
{
    // Everything yay creates (logs, caches, status files) is root-only by default.
    ::umask(077);

    const char* arg = (argc > 1) ? argv[1] : "--run";

    if (std::strcmp(arg, "--run") == 0 || std::strcmp(arg, "--daemon") == 0) {
        return run_daemon();
    }
    if (std::strcmp(arg, "--start") == 0)  return cmd_start();
    if (std::strcmp(arg, "--stop") == 0)   return cmd_stop();
    if (std::strcmp(arg, "--once") == 0)   return cmd_once();
    if (std::strcmp(arg, "--status") == 0) return cmd_status();

    std::fputs(
        "usage: yay_dns [--run | --start | --stop | --once | --status]\n"
        "  --run     run in the foreground (default)\n"
        "  --start   start detached, or reload the running one\n"
        "  --stop    stop the running daemon\n"
        "  --once    evaluate + apply once, no daemon\n"
        "  --status  print state as JSON\n",
        stderr);
    return 64;
}
