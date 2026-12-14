#include "game_mode.h"
#include "exec_util.h"
#include "logger.h"
#include "sys_util.h"
#include <dirent.h>
#include <sys/stat.h>
#include <cmath>
#include <string_view>
#include <cstring>
#include <string>
#include <cstdio>
#include <vector>

namespace {

// Roots under which log_dirs purges are allowed. Both are standard
// per-app storage locations on Android — owned by the app itself, safe to
// have their contents cleared (the app recreates them on next launch).
// Anything outside these roots is rejected outright, regardless of what
// game_config.json says: this guard exists specifically because log_dirs
// is user/webUI-editable config, not hardcoded — a typo or a bad paste
// here should never be able to reach outside app-private storage.
constexpr std::string_view kAllowedRoots[] = {
    "/data/media/0/Android/data/",
    "/data/media/0/Android/obb/",
};

// Recursively delete regular files inside a directory tree, keep dirs intact.
// Safer than bind-mount: no mount table footprint, game recreates dirs on launch.
// Caller (apply_game_mode) validates `path` via is_safe_purge_target() first —
// this function trusts its caller and must never be reachable with an
// unvalidated path. d_type avoids one lstat() per entry; symlinks and special
// files are never followed or removed.
int purge_dir(const std::string& path, int depth = 0) {
    if (depth > 8) return 0; // guard against pathological nesting
    sysutil::DirHandle d(opendir(path.c_str()));
    if (!d.valid()) return 0;

    int removed = 0;
    struct dirent* e;
    while ((e = readdir(d.get())) != nullptr) {
        if (e->d_name[0] == '.') continue;
        const std::string full = path + "/" + e->d_name;

        unsigned char type = e->d_type;
        if (type == DT_UNKNOWN) {
            struct stat st;
            if (lstat(full.c_str(), &st) < 0) continue; // lstat: never follow symlinks
            type = S_ISREG(st.st_mode) ? DT_REG : (S_ISDIR(st.st_mode) ? DT_DIR : DT_UNKNOWN);
        }

        if (type == DT_REG) {
            if (unlink(full.c_str()) == 0) removed++;
        } else if (type == DT_DIR) {
            removed += purge_dir(full, depth + 1);
        }
    }
    return removed;
}

[[nodiscard]]
bool valid_package_name(const std::string& pkg) {
    if (pkg.empty() || pkg.front() == '.' || pkg.back() == '.') return false;
    for (char c : pkg) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_';
        if (!ok) return false;
    }
    return pkg.find("..") == std::string::npos;
}

} // namespace

bool is_safe_purge_target(const std::string& path, const std::string& pkg) {
    if (path.empty() || path[0] != '/') return false;
    if (path.find("..") != std::string::npos) return false;
    if (!valid_package_name(pkg)) return false;

    std::string_view matched_root;
    for (const auto root : kAllowedRoots) {
        if (path.rfind(root, 0) == 0) {
            matched_root = root;
            break;
        }
    }
    if (matched_root.empty()) return false;

    // The package must be the FIRST segment under the root — not merely
    // "somewhere in the path" — otherwise ".../Android/data/<other.app>/<pkg>/x"
    // would let one game's entry purge another app's data. And there must be
    // a real sub-path after it: never the app's storage root itself.
    const std::string remainder = path.substr(matched_root.size());
    const std::string prefix = pkg + "/";
    if (remainder.rfind(prefix, 0) != 0) return false;
    if (remainder.size() <= prefix.size()) return false;
    if (remainder[prefix.size()] == '/') return false; // "<pkg>//..."
    return true;
}

