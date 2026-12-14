#include "rules_engine.h"
#include "exec_util.h"
#include "hash_util.h"
#include "logger.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// A journal older than this triggers one full re-apply: it self-heals state
// lost behind our back (app uninstall+reinstall, `pm clear` on some ROMs).
constexpr long long kJournalMaxAgeSec = 7LL * 24LL * 3600LL;
// A revert that keeps failing (package gone for good) is dropped after this.
constexpr int kMaxRevertTries = 3;
constexpr int kPackageManagerWaitTries = 30;

// Android package/component identifiers are Java-style dotted identifiers:
// letters, digits, '.', '_', '$'. No whitespace, no '/', no control chars.
// Config-driven strings become process arguments, so they are validated first.
[[nodiscard]]
bool looks_like_valid_identifier(std::string_view s) noexcept
{
    if (s.empty()) return false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '$';
        if (!ok) return false;
    }
    if (s.front() == '.' || s.back() == '.') return false;
    if (s.find("..") != std::string_view::npos) return false;
    return true;
}

// Same, with ':' allowed — AppOps op strings are namespaced ("android:...").
[[nodiscard]]
bool looks_like_valid_op_name(std::string_view s) noexcept
{
    if (s.empty()) return false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '$' || c == ':';
        if (!ok) return false;
    }
    if (s.front() == '.' || s.back() == '.') return false;
    if (s.front() == ':' || s.back() == ':') return false;
    if (s.find("..") != std::string_view::npos) return false;
    if (s.find("::") != std::string_view::npos) return false;
    return true;
}

