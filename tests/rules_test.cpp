// Host-side tests for rules_engine: the pure planner, and a full apply/revert
// cycle against a fake `cmd` on PATH (no Android needed).
//
//   g++ -std=c++20 -I src -I <nlohmann> tests/rules_test.cpp src/rules_engine.cpp \
//       src/exec_util.cpp src/hash_util.cpp src/json_config.cpp src/logger.cpp -o /tmp/rules_test

#include "rules_engine.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>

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

RuleEntry comp(const std::string& pkg, const std::string& c, const std::string& action = "disable")
{
    RuleEntry e;
    e.kind = 'c'; e.pkg = pkg; e.target = c; e.value = action;
    return e;
}
RuleEntry op(const std::string& pkg, const std::string& o, const std::string& mode = "ignore")
{
    RuleEntry e;
    e.kind = 'o'; e.pkg = pkg; e.target = o; e.value = mode;
    return e;
}

void test_desired_entries()
{
    const Json cfg = Json::parse(R"({
      "components": [
        {"package":"com.a","component":"com.a.Svc"},
        {"package":"com.a","component":"com.a.Svc"},
        {"package":"com.a","component":"com.a.Svc","action":"enable"},
        {"package":"com.b","component":"com.b.X","enabled":false},
        {"package":"bad pkg","component":"com.b.X"},
        {"package":"com.c","component":"com.c.Y","action":"enable"}
      ],
      "appops": [
        {"package":"com.a","op":"android:coarse_location","mode":"ignore"},
        {"package":"com.a","op":63,"mode":"deny"},
        {"package":"com.a","op":"android:get_usage_stats","mode":"--user"},
        {"package":"com.a","op":-1,"mode":"ignore"},
        {"package":"com.a","op":63,"mode":"allow"}
      ]
    })");
    int invalid = 0, dup = 0;
    const auto d = desired_entries(cfg, &invalid, &dup);
    // valid: Svc(disable), Y(enable), coarse_location, op63(deny)
    CHECK(d.size() == 4U);
    CHECK(dup == 3);       // repeated Svc (x2: same + conflicting action) and repeated op 63
    CHECK(invalid == 3);   // "bad pkg", mode "--user", negative op
    CHECK(d[0].key() == "c|com.a|com.a.Svc|disable");   // first entry wins
    bool disabled_skipped = true;
    for (const auto& e : d) disabled_skipped = disabled_skipped && e.pkg != "com.b";
    CHECK(disabled_skipped);
}

void test_plan()
{
    const auto a = comp("com.a", "A"), b = comp("com.b", "B"), c = comp("com.c", "C");

    auto p = plan_rules({a, b}, {}, false);
    CHECK(p.to_apply.size() == 2U && p.to_revert.empty() && p.keep.empty());

    p = plan_rules({a, b}, {a}, false);   // only the new one runs
    CHECK(p.to_apply.size() == 1U && p.to_apply[0].key() == b.key());
    CHECK(p.keep.size() == 1U && p.to_revert.empty());

    p = plan_rules({a}, {a, c}, false);   // c vanished from rules.json -> revert
    CHECK(p.to_apply.empty() && p.keep.size() == 1U);
    CHECK(p.to_revert.size() == 1U && p.to_revert[0].key() == c.key());

    // Same target, different desired value: re-apply, never revert it.
    p = plan_rules({comp("com.a", "A", "enable")}, {a}, false);
    CHECK(p.to_apply.size() == 1U && p.to_revert.empty() && p.keep.empty());

    p = plan_rules({a, b}, {a, b}, true);   // force: everything again
    CHECK(p.to_apply.size() == 2U && p.keep.empty() && p.to_revert.empty());

    p = plan_rules({}, {a, op("com.a", "63")}, false);   // everything removed
    CHECK(p.to_revert.size() == 2U && p.to_apply.empty());

    // A component and an appop for the same package never collide.
    CHECK(comp("com.a", "x").tkey() != op("com.a", "x").tkey());
}

// ── end-to-end against a fake `cmd` ─────────────────────────────────────────
std::string slurp(const fs::path& p)
{
    std::ifstream f(p);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
void write(const fs::path& p, const std::string& s) { std::ofstream(p, std::ios::trunc) << s; }
int count_lines_with(const std::string& text, const std::string& needle)
{
    int n = 0;
    std::size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) { ++n; pos += needle.size(); }
    return n;
}

Json load_cfg(const fs::path& rules)
{
    Json cfg = Json::parse(slurp(rules));
    cfg["_source_path"] = rules.string();
    return cfg;
}

