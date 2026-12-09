#include "net_rules.h"

#include "exec_util.h"
#include "logger.h"
#include "net_policy.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <set>
#include <span>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

struct Family {
    const char* ipt;
    const char* restore;
};
constexpr Family kFamilies[] = {{"iptables", "iptables-restore"}, {"ip6tables", "ip6tables-restore"}};

// Run argv with `input` on stdin; merged output is returned in `out`.
// Exit code, or -1 if it could not be run / timed out.
int run_with_stdin(const std::vector<std::string>& argv, std::string_view input,
                   std::string& out, int timeout_sec)
{
    std::vector<std::string_view> views(argv.begin(), argv.end());
    ExecResult r = exec_cmd_stdin(
        std::span<const std::string_view>(views), input, std::chrono::seconds(timeout_sec));
    out = r.stdout_str.size() > 1024U ? r.stdout_str.substr(0, 1024U) : std::move(r.stdout_str);
    return r.exit_code;
}

// `iptables-restore --noflush`: a chain declared with ':' is replaced
// atomically; every other chain/table is left alone. `-w` (wait for the
// xtables lock netd may hold) is not in every Android build, so retry
// without it.
bool restore(const Family& fam, const std::string& script, std::string& err)
{
    std::string out;
    if (run_with_stdin({fam.restore, "-w", "--noflush"}, script, out, 8) == 0) {
        return true;
    }
    if (run_with_stdin({fam.restore, "--noflush"}, script, out, 8) == 0) {
        return true;
    }
    err = std::string(fam.restore) + ": " + out.substr(0, 160);
    return false;
}

bool ipt(const Family& fam, std::initializer_list<std::string_view> args)
{
    std::vector<std::string_view> argv{fam.ipt, "-w"};
    argv.insert(argv.end(), args.begin(), args.end());
    return exec_cmd(std::span<const std::string_view>(argv), std::chrono::seconds(5)).ok();
}

// True when OUTPUT jumps to `chain` afterwards. False means the chain itself
// is gone (netd rebuilt the table), so the jump cannot be inserted either.
bool ensure_jump(const Family& fam, std::string_view table, std::string_view chain)
{
    if (ipt(fam, {"-t", table, "-C", "OUTPUT", "-j", chain})) {
        return true;
    }
    return ipt(fam, {"-t", table, "-I", "OUTPUT", "1", "-j", chain});
}

void drop_chain(const Family& fam, std::string_view table, std::string_view chain)
{
    // Remove every jump (a manually duplicated one would otherwise survive).
    for (int i = 0; i < 16 && ipt(fam, {"-t", table, "-D", "OUTPUT", "-j", chain}); ++i) {
    }
    static_cast<void>(ipt(fam, {"-t", table, "-F", chain}));
    static_cast<void>(ipt(fam, {"-t", table, "-X", chain}));
}

} // namespace

RulesState TrafficRules::apply(const std::vector<unsigned>& boost_uids,
                               const std::vector<unsigned>& jail_uids)
{
    std::set<unsigned> jail(jail_uids.begin(), jail_uids.end());
    std::set<unsigned> boost_set;
    for (const unsigned u : boost_uids) {
        if (jail.count(u) == 0) boost_set.insert(u); // a jailed app is not worth prioritising
    }
    const std::vector<unsigned> boost(boost_set.begin(), boost_set.end());
    const std::vector<unsigned> jail_v(jail.begin(), jail.end());

    state_.error.clear();

    if (boost.empty() && jail_v.empty()) {
        if (state_.active) {
            teardown();
        }
        return state_;
    }

    bool ok = true;

    // QoS: try DSCP; a kernel without xt_DSCP rejects the whole transaction,
    // in which case fall back to the fwmark variant.
    {
        bool dscp = state_.dscp;
        std::string script = make_qos_script(boost, dscp);
        if (script != last_qos_) {
            std::string err;
            bool done = true;
            for (const auto& fam : kFamilies) {
                if (!restore(fam, script, err)) { done = false; break; }
            }
            if (!done && dscp) {
                dscp = false;
                script = make_qos_script(boost, false);
                done = true;
                for (const auto& fam : kFamilies) {
                    if (!restore(fam, script, err)) { done = false; break; }
                }
            }
            if (done) {
                state_.dscp = dscp;
                last_qos_ = script;
                for (const auto& fam : kFamilies) ensure_jump(fam, "mangle", kQosChain);
            } else {
                state_.error = err;
                ok = false;
            }
        }
    }

    {
        const std::string script = make_jail_script(jail_v);
        if (script != last_jail_) {
            std::string err;
            bool done = true;
            for (const auto& fam : kFamilies) {
                if (!restore(fam, script, err)) { done = false; break; }
            }
            if (done) {
                last_jail_ = script;
                for (const auto& fam : kFamilies) ensure_jump(fam, "filter", kJailChain);
            } else {
                state_.error = err;
                ok = false;
            }
        }
    }

    state_.boost = boost.size();
    state_.jail = jail_v.size();
    state_.active = true;
    if (!ok) {
        Logger::warn("yay_net: traffic rules not fully applied: " + state_.error);
    }
    return state_;
}

bool TrafficRules::reassert()
{
    if (!state_.active) {
        return true;
    }
    bool intact = true;
    for (const auto& fam : kFamilies) {
        if (!last_qos_.empty() && !ensure_jump(fam, "mangle", kQosChain)) {
            last_qos_.clear();   // forget the memo: apply() must rebuild the chain
            intact = false;
        }
        if (!last_jail_.empty() && !ensure_jump(fam, "filter", kJailChain)) {
            last_jail_.clear();
            intact = false;
        }
    }
    if (!intact) {
        Logger::warn("yay_net: traffic-rule chains vanished (netd rebuilt iptables?) — rebuilding");
    }
    return intact;
}

void TrafficRules::teardown()
{
    for (const auto& fam : kFamilies) {
        drop_chain(fam, "mangle", kQosChain);
        drop_chain(fam, "filter", kJailChain);
    }
    last_qos_.clear();
    last_jail_.clear();
    state_.active = false;
    state_.boost = 0;
    state_.jail = 0;
}
