// Deterministic mutation fuzzer for every parser that reads data we do not
// control (APK manifests/zips, dumpsys / appops / logcat output, packages.list,
// user-edited JSON). Everything runs as root on the device, so none of them may
// crash, hang or trip a sanitizer on malformed input.
//
//   g++ -std=c++20 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all
//       -I src -I <nlohmann> tests/fuzz_parsers.cpp src/axml_parser.cpp src/zip_reader.cpp
//       src/package_state.cpp src/appops_state.cpp src/net_policy.cpp src/net_presets.cpp
//       src/dns_policy.cpp src/rules_engine.cpp src/json_config.cpp src/hash_util.cpp
//       src/exec_util.cpp src/logger.cpp -lz -o /tmp/fuzz_parsers
//   FUZZ_ITERS=300000 FUZZ_SEED=1 /tmp/fuzz_parsers
//
// Iteration count defaults to a small CI-friendly number.

#include "axml_parser.h"
#include "appops_state.h"
#include "dns_policy.h"
#include "json_config.h"
#include "net_policy.h"
#include "package_state.h"
#include "rules_engine.h"
#include "zip_reader.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <random>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
const std::string kFix = "tests/fixtures/";

std::string slurp(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

struct Rng {
    std::mt19937_64 g;
    explicit Rng(uint64_t s) : g(s) {}
    size_t below(size_t n) { return n == 0 ? 0 : static_cast<size_t>(g() % n); }
};

std::string mutate(const std::string& seed, const std::vector<std::string>& pool, Rng& r)
{
    static const unsigned char kInteresting[] = {0, 1, 0x7f, 0x80, 0xff, '\n', '\r', '"', '\\', '/', ' ', ':', '[', ']', '{', '}', '0', '-'};
    std::string s = seed;
    const size_t rounds = 1 + r.below(6);
    for (size_t i = 0; i < rounds; ++i) {
        switch (r.below(9)) {
            case 0: if (!s.empty()) s[r.below(s.size())] ^= static_cast<char>(1U << r.below(8)); break;
            case 1: if (!s.empty()) s[r.below(s.size())] = static_cast<char>(kInteresting[r.below(sizeof(kInteresting))]); break;
            case 2: s.insert(r.below(s.size() + 1), 1 + r.below(8), static_cast<char>(r.g())); break;
            case 3: if (!s.empty()) { const size_t a = r.below(s.size()); s.erase(a, 1 + r.below(std::min<size_t>(64, s.size() - a))); } break;
            case 4: if (!s.empty()) s.resize(r.below(s.size() + 1)); break;
            case 5: if (!s.empty()) { const size_t a = r.below(s.size()); const size_t n = 1 + r.below(std::min<size_t>(256, s.size() - a)); s.insert(r.below(s.size() + 1), s.substr(a, n)); } break;
            case 6: if (!pool.empty() && !s.empty()) { const auto& o = pool[r.below(pool.size())]; if (!o.empty()) { const size_t a = r.below(o.size()); s.replace(r.below(s.size()), std::min<size_t>(r.below(64), s.size()), o.substr(a, 1 + r.below(std::min<size_t>(128, o.size() - a)))); } } break;
            case 7: if (s.size() >= 4) { const size_t a = r.below(s.size() - 3); const uint32_t v = r.below(2) ? 0xffffffffU : static_cast<uint32_t>(r.g()); for (int k = 0; k < 4; ++k) s[a + static_cast<size_t>(k)] = static_cast<char>(v >> (8 * k)); } break;
            default: if (!s.empty()) { const size_t a = r.below(s.size()); s[a] = static_cast<char>(s[a] + 1); } break;
        }
        if (s.size() > (1U << 20)) s.resize(1U << 20);
    }
    return s;
}

struct Target {
    const char* name;
    std::vector<std::string> seeds;
    std::function<void(const std::string&)> run;
};

double g_worst_ms = 0;
const char* g_worst_name = "";
} // namespace