void test_end_to_end()
{
    const fs::path dir = fs::temp_directory_path() / ("yay_rules_test_" + std::to_string(::getpid()));
    fs::create_directories(dir / "bin");

    // Fake `cmd`: logs every call; fails when the argument contains FAILME
    // and the FAIL flag file exists.
    write(dir / "bin" / "cmd",
          "#!/bin/sh\n"
          "echo \"$@\" >> '" + (dir / "calls.log").string() + "'\n"
          "case \"$*\" in *FAILME*) [ -f '" + (dir / "fail").string() + "' ] && { echo Error; exit 1; };; esac\n"
          "exit 0\n");
    fs::permissions(dir / "bin" / "cmd", fs::perms::owner_all);
    ::setenv("PATH", (dir / "bin").string().append(":").append(std::getenv("PATH")).c_str(), 1);

    const fs::path rules = dir / "rules.json", hash = dir / "rules.hash", journal = dir / "rules.applied.json";
    const auto calls = [&] { return slurp(dir / "calls.log"); };
    const auto reset_calls = [&] { fs::remove(dir / "calls.log"); };

    write(rules, R"({"components":[
        {"package":"com.a","component":"com.a.One"},
        {"package":"com.a","component":"com.a.FAILME"}],
      "appops":[{"package":"com.a","op":"android:coarse_location","mode":"ignore"}]})");

    // 1. First run; one entry fails. The hash must NOT be saved.
    write(dir / "fail", "1");
    auto r = apply_rules(load_cfg(rules), hash.string(), journal.string());
    CHECK(r.components_ok == 1 && r.appops_ok == 1 && r.failed == 1);
    CHECK(!fs::exists(hash));
    CHECK(fs::exists(journal));
    CHECK(count_lines_with(calls(), "package disable com.a/com.a.One") == 1);

    // 2. Second run: only the failed entry is retried (journal diff), not all.
    reset_calls();
    r = apply_rules(load_cfg(rules), hash.string(), journal.string());
    CHECK(r.failed == 1 && r.unchanged == 2);
    CHECK(count_lines_with(calls(), "com.a.One") == 0);
    CHECK(count_lines_with(calls(), "com.a.FAILME") == 1);

    // 3. Failure clears: it succeeds, the hash is saved.
    fs::remove(dir / "fail");
    reset_calls();
    r = apply_rules(load_cfg(rules), hash.string(), journal.string());
    CHECK(r.failed == 0 && r.components_ok == 1);
    CHECK(fs::exists(hash));

    // 4. Unchanged: fast path, no commands at all.
    reset_calls();
    r = apply_rules(load_cfg(rules), hash.string(), journal.string());
    CHECK(r.skipped);
    CHECK(calls().empty());

    // 5. Remove one component + switch an appop off: both are REVERTED.
    write(rules, R"({"components":[{"package":"com.a","component":"com.a.One"}],
      "appops":[{"package":"com.a","op":"android:coarse_location","mode":"ignore","enabled":false}]})");
    reset_calls();
    r = apply_rules(load_cfg(rules), hash.string(), journal.string());
    CHECK(r.reverted == 2 && r.failed == 0);
    CHECK(count_lines_with(calls(), "package default-state com.a/com.a.FAILME") == 1);
    CHECK(count_lines_with(calls(), "appops set com.a android:coarse_location default") == 1);
    CHECK(count_lines_with(calls(), "com.a.One") == 0);   // still applied, untouched

    // 6. Dry run changes nothing.
    write(rules, R"({"components":[{"package":"com.a","component":"com.a.Two"}]})");
    reset_calls();
    const std::string journal_before = slurp(journal);
    r = apply_rules(load_cfg(rules), hash.string(), journal.string(), false, true);
    CHECK(r.components_ok == 1 && r.reverted == 1);
    CHECK(calls().empty());
    CHECK(slurp(journal) == journal_before);

    // 7. --revert undoes everything in the journal and forgets the hash.
    reset_calls();
    r = revert_rules(journal.string(), hash.string());
    CHECK(r.reverted == 1 && r.failed == 0);   // com.a.One
    CHECK(count_lines_with(calls(), "package default-state com.a/com.a.One") == 1);
    CHECK(!fs::exists(hash));
    r = revert_rules(journal.string(), hash.string());
    CHECK(r.reverted == 0);                    // journal is now empty

    // 8. force re-applies everything even if nothing changed.
    write(rules, R"({"components":[{"package":"com.a","component":"com.a.One"}]})");
    r = apply_rules(load_cfg(rules), hash.string(), journal.string());
    CHECK(r.components_ok == 1);
    reset_calls();
    r = apply_rules(load_cfg(rules), hash.string(), journal.string(), true);
    CHECK(r.components_ok == 1 && r.unchanged == 0);
    CHECK(count_lines_with(calls(), "package disable com.a/com.a.One") == 1);

    // 9. No journal (upgrade from a version without one): hash alone is not
    //    trusted, entries are applied and a journal is created.
    fs::remove(journal);
    reset_calls();
    r = apply_rules(load_cfg(rules), hash.string(), journal.string());
    CHECK(!r.skipped && r.components_ok == 1);
    CHECK(fs::exists(journal));

    fs::remove_all(dir);
}
} // namespace

int main()
{
    test_desired_entries();
    test_plan();
    test_end_to_end();
    std::printf("%d checks, %d failed\n", g_total, g_failed);
    return g_failed == 0 ? 0 : 1;
}
