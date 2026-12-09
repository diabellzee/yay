#pragma once

#include "json_config.h"

#include <string>
#include <string_view>
#include <vector>

// rules.json engine: disables/enables components and sets appops overrides.
//
// State model (why there is a journal and not only a hash):
//   * Android keeps component/appops state itself, so a no-op boot must cost
//     nothing — a content hash of rules.json short-circuits that.
//   * The *journal* (cache/rules.applied.json) records what this engine has
//     actually applied. Each run diffs rules.json against it, so
//       - only new/changed entries are executed (a failed one is retried on
//         the next run without re-running the other hundred),
//       - entries removed from rules.json or switched to enabled:false are
//         REVERTED (component -> default-state, appops -> default),
//       - `yay_apply --revert` (uninstall) can undo everything.
//   * The hash is saved only after a fully successful pass.

struct RulesResult {
    int components_ok = 0; // applied this run
    int appops_ok     = 0; // applied this run
    int reverted      = 0; // reverted this run
    int unchanged     = 0; // already applied (journal), not re-run
    int failed        = 0; // apply or revert attempts that failed
    bool skipped      = false; // nothing to do (hash + journal up to date)
};

// One component/appops rule in normalized form.
struct RuleEntry {
    char kind = 'c';     // 'c' = component, 'o' = appops
    std::string pkg;
    std::string target;  // component class name, or appops op
    std::string value;   // "enable"/"disable", or appops mode
    int tries = 0;       // failed revert attempts (journal only)

    [[nodiscard]] std::string tkey() const { return std::string(1, kind) + '|' + pkg + '|' + target; }
    [[nodiscard]] std::string key() const { return tkey() + '|' + value; }
};

struct RulesPlan {
    std::vector<RuleEntry> to_apply;  // run these
    std::vector<RuleEntry> to_revert; // undo these (target no longer desired)
    std::vector<RuleEntry> keep;      // desired and already in the journal
};

// Parse + validate the enabled entries of rules.json. Counts of skipped
// malformed / duplicate entries are returned through the optional pointers.
[[nodiscard]]
std::vector<RuleEntry> desired_entries(const Json& cfg, int* invalid = nullptr, int* duplicate = nullptr);

// Pure diff of desired state against the journal (unit-tested).
[[nodiscard]]
RulesPlan plan_rules(const std::vector<RuleEntry>& desired,
                     const std::vector<RuleEntry>& journal,
                     bool force);

// `cfg` must carry "_source_path" (set by load_and_validate in main_apply).
// dry_run prints the plan to stdout (and the log) and changes nothing.
[[nodiscard]]
RulesResult apply_rules(
    const Json& cfg,
    std::string_view hash_cache_path,
    std::string_view journal_path,
    bool force = false,
    bool dry_run = false) noexcept;

// Undo everything the journal says was applied (module uninstall).
[[nodiscard]]
RulesResult revert_rules(
    std::string_view journal_path,
    std::string_view hash_cache_path,
    bool dry_run = false) noexcept;