int main()
{
    const long iters = std::getenv("FUZZ_ITERS") ? std::atol(std::getenv("FUZZ_ITERS")) : 3000;
    const uint64_t seed = std::getenv("FUZZ_SEED") ? std::strtoull(std::getenv("FUZZ_SEED"), nullptr, 10) : 1;

    const std::string apk1 = slurp(kFix + "app1.apk"), apk2 = slurp(kFix + "app1_split.apk");
    const std::string man1 = zip::extract_entry(kFix + "app1.apk", "AndroidManifest.xml").value_or("");
    const std::string man2 = zip::extract_entry(kFix + "app1_split.apk", "AndroidManifest.xml").value_or("");
    if (man1.empty() || apk1.empty()) { std::fprintf(stderr, "fixtures missing (run from the repo root)\n"); return 2; }

    const std::string tmp = "/tmp/yay_fuzz_" + std::to_string(::getpid()) + ".apk";
    std::vector<Target> targets;

    targets.push_back({"axml::parse_manifest", {man1, man2}, [](const std::string& s) {
        const auto m = axml::parse_manifest(s);
        (void)m.components.size();
        (void)axml::parse_manifest_components(s);
    }});
    targets.push_back({"zip::extract_entry", {apk1, apk2}, [&](const std::string& s) {
        { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); f.write(s.data(), static_cast<std::streamsize>(s.size())); }
        (void)zip::extract_entry(tmp, "AndroidManifest.xml");
        (void)zip::extract_entry(tmp, "classes.dex");
    }});
    targets.push_back({"pkgstate::parse_package_dump",
        {slurp(kFix + "dumpsys_package.txt"), slurp(kFix + "dumpsys_package_disabled_app.txt")}, [](const std::string& s) {
        (void)pkgstate::parse_package_dump(s, "com.example.demo");
        (void)pkgstate::parse_package_dump(s, "com.example.demo", 10);
    }});
    targets.push_back({"appops::parse_appops_get",
        {slurp(kFix + "appops_get.txt"), slurp(kFix + "appops_get_none.txt")}, [](const std::string& s) {
        (void)appops::parse_appops_get(s);
    }});
    targets.push_back({"net_policy event/packages/games", {
        "01-01 00:00:00.000 I wm_set_resumed_activity: [0,com.example.game/com.example.game.MainActivity,resumeTopActivity]\n"
        "I/screen_toggled( 1234): 1\nI/am_focused_activity( 1): [0,com.a/.B,x]\n",
        "com.a 10123 0 /data/user/0/com.a default:targetSdkVersion=31 3003\ncom.b 10124 1 /data/user/0/com.b default 1\n",
        "ResolveInfo{1 com.game.one/.Main m=0x0}\n  activityInfo:\n    applicationInfo:\n      category=0\n      packageName=com.game.one\n"},
        [](const std::string& s) {
        std::istringstream in(s);
        for (std::string line; std::getline(in, line);) (void)parse_event_line(line);
        (void)parse_packages_list(s, {"com.a", "com.b", "com.game.one"});
        (void)parse_declared_games(s);
    }});

    std::vector<std::string> json_seeds;
    for (const char* f : {"rules.json", "game_config.json", "io_config.json", "dns_config.json", "net_config.json"}) {
        json_seeds.push_back(slurp(std::string("config/") + f));
    }
    targets.push_back({"json configs → validate/parse/desired_entries", json_seeds, [](const std::string& s) {
        const Json j = Json::parse(s, nullptr, false);
        if (j.is_discarded()) return;
        // Each consumer is guarded individually so a failure names the culprit.
        // (Production callers wrap these in try/catch or call them noexcept;
        // an exception escaping one of the *parse* functions is still a bug:
        // they return std::optional precisely so callers need not.)
        const auto guarded = [&](const char* what, const auto& fn) {
            try { fn(); } catch (const std::exception& e) {
                std::fprintf(stderr, "EXCEPTION in %s: %s\n", what, e.what());
                std::ofstream("/tmp/fuzz_crash.json", std::ios::binary) << s;
                std::abort();
            }
        };
        for (auto k : {ConfigKind::Rules, ConfigKind::GameConfig, ConfigKind::IoConfig, ConfigKind::DnsConfig, ConfigKind::NetConfig}) {
            std::string err;
            guarded("validate_config_shape", [&] { (void)validate_config_shape(j, k, &err); });
        }
        guarded("parse_net_config", [&] { (void)parse_net_config(j); });
        guarded("parse_dns_config", [&] { (void)parse_dns_config(j); });
        try { (void)desired_entries(j); } catch (const std::exception&) { /* apply_rules catches this; see rules_engine */ }
    }});

    if (const char* only = std::getenv("FUZZ_ONLY")) {
        std::vector<Target> keep;
        for (auto& t : targets) if (std::string(t.name).find(only) != std::string::npos) keep.push_back(std::move(t));
        targets = std::move(keep);
    }
    std::printf("fuzzing %zu targets x %ld iterations (seed %llu)\n", targets.size(), iters,
                static_cast<unsigned long long>(seed));
    for (auto& t : targets) {
        Rng rng(seed ^ std::hash<std::string>{}(t.name));
        double worst = 0; long runs = 0;
        for (const auto& s : t.seeds) { t.run(s); ++runs; }          // the pristine seeds first
        for (long i = 0; i < iters; ++i, ++runs) {
            const std::string& base = t.seeds[rng.below(t.seeds.size())];
            const std::string in = mutate(base, t.seeds, rng);
            const auto t0 = Clock::now();
            t.run(in);
            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            if (ms > worst) worst = ms;
            if (ms > 2000.0) {                                        // a parser must never take seconds
                std::fprintf(stderr, "SLOW (%.0f ms) in %s — input size %zu\n", ms, t.name, in.size());
                std::ofstream("/tmp/fuzz_slow.bin", std::ios::binary) << in;
                return 1;
            }
        }
        std::printf("  %-48s %7ld runs, worst %.1f ms\n", t.name, runs, worst);
        if (worst > g_worst_ms) { g_worst_ms = worst; g_worst_name = t.name; }
    }
    ::unlink(tmp.c_str());
    std::printf("no crash, no sanitizer report, no hang (slowest: %.1f ms in %s)\n", g_worst_ms, g_worst_name);
    return 0;
}