// appops mode: allow/ignore/deny/default/foreground or a number. Kept open
// (new AOSP modes appear) but never able to look like an option ("--user").
[[nodiscard]]
bool looks_like_valid_mode(std::string_view s) noexcept
{
    if (s.empty() || s.size() > 32U) return false;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

void emit(const std::string& msg, bool dry_run)
{
    Logger::info(msg);
    if (dry_run) {
        std::puts(msg.c_str());
    }
}

[[nodiscard]]
std::vector<std::string> apply_command(const RuleEntry& e)
{
    if (e.kind == 'c') {
        return {"cmd", "package", e.value, e.pkg + "/" + e.target};
    }
    return {"cmd", "appops", "set", e.pkg, e.target, e.value};
}

// Component revert goes back to the manifest default (default-state), not a
// forced "enabled": a component the manifest ships disabled must stay so.
[[nodiscard]]
std::vector<std::string> revert_command(const RuleEntry& e)
{
    if (e.kind == 'c') {
        return {"cmd", "package", "default-state", e.pkg + "/" + e.target};
    }
    return {"cmd", "appops", "set", e.pkg, e.target, "default"};
}

[[nodiscard]]
std::string describe(const RuleEntry& e)
{
    return e.kind == 'c' ? e.pkg + "/" + e.target : e.pkg + " op=" + e.target;
}

[[nodiscard]]
bool command_ok(const RuleEntry& e, const ExecResult& r)
{
    // `cmd package` prints "new state: ..." and may exit 0 even when the
    // component was already in that state — both are success.
    return r.ok() || (e.kind == 'c' && r.stdout_str.find("new state") != std::string::npos);
}

[[nodiscard]]
std::optional<std::vector<RuleEntry>> load_journal(std::string_view path)
{
    // A corrupt or hand-edited journal must degrade to "no journal" (full
    // apply), never to an exception that fails every future run.
    try {
        const auto j = load_json(path);
        if (!j || !j->is_object() || !j->contains("entries") || !(*j)["entries"].is_array()) {
            return std::nullopt;
        }

        std::vector<RuleEntry> out;
        for (const auto& item : (*j)["entries"]) {
            if (!item.is_object()) continue;
            RuleEntry e;
            const std::string k = json_str(item, "k");
            if (k != "c" && k != "o") continue;
            e.kind = k[0];
            e.pkg = json_str(item, "p");
            e.target = json_str(item, "t");
            e.value = json_str(item, "a");
            e.tries = static_cast<int>(std::clamp<long long>(json_int(item, "n", 0), 0, kMaxRevertTries));
            if (e.pkg.empty() || e.target.empty() || e.value.empty()) continue;
            out.push_back(std::move(e));
        }
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

[[nodiscard]]
bool save_journal(std::string_view path, const std::vector<RuleEntry>& entries)
{
    Json arr = Json::array();
    for (const auto& e : entries) {
        Json o = Json::object();
        o["k"] = std::string(1, e.kind);
        o["p"] = e.pkg;
        o["t"] = e.target;
        o["a"] = e.value;
        if (e.tries > 0) o["n"] = e.tries;
        arr.push_back(std::move(o));
    }
    Json root = Json::object();
    root["v"] = 1;
    root["entries"] = std::move(arr);
    return save_json(path, root);
}

[[nodiscard]]
bool journal_is_stale(std::string_view path)
{
    struct stat st {};
    const std::string p(path);
    if (::stat(p.c_str(), &st) != 0) return false;
    const long long now = static_cast<long long>(std::time(nullptr));
    const long long mtime = static_cast<long long>(st.st_mtime);
    return mtime <= now && (now - mtime) > kJournalMaxAgeSec;
}

// `cmd` services come up a little after boot_completed on slow boots (OTA
// dexopt etc.). A few seconds of patience avoids baking transient failures
// into the run; the journal retries whatever still fails.
void wait_for_package_manager()
{
    for (int i = 0; i < kPackageManagerWaitTries; ++i) {
        if (exec_cmd({"cmd", "package", "path", "android"}, 5).ok()) {
            return;
        }
        ::poll(nullptr, 0, 1000);
    }
    Logger::warn("rules: package manager not answering — continuing anyway");
}

struct Job {
    RuleEntry entry;
    bool revert = false;
    bool noop = false; // nothing to execute (e.g. reverting an "enable" rule)
};

} // namespace

std::vector<RuleEntry> desired_entries(const Json& cfg, int* invalid, int* duplicate)
{
    std::vector<RuleEntry> out;
    std::unordered_set<std::string> seen;
    int bad = 0;
    int dup = 0;

    if (cfg.contains("components") && cfg["components"].is_array()) {
        for (const auto& entry : cfg["components"]) {
            if (!entry.is_object() || !json_bool(entry, "enabled", true)) continue;

            const std::string pkg = json_str(entry, "package");
            const std::string comp = json_str(entry, "component");
            const std::string act = json_str(entry, "action", "disable");
            if (pkg.empty() || comp.empty()) continue;

            if (!looks_like_valid_identifier(pkg) || !looks_like_valid_identifier(comp)) {
                Logger::warn("rules: skipping malformed component entry: " + pkg + "/" + comp);
                ++bad;
                continue;
            }

            RuleEntry e;
            e.kind = 'c';
            e.pkg = pkg;
            e.target = comp;
            e.value = (act == "enable") ? "enable" : "disable";
            // One target, one desired state: first entry wins.
            if (!seen.insert(e.tkey()).second) {
                ++dup;
                continue;
            }
            out.push_back(std::move(e));
        }
    }

    if (cfg.contains("appops") && cfg["appops"].is_array()) {
        for (const auto& entry : cfg["appops"]) {
            if (!entry.is_object() || !json_bool(entry, "enabled", true)) continue;

            const std::string pkg = json_str(entry, "package");
            const std::string mode = json_str(entry, "mode", "ignore");
            if (pkg.empty() || mode.empty()) continue;

            if (!looks_like_valid_identifier(pkg) || !looks_like_valid_mode(mode)) {
                Logger::warn("rules: skipping malformed appops entry for " + pkg);
                ++bad;
                continue;
            }

            std::string op;
            if (entry.contains("op") && entry["op"].is_number_integer()) {
                const auto v = entry["op"].get<long long>();
                if (v < 0) {
                    Logger::warn("rules: skipping negative appops op for " + pkg);
                    ++bad;
                    continue;
                }
                op = std::to_string(v);
            } else if (entry.contains("op") && entry["op"].is_string()) {
                op = entry["op"].get<std::string>();
                if (!looks_like_valid_op_name(op)) {
                    Logger::warn("rules: skipping malformed appops op for " + pkg);
                    ++bad;
                    continue;
                }
            } else {
                continue;
            }

            RuleEntry e;
            e.kind = 'o';
            e.pkg = pkg;
            e.target = op;
            e.value = mode;
            if (!seen.insert(e.tkey()).second) {
                ++dup;
                continue;
            }
            out.push_back(std::move(e));
        }
    }

    if (invalid != nullptr) *invalid = bad;
    if (duplicate != nullptr) *duplicate = dup;
    return out;
}

RulesPlan plan_rules(const std::vector<RuleEntry>& desired,
                     const std::vector<RuleEntry>& journal,
                     bool force)
{
    RulesPlan plan;

    std::unordered_set<std::string> journal_keys;
    journal_keys.reserve(journal.size());
    for (const auto& j : journal) {
        journal_keys.insert(j.key());
    }

    std::unordered_set<std::string> desired_targets;
    desired_targets.reserve(desired.size());
    for (const auto& d : desired) {
        desired_targets.insert(d.tkey());
        if (!force && journal_keys.count(d.key()) != 0U) {
            plan.keep.push_back(d);
        } else {
            plan.to_apply.push_back(d);
        }
    }

    // A journal entry whose target is still desired (maybe with another
    // value) is handled by to_apply; only vanished targets are reverted.
    for (const auto& j : journal) {
        if (desired_targets.count(j.tkey()) == 0U) {
            plan.to_revert.push_back(j);
        }
    }
    return plan;
}

namespace {

// Execute reverts+applies as one bounded-concurrency batch. Targets are
// disjoint between the two sets (plan_rules guarantees it), so ordering
// inside the batch cannot matter. Fills `ok_flags` (parallel to `jobs`).
void run_jobs(std::vector<Job>& jobs, std::vector<bool>& ok_flags)
{
    ok_flags.assign(jobs.size(), false);

    std::vector<std::vector<std::string>> commands;
    std::vector<size_t> job_of_command;
    for (size_t i = 0; i < jobs.size(); ++i) {
        if (jobs[i].noop) {
            ok_flags[i] = true;
            continue;
        }
        commands.push_back(jobs[i].revert ? revert_command(jobs[i].entry)
                                          : apply_command(jobs[i].entry));
        job_of_command.push_back(i);
    }
    if (commands.empty()) return;

    const auto results = exec_batch(commands);
    std::vector<size_t> fallback_jobs;
    for (size_t c = 0; c < results.size(); ++c) {
        const size_t i = job_of_command[c];
        if (command_ok(jobs[i].entry, results[c])) {
            ok_flags[i] = true;
        } else if (jobs[i].revert && jobs[i].entry.kind == 'c') {
            fallback_jobs.push_back(i); // ROM without default-state: try enable
        }
    }

    if (!fallback_jobs.empty()) {
        std::vector<std::vector<std::string>> retry;
        for (const size_t i : fallback_jobs) {
            retry.push_back({"cmd", "package", "enable", jobs[i].entry.pkg + "/" + jobs[i].entry.target});
        }
        const auto rr = exec_batch(retry);
        for (size_t k = 0; k < rr.size(); ++k) {
            if (command_ok(jobs[fallback_jobs[k]].entry, rr[k])) {
                ok_flags[fallback_jobs[k]] = true;
            }
        }
    }
}

} // namespace

RulesResult apply_rules(
    const Json& cfg,
    std::string_view hash_cache_path,
    std::string_view journal_path,
    bool force,
    bool dry_run) noexcept
{
    RulesResult res;

    try {
        if (!cfg.contains("_source_path") || !cfg["_source_path"].is_string()) {
            Logger::err("rules: _source_path missing — cannot hash, aborting");
            ++res.failed;
            return res;
        }

        const std::string src_path = cfg["_source_path"].get<std::string>();
        const auto current_hash = hashutil::hash_file(src_path);
        if (!current_hash) {
            Logger::err("rules: cannot hash " + src_path + " — file missing or unreadable");
            ++res.failed;
            return res;
        }

        auto journal_opt = load_journal(journal_path);
        const bool have_journal = journal_opt.has_value();
        std::vector<RuleEntry> journal = journal_opt.value_or(std::vector<RuleEntry>{});

        if (!force && have_journal && journal_is_stale(journal_path)) {
            Logger::info("rules: journal older than 7 days — full re-apply");
            force = true;
        }

        // Fast path: same rules.json as the last fully-successful pass and a
        // journal that matches it. Costs one hash + one small file read.
        if (!force && !dry_run && have_journal) {
            const auto saved = hashutil::read_hash_cache(hash_cache_path);
            if (saved && *saved == *current_hash) {
                Logger::info("rules: unchanged, skipping");
                res.skipped = true;
                return res;
            }
        }

        int invalid = 0;
        int duplicate = 0;
        const auto desired = desired_entries(cfg, &invalid, &duplicate);
        if (invalid > 0) {
            Logger::warn("rules: " + std::to_string(invalid) + " entries skipped (malformed)");
        }
        if (duplicate > 0) {
            Logger::info("rules: " + std::to_string(duplicate) + " duplicate entries skipped");
        }

        const RulesPlan plan = plan_rules(desired, journal, force);
        res.unchanged = static_cast<int>(plan.keep.size());

        if (dry_run) {
            emit("rules: [dry-run] " + std::to_string(plan.to_apply.size()) + " to apply, " +
                     std::to_string(plan.to_revert.size()) + " to revert, " +
                     std::to_string(plan.keep.size()) + " already applied",
                 true);
            for (const auto& e : plan.to_apply) {
                emit(std::string("rules: [dry-run] ") +
                         (e.kind == 'c' ? "cmd package " + e.value + " " + e.pkg + "/" + e.target
                                        : "cmd appops set " + e.pkg + " " + e.target + " " + e.value),
                     true);
                (e.kind == 'c' ? res.components_ok : res.appops_ok)++;
            }
            for (const auto& e : plan.to_revert) {
                emit("rules: [dry-run] revert " + describe(e), true);
                ++res.reverted;
            }
            return res;
        }

        if (plan.to_apply.empty() && plan.to_revert.empty()) {
            // Only the file content changed (notes, disabled-but-never-applied
            // entries, ...): record it so the next boot takes the fast path.
            if (!have_journal || journal.size() != plan.keep.size()) {
                if (!save_journal(journal_path, plan.keep)) {
                    Logger::warn("rules: failed to persist journal");
                }
            }
            if (!hashutil::write_hash_cache_atomic(hash_cache_path, *current_hash)) {
                Logger::warn("rules: failed to persist hash cache");
            }
            Logger::info("rules: nothing to change (" + std::to_string(plan.keep.size()) +
                         " already applied)");
            return res;
        }

        Logger::info("rules: applying " + std::to_string(plan.to_apply.size()) + ", reverting " +
                     std::to_string(plan.to_revert.size()));
        wait_for_package_manager();

        std::vector<Job> jobs;
        jobs.reserve(plan.to_apply.size() + plan.to_revert.size());
        for (const auto& e : plan.to_revert) {
            Job j;
            j.entry = e;
            j.revert = true;
            j.noop = (e.kind == 'c' && e.value == "enable"); // nothing to undo
            jobs.push_back(std::move(j));
        }
        for (const auto& e : plan.to_apply) {
            Job j;
            j.entry = e;
            jobs.push_back(std::move(j));
        }

        std::vector<bool> ok;
        run_jobs(jobs, ok);

        std::vector<RuleEntry> new_journal = plan.keep;
        int revert_failed = 0;
        for (size_t i = 0; i < jobs.size(); ++i) {
            const auto& job = jobs[i];
            if (job.revert) {
                if (ok[i]) {
                    ++res.reverted;
                } else {
                    ++res.failed;
                    ++revert_failed;
                    Logger::warn("rules: revert failed: " + describe(job.entry));
                    RuleEntry again = job.entry;
                    if (++again.tries < kMaxRevertTries) {
                        new_journal.push_back(std::move(again));
                    } else {
                        Logger::warn("rules: giving up reverting " + describe(job.entry));
                    }
                }
            } else if (ok[i]) {
                (job.entry.kind == 'c' ? res.components_ok : res.appops_ok)++;
                new_journal.push_back(job.entry);
            } else {
                ++res.failed;
                Logger::warn("rules: " + job.entry.value + " failed: " + describe(job.entry));
            }
        }

        if (!save_journal(journal_path, new_journal)) {
            Logger::warn("rules: failed to persist journal — next run will redo this pass");
        }

        // The hash fast path is only valid after a pass with no failures:
        // a failed entry must be retried on the next run, not remembered.
        if (res.failed == 0) {
            if (!hashutil::write_hash_cache_atomic(hash_cache_path, *current_hash)) {
                Logger::warn("rules: failed to persist hash cache — next boot will re-check");
            }
        } else {
            Logger::warn("rules: " + std::to_string(res.failed) +
                         " failure(s) — hash not saved, failed entries retried next run");
        }

        Logger::info("rules: done — components=" + std::to_string(res.components_ok) +
                     " appops=" + std::to_string(res.appops_ok) +
                     " reverted=" + std::to_string(res.reverted) +
                     " kept=" + std::to_string(res.unchanged) +
                     " failed=" + std::to_string(res.failed));
        static_cast<void>(revert_failed);
        return res;
    } catch (...) {
        Logger::err("rules: unexpected exception during apply — aborting this pass");
        ++res.failed;
        return res;
    }
}

RulesResult revert_rules(
    std::string_view journal_path,
    std::string_view hash_cache_path,
    bool dry_run) noexcept
{
    RulesResult res;

    try {
        const auto journal_opt = load_journal(journal_path);
        if (!journal_opt || journal_opt->empty()) {
            emit("rules: nothing to revert (no journal)", dry_run);
            return res;
        }

        std::vector<Job> jobs;
        for (const auto& e : *journal_opt) {
            Job j;
            j.entry = e;
            j.revert = true;
            j.noop = (e.kind == 'c' && e.value == "enable");
            jobs.push_back(std::move(j));
        }

        if (dry_run) {
            for (const auto& j : jobs) {
                emit("rules: [dry-run] revert " + describe(j.entry), true);
                ++res.reverted;
            }
            return res;
        }

        wait_for_package_manager();
        std::vector<bool> ok;
        run_jobs(jobs, ok);

        std::vector<RuleEntry> remaining;
        for (size_t i = 0; i < jobs.size(); ++i) {
            if (ok[i]) {
                ++res.reverted;
            } else {
                ++res.failed;
                RuleEntry again = jobs[i].entry;
                if (++again.tries < kMaxRevertTries) remaining.push_back(std::move(again));
            }
        }

        if (!save_journal(journal_path, remaining)) {
            Logger::warn("rules: failed to persist journal after revert");
        }
        // Forget the hash: re-enabling the module must re-apply from scratch.
        const std::string hp(hash_cache_path);
        static_cast<void>(::unlink(hp.c_str()));

        Logger::info("rules: reverted=" + std::to_string(res.reverted) +
                     " failed=" + std::to_string(res.failed));
        return res;
    } catch (...) {
        Logger::err("rules: unexpected exception during revert");
        ++res.failed;
        return res;
    }
}
