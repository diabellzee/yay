// Wrong-typed fields in hand-edited configs must be REJECTED or ignored — never
// raise an exception out of a noexcept validator (std::terminate = the whole
// yay_apply pass dies). Found by tests/fuzz_parsers.cpp: `"enabled": 1`.
//
//   g++ -std=c++20 -I src -I <nlohmann> tests/config_robust_test.cpp src/json_config.cpp
//       src/rules_engine.cpp src/hash_util.cpp src/exec_util.cpp src/logger.cpp -o /tmp/config_robust_test

#include "json_config.h"
#include "rules_engine.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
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

bool valid(ConfigKind k, const char* text, std::string* err = nullptr)
{
    return validate_config_shape(Json::parse(text), k, err);
}

void test_validators_reject_not_crash()
{
    std::string err;
    // "enabled" of every wrong type, in every list-shaped config.
    for (const char* bad : {"1", "0", "\"true\"", "\"false\"", "null", "[]", "{}", "1.5"}) {
        const std::string e = std::string(R"({"enabled":)") + bad + "}";
        CHECK(!valid(ConfigKind::Rules, ("{\"components\":[{\"package\":\"a.b\",\"component\":\"a.b.C\"," + e.substr(1, e.size() - 2) + "}]}").c_str(), &err));
        CHECK(err.find("enabled") != std::string::npos);
        CHECK(!valid(ConfigKind::Rules, ("{\"appops\":[{\"package\":\"a.b\",\"op\":1," + e.substr(1, e.size() - 2) + "}]}").c_str()));
        CHECK(!valid(ConfigKind::GameConfig, ("{\"games\":[{\"package\":\"a.b\"," + e.substr(1, e.size() - 2) + "}]}").c_str()));
    }
    // Other wrong types the consumers would otherwise trip over.
    CHECK(!valid(ConfigKind::Rules, R"({"components":[{"package":"a.b","component":"a.b.C","action":5}]})"));
    CHECK(!valid(ConfigKind::Rules, R"({"appops":[{"package":"a.b","op":1,"mode":true}]})"));
    CHECK(!valid(ConfigKind::GameConfig, R"({"games":[{"package":"a.b","cleanup_logs":"yes"}]})"));
    // A DISABLED entry still must not carry a non-boolean flag, but need not be otherwise well-formed.
    CHECK(valid(ConfigKind::Rules, R"({"components":[{"enabled":false,"junk":1}]})"));
    // Well-formed configs still pass.
    CHECK(valid(ConfigKind::Rules, R"({"components":[{"package":"a.b","component":"a.b.C","action":"enable"}],
        "appops":[{"package":"a.b","op":"android:x","mode":"ignore","enabled":true}]})"));
    CHECK(valid(ConfigKind::GameConfig, R"({"games":[{"package":"a.b","downscale":0.7,"cleanup_logs":true}]})"));
}

void test_safe_getters()
{
    const Json j = Json::parse(R"({"s":"x","b":true,"i":5,"bad_s":1,"bad_b":"yes","bad_i":"7","f":1.5})");
    CHECK(json_str(j, "s", "d") == "x");
    CHECK(json_str(j, "bad_s", "d") == "d");     // wrong type -> default, no throw
    CHECK(json_str(j, "missing", "d") == "d");
    CHECK(json_bool(j, "b", false));
    CHECK(!json_bool(j, "bad_b", false));
    CHECK(json_bool(j, "bad_b", true));
    CHECK(json_int(j, "i", 0) == 5);
    CHECK(json_int(j, "bad_i", 9) == 9);
    CHECK(json_int(j, "f", 9) == 9);
    CHECK(json_wrong_bool(j, "bad_b") && !json_wrong_bool(j, "b") && !json_wrong_bool(j, "missing"));
    CHECK(json_wrong_string(j, "bad_s") && !json_wrong_string(j, "s"));
    // Non-object receivers are harmless.
    const Json arr = Json::array({1, 2});
    CHECK(json_str(arr, "s", "d") == "d" && !json_bool(arr, "b", false) && json_int(Json(nullptr), "i", 3) == 3);
}

void test_desired_entries_skips_bad_entries_not_the_pass()
{
    const Json cfg = Json::parse(R"({"components":[
        {"package":"a.b","component":"a.b.Ok"},
        {"package":true,"component":"a.b.X"},
        {"package":"a.b","component":7},
        {"package":"a.b","component":"a.b.Y","action":9},
        {"package":"a.b","component":"a.b.Z","enabled":"no"},
        {"package":"c.d","component":"c.d.Ok2","action":"enable"}],
      "appops":[{"package":"a.b","op":"android:x","mode":3},{"package":"a.b","op":2,"mode":"deny"}]})");
    int invalid = 0, dup = 0;
    const auto d = desired_entries(cfg, &invalid, &dup);   // must not throw
    bool has_ok = false, has_ok2 = false, has_op2 = false;
    for (const auto& e : d) {
        has_ok = has_ok || e.target == "a.b.Ok";
        has_ok2 = has_ok2 || (e.target == "c.d.Ok2" && e.value == "enable");
        has_op2 = has_op2 || (e.kind == 'o' && e.target == "2");
    }
    CHECK(has_ok && has_ok2 && has_op2);
}

void test_corrupt_journal_self_heals()
{
    // A hand-edited / corrupt journal must behave like "no journal", not wedge every run.
    const fs::path dir = fs::temp_directory_path() / ("yay_cfgrobust_" + std::to_string(::getpid()));
    fs::create_directories(dir / "bin");
    { std::ofstream f(dir / "bin" / "cmd"); f << "#!/bin/sh\nexit 0\n"; }
    fs::permissions(dir / "bin" / "cmd", fs::perms::owner_all);
    ::setenv("PATH", (dir / "bin").string().append(":").append(std::getenv("PATH")).c_str(), 1);

    const fs::path rules = dir / "rules.json", hash = dir / "h", journal = dir / "j.json";
    { std::ofstream f(rules); f << R"({"components":[{"package":"a.b","component":"a.b.C"}]})"; }
    for (const char* corrupt : {R"({"entries":[{"k":5,"p":true,"t":[],"a":{}}]})", R"({"entries":"nope"})", "{not json", R"({"entries":[{"k":"c","p":"a.b","t":"a.b.Old","a":"disable","n":"x"}]})"}) {
        { std::ofstream f(journal, std::ios::trunc); f << corrupt; }
        fs::remove(hash);
        Json cfg = Json::parse(std::string("{\"components\":[{\"package\":\"a.b\",\"component\":\"a.b.C\"}]}"));
        cfg["_source_path"] = rules.string();
        const auto r = apply_rules(cfg, hash.string(), journal.string());
        CHECK(r.failed == 0 && r.components_ok >= 1);
    }
    fs::remove_all(dir);
}
} // namespace

int main()
{
    test_validators_reject_not_crash();
    test_safe_getters();
    test_desired_entries_skips_bad_entries_not_the_pass();
    test_corrupt_journal_self_heals();
    std::printf("%d checks, %d failed\n", g_total, g_failed);
    return g_failed == 0 ? 0 : 1;
}