GameResult apply_game_mode(const Json& cfg, bool do_downscale, bool do_cleanup) {
    GameResult res;

    if (!cfg.contains("games") || !cfg["games"].is_array()) {
        Logger::info("game_mode: no games configured");
        return res;
    }

    // No hash guard here, intentionally: downscale and log cleanup are both
    // runtime state that Android itself resets every boot (downscale is not
    // persisted by GameManager across reboots; log dirs refill as the game
    // runs), so this always re-applies on every call — boot, --game, or the
    // inotify watcher firing on a game_config.json edit. This is different
    // from apply_rules() in rules_engine.cpp, which guards on a hash because
    // component disable state and appops mode overrides *do* persist
    // Android-side across reboots and re-applying them when nothing changed
    // would just be redundant binder calls.
    for (auto& game : cfg["games"]) {
        if (!json_bool(game, "enabled", true)) continue;

        std::string pkg = json_str(game, "package");
        if (pkg.empty()) continue;
        if (!valid_package_name(pkg)) {
            Logger::warn("game_mode: skipping malformed package name: " + pkg);
            res.failed++;
            continue;
        }

        // === DOWNSCALE via Android GameManager API (API 31+) ===
        // cmd game downscale <factor> <package>
        // This is GameManagerShellCommand's *legacy* downscale command —
        // superseded by `cmd game set --mode ... --downscale ...` in newer
        // AOSP, but kept here deliberately for simplicity (see project
        // notes): it needs no --mode argument and doesn't require the game
        // to have declared support for a performance/battery game mode.
        //
        // Its accepted values are NOT an arbitrary (0.0, 1.0] range — the
        // shell command only recognizes an exact fixed set:
        //   0.5 | 0.6 | 0.7 | 0.8 | 0.9 | disable
        // (see AOSP GameManagerShellCommand's onHelp / DOWNSCALE_CHANGE_IDS
        // for the legacy command's grid — the newer `set --mode` command
        // supports a finer 0.05 step from 0.3-0.9, but that's a different
        // command we're intentionally not using here). Anything else is
        // silently ignored Android-side, so we validate against this exact
        // set client-side too rather than forwarding whatever the config
        // file happens to contain.
        //
        // exit=255 typically means `cmd game` is not available on this ROM/
        // API level — not a hard failure worth retrying. We log stdout so
        // the exact Android error message appears in run.log for diagnosis.
        if (do_downscale && game.contains("downscale") && !game["downscale"].is_null()) {
            std::string fs;
            bool valid = false;

            if (game["downscale"].is_string()) {
                std::string s = game["downscale"].get<std::string>();
                if (s == "disable") {
                    fs = s;
                    valid = true;
                } else {
                    Logger::warn("game_mode: invalid downscale string for " + pkg +
                                 " (only \"disable\" is valid as a string): " + s);
                }
            } else if (game["downscale"].is_number()) {
                double factor = game["downscale"].get<double>();
                // Exact-match against the legacy command's fixed grid,
                // with a small epsilon since JSON floats round-trip through
                // IEEE754 (0.7 read back can be 0.69999999999999996).
                constexpr double kValid[] = {0.5, 0.6, 0.7, 0.8, 0.9};
                constexpr double kEps = 1e-6;
                for (double v : kValid) {
                    if (std::abs(factor - v) < kEps) {
                        char buf[16];
                        // %g strips trailing zeros: 0.7 -> "0.7", not "0.70"
                        // (Android's shell command rejects the latter).
                        snprintf(buf, sizeof(buf), "%g", v);
                        fs = buf;
                        valid = true;
                        break;
                    }
                }
                if (!valid) {
                    Logger::warn("game_mode: invalid downscale factor for " + pkg +
                                 " — must be exactly one of 0.5/0.6/0.7/0.8/0.9/disable, got " +
                                 std::to_string(factor));
                }
            } else {
                Logger::warn("game_mode: downscale must be a number or \"disable\" for " + pkg);
            }

            if (valid) {
                auto r = exec_cmd({"cmd", "game", "downscale", fs, pkg});
                if (r.ok()) {
                    Logger::info("game_mode: " + pkg + " downscale=" + fs);
                    res.downscale_set++;
                } else {
                    // Trim trailing whitespace from stdout for a clean log line.
                    std::string out = r.stdout_str;
                    while (!out.empty() &&
                           (out.back() == '\n' || out.back() == '\r' ||
                            out.back() == ' ')) {
                        out.pop_back();
                    }
                    Logger::warn("game_mode: downscale failed for " + pkg +
                                 " (exit=" + std::to_string(r.exit_code) +
                                 (out.empty() ? ")" : "): " + out));
                    res.failed++;
                }
            } else {
                res.failed++;
            }
        }

        // === LOG CLEANUP ===
        // Purges log file contents on each apply call (boot / config change).
        // Game recreates log dirs on next launch — benign.
        //
        // log_dirs is config-driven (user-edited today, webUI-edited later),
        // so every entry is validated against is_safe_purge_target() before
        // purge_dir() ever touches it — a path outside the app's own
        // Android/data|obb tree, a path not scoped to this package, a path
        // containing "..", or a path that's just the app root itself with
        // nothing under it, is rejected and logged instead of acted on.
        if (do_cleanup && json_bool(game, "cleanup_logs", false)) {
            if (!game.contains("log_dirs") || !game["log_dirs"].is_array()) continue;
            for (auto& dir_j : game["log_dirs"]) {
                if (!dir_j.is_string()) continue;
                std::string dir = dir_j.get<std::string>();

                if (!is_safe_purge_target(dir, pkg)) {
                    Logger::warn("game_mode: refusing unsafe log_dirs entry for " +
                                 pkg + ": " + dir);
                    res.failed++;
                    continue;
                }

                // lstat: a symlink planted at the log dir must not redirect the purge.
                struct stat st;
                if (lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;

                int n = purge_dir(dir);
                if (n > 0) {
                    Logger::info("game_mode: cleaned " + std::to_string(n) +
                                 " files from " + dir);
                    res.logs_cleaned += n;
                }
            }
        }
    }

    Logger::info("game_mode: downscale_set=" + std::to_string(res.downscale_set) +
                 " logs_cleaned=" + std::to_string(res.logs_cleaned) +
                 " failed="       + std::to_string(res.failed));
    return res;
}
