// Host-side tests for yay_inspect's parsers, run from the repo root:
//
//   g++ -std=c++20 -I src tests/inspect_test.cpp src/axml_parser.cpp src/zip_reader.cpp src/package_state.cpp src/appops_state.cpp src/trackers.cpp src/logger.cpp -lz -o /tmp/inspect_test
//   /tmp/inspect_test
//
// tests/fixtures/app1.apk and app1_split.apk are REAL APKs built by `aapt` from
// the XML next to them, so the binary-XML decoder is checked against the genuine
// format. The dumpsys/appops texts are synthetic (see the note in each file).

#include "appops_state.h"
#include "appops_table.h"
#include "axml_parser.h"
#include "package_state.h"
#include "trackers.h"
#include "zip_reader.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>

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

const std::string kFix = "tests/fixtures/";

std::string slurp(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string manifest_of(const std::string& apk)
{
    const auto m = zip::extract_entry(kFix + apk, "AndroidManifest.xml");
    return m ? *m : std::string{};
}

const axml::Component* find(const axml::Manifest& m, const std::string& name)
{
    for (const auto& c : m.components) if (c.name == name) return &c;
    return nullptr;
}

bool has(const std::vector<std::string>& v, const std::string& s)
{
    return std::find(v.begin(), v.end(), s) != v.end();
}

void test_zip_and_manifest()
{
    const std::string bytes = manifest_of("app1.apk");
    CHECK(bytes.size() > 100U);                       // zip::extract_entry works on a real APK
    CHECK(!zip::extract_entry(kFix + "app1.apk", "no/such/entry").has_value());
    CHECK(!zip::extract_entry(kFix + "does-not-exist.apk", "AndroidManifest.xml").has_value());

    const axml::Manifest m = axml::parse_manifest(bytes);
    CHECK(m.ok);
    CHECK(m.package == "com.example.demo");
    CHECK(m.target_sdk == 30);
    // This is the regression for the struct-layout bug: the old parser read
    // attribute_count as 0 for every element and returned NO components.
    CHECK(m.components.size() == 11U);

    const auto* main_a = find(m, "com.example.demo.MainActivity");
    CHECK(main_a && main_a->type == axml::ComponentType::Activity);
    CHECK(main_a && main_a->exported && main_a->exported_explicit && main_a->launcher && main_a->has_intent_filter);
    CHECK(main_a && has(main_a->actions, "android.intent.action.MAIN"));

    const auto* internal = find(m, "com.example.demo.InternalActivity");
    CHECK(internal && !internal->exported && !internal->exported_explicit && !internal->has_intent_filter);

    // No exported attribute but an intent filter: exported BY DEFAULT.
    const auto* share = find(m, "com.example.demo.ui.ShareActivity");
    CHECK(share && share->exported && !share->exported_explicit && share->has_intent_filter && !share->launcher);

    const auto* alias = find(m, "com.example.demo.AliasEntry");
    CHECK(alias && alias->type == axml::ComponentType::Activity && alias->exported);

    const auto* sync = find(m, "com.example.demo.SyncService");
    CHECK(sync && sync->type == axml::ComponentType::Service && !sync->exported);
    CHECK(sync && sync->process == ":sync" && sync->permission == "android.permission.BIND_JOB_SERVICE");

    // android:enabled="@bool/..." must be flagged, not silently read as true/false.
    const auto* alarm = find(m, "androidx.work.impl.background.systemalarm.SystemAlarmService");
    CHECK(alarm && alarm->enabled_is_resource);

    // Relative name without a dot resolves against the package; enabled="false" is honoured.
    const auto* odd = find(m, "com.example.demo.OddlyRelative");
    CHECK(odd && !odd->enabled && !odd->enabled_is_resource);

    const auto* boot = find(m, "com.example.demo.BootReceiver");
    CHECK(boot && boot->type == axml::ComponentType::Receiver && boot->exported);
    CHECK(boot && boot->actions.size() == 3U && has(boot->actions, "android.intent.action.BOOT_COMPLETED"));

    const auto* fcm = find(m, "com.google.firebase.iid.FirebaseInstanceIdReceiver");
    CHECK(fcm && fcm->permission == "com.google.android.c2dm.permission.SEND");

    // Providers: not exported by default at targetSdk >= 17.
    const auto* prov = find(m, "com.example.demo.DataProvider");
    CHECK(prov && prov->type == axml::ComponentType::Provider && !prov->exported);
    CHECK(prov && prov->authorities == "com.example.demo.data;com.example.demo.alt");
    const auto* ads = find(m, "com.google.android.gms.ads.MobileAdsInitProvider");
    CHECK(ads && !ads->exported && ads->exported_explicit);

    // The split APK declares more components (and repeats one).
    const axml::Manifest sp = axml::parse_manifest(manifest_of("app1_split.apk"));
    CHECK(sp.ok && sp.package == "com.example.demo" && sp.components.size() == 3U);
    CHECK(find(sp, "com.example.demo.extra.ExtraActivity") != nullptr);
    CHECK(find(sp, "com.applovin.impl.sdk.AppLovinBroadcastReceiver") != nullptr);
    CHECK(sp.target_sdk == 1);   // no <uses-sdk>: the platform default

    // legacy entry point still works
    CHECK(axml::parse_manifest_components(bytes).size() == 11U);
}

// A parser fed hostile or damaged data must neither crash nor hang. Run under
// -fsanitize=address,undefined to make "no crash" mean "no out-of-bounds read".
void test_robustness()
{
    CHECK(!axml::parse_manifest("").ok);
    CHECK(!axml::parse_manifest("not xml at all").ok);
    CHECK(!axml::parse_manifest(std::string(64, '\0')).ok);

    const std::string good = manifest_of("app1.apk");
    // every truncation point
    for (std::size_t n = 0; n < good.size(); ++n) {
        const auto m = axml::parse_manifest(std::string_view(good).substr(0, n));
        CHECK(m.components.size() <= 11U);
    }
    // deterministic byte-flip fuzz
    unsigned seed = 12345;
    const auto rnd = [&seed]() { seed = seed * 1103515245U + 12345U; return (seed >> 16) & 0x7fffU; };
    for (int i = 0; i < 4000; ++i) {
        std::string mut = good;
        for (int k = 0; k < 1 + static_cast<int>(rnd() % 6U); ++k) {
            mut[rnd() % mut.size()] = static_cast<char>(rnd() & 0xffU);
        }
        const auto m = axml::parse_manifest(mut);
        CHECK(m.components.size() < 1000U);
    }
}

void test_package_dump()
{
    const std::string dump = slurp(kFix + "dumpsys_package.txt");
    const auto o = pkgstate::parse_package_dump(dump, "com.example.demo");
    CHECK(o.found);
    CHECK(o.app_enabled_state == 0);
    // user 0 only: MainActivity (user 10) and DataProvider (hidden-system copy) are NOT here
    CHECK(o.disabled.size() == 4U);
    CHECK(o.disabled.count("com.example.demo.SyncService") == 1U);
    CHECK(o.disabled.count("com.example.demo.BootReceiver") == 1U);
    CHECK(o.disabled.count("com.example.demo.RelativeSpelling") == 1U);   // ".Rel" expanded
    CHECK(o.disabled.count("com.example.demo.SlashSpelling") == 1U);      // "pkg/Class" stripped
    CHECK(o.disabled.count("com.example.demo.MainActivity") == 0U);
    CHECK(o.disabled.count("com.example.demo.DataProvider") == 0U);
    CHECK(o.disabled.count("com.example.demo.NotOurs") == 0U);            // a different package's block
    CHECK(o.enabled.size() == 1U && o.enabled.count("com.example.demo.OddlyRelative") == 1U);

    const auto u10 = pkgstate::parse_package_dump(dump, "com.example.demo", 10);
    CHECK(u10.found && u10.disabled.count("com.example.demo.MainActivity") == 1U && u10.disabled.size() == 1U);

    const auto off = pkgstate::parse_package_dump(slurp(kFix + "dumpsys_package_disabled_app.txt"), "com.example.demo");
    CHECK(off.found && off.app_enabled_state == 3 && off.disabled.empty());
    CHECK(std::string(pkgstate::app_state_name(off.app_enabled_state)) == "disabled_user");
    CHECK(std::string(pkgstate::app_state_name(0)) == "default");

    CHECK(!pkgstate::parse_package_dump(dump, "com.not.installed").found);
    CHECK(!pkgstate::parse_package_dump("", "com.example.demo").found);
    CHECK(!pkgstate::parse_package_dump("garbage\n\n   \nmore garbage", "com.example.demo").found);
    // CRLF line endings
    std::string crlf;
    for (const char c : dump) { if (c == '\n') crlf += '\r'; crlf += c; }
    CHECK(pkgstate::parse_package_dump(crlf, "com.example.demo").disabled.size() == 4U);
}

void test_appops()
{
    const auto ops = appops::parse_appops_get(slurp(kFix + "appops_get.txt"));
    std::map<std::string, appops::OpMode> by;
    for (const auto& o : ops) by[o.opstr] = o;

    CHECK(by.size() == 8U);
    CHECK(by.at("android:camera").mode == "ignore" && !by.at("android:camera").uid_mode);
    CHECK(by.at("android:post_notification").mode == "allow");
    CHECK(by.at("android:read_clipboard").mode == "deny");
    CHECK(by.at("android:start_foreground").mode == "mode=7");        // unnamed numeric mode kept
    CHECK(by.at("android:oem_custom_op").mode == "allow");
    // uid-level line first, package-level line second: the package-level one wins
    CHECK(by.at("android:coarse_location").mode == "foreground" && !by.at("android:coarse_location").uid_mode);
    // uid-only op stays marked as such
    CHECK(by.at("android:run_in_background").mode == "ignore" && by.at("android:run_in_background").uid_mode);

    CHECK(appops::parse_appops_get(slurp(kFix + "appops_get_none.txt")).empty());   // "No operations."
    CHECK(appops::parse_appops_get("").empty());
    CHECK(appops::parse_appops_get("Package com.x:\n  some prose: with colon\n").empty());
}

void test_trackers()
{
    using trackers::Kind;
    CHECK(trackers::classify("com.google.android.gms.ads.MobileAdsInitProvider") == Kind::Ads);
    CHECK(trackers::classify("com.applovin.impl.sdk.AppLovinBroadcastReceiver") == Kind::Ads);
    CHECK(trackers::classify("com.google.firebase.analytics.FirebaseAnalytics") == Kind::Analytics);
    CHECK(trackers::classify("com.adjust.sdk.AdjustReferrerReceiver") == Kind::Analytics);
    CHECK(trackers::classify("com.applovin") == Kind::Ads);                  // exact prefix
    CHECK(trackers::classify("com.applovin$Inner") == Kind::Ads);
    CHECK(trackers::classify("com.applovinfoo.Thing") == Kind::None);        // package boundary, not substring
    CHECK(trackers::classify("com.example.demo.MainActivity") == Kind::None);
    CHECK(trackers::classify("androidx.work.impl.background.systemalarm.SystemAlarmService") == Kind::None);
    CHECK(trackers::classify("") == Kind::None);
    CHECK(std::string(trackers::kind_name(Kind::Ads)) == "ads" && std::string(trackers::kind_name(Kind::None)).empty());
}

void test_appops_table()
{
    std::set<std::string_view> seen;
    for (const auto& op : appops::kKnownOps) {
        CHECK(op.opstr.rfind("android:", 0) == 0);
        CHECK(!op.label.empty() && !op.category.empty());
        CHECK(seen.insert(op.opstr).second);                                  // no duplicates
        CHECK(op.since >= 0 && op.since <= 40);
        for (const char c : op.opstr.substr(8)) CHECK((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_');
    }
    CHECK(seen.count("android:read_media_images") == 1U);
    CHECK(seen.count("android:bluetooth_connect") == 1U);
}
} // namespace

int main()
{
    test_zip_and_manifest();
    test_robustness();
    test_package_dump();
    test_appops();
    test_trackers();
    test_appops_table();
    std::printf("%d checks, %d failed\n", g_total, g_failed);
    return g_failed == 0 ? 0 : 1;
}
