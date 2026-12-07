#include "trackers.h"

#include <algorithm>
#include <iterator>

namespace trackers {

namespace {

struct Entry {
    std::string_view prefix;
    Kind kind;
};

// Matched on a package boundary: "com.applovin" matches "com.applovin.sdk.X"
// and "com.applovin", but not "com.applovinfoo.X".
constexpr Entry kList[] = {
    // advertising
    {"com.google.android.gms.ads", Kind::Ads},
    {"com.google.ads", Kind::Ads},
    {"com.facebook.ads", Kind::Ads},
    {"com.applovin", Kind::Ads},
    {"com.unity3d.ads", Kind::Ads},
    {"com.unity3d.services", Kind::Ads},
    {"com.ironsource", Kind::Ads},
    {"com.vungle", Kind::Ads},
    {"com.chartboost", Kind::Ads},
    {"com.mopub", Kind::Ads},
    {"com.inmobi", Kind::Ads},
    {"com.adcolony", Kind::Ads},
    {"com.startapp", Kind::Ads},
    {"com.bytedance.sdk.openadsdk", Kind::Ads},
    {"com.mbridge", Kind::Ads},
    {"com.smaato", Kind::Ads},
    {"com.tapjoy", Kind::Ads},
    {"com.fyber", Kind::Ads},
    {"com.yandex.mobile.ads", Kind::Ads},
    {"com.my.target", Kind::Ads},
    {"com.amazon.device.ads", Kind::Ads},
    {"net.pubnative", Kind::Ads},
    {"com.pubmatic", Kind::Ads},
    {"com.criteo", Kind::Ads},
    // analytics / attribution / crash & engagement reporting
    {"com.google.firebase.analytics", Kind::Analytics},
    {"com.google.android.gms.measurement", Kind::Analytics},
    {"com.google.android.gms.analytics", Kind::Analytics},
    {"com.google.android.gms.tagmanager", Kind::Analytics},
    {"com.google.firebase.crashlytics", Kind::Analytics},
    {"com.google.firebase.perf", Kind::Analytics},
    {"com.crashlytics", Kind::Analytics},
    {"com.facebook.appevents", Kind::Analytics},
    {"com.flurry", Kind::Analytics},
    {"com.appsflyer", Kind::Analytics},
    {"com.adjust.sdk", Kind::Analytics},
    {"io.branch", Kind::Analytics},
    {"com.mixpanel", Kind::Analytics},
    {"com.amplitude", Kind::Analytics},
    {"com.segment.analytics", Kind::Analytics},
    {"io.sentry", Kind::Analytics},
    {"com.bugsnag", Kind::Analytics},
    {"com.onesignal", Kind::Analytics},
    {"com.braze", Kind::Analytics},
    {"com.appboy", Kind::Analytics},
    {"com.kochava", Kind::Analytics},
    {"com.singular", Kind::Analytics},
    {"com.clevertap", Kind::Analytics},
    {"com.moengage", Kind::Analytics},
    {"com.urbanairship", Kind::Analytics},
    {"com.leanplum", Kind::Analytics},
    {"com.microsoft.appcenter", Kind::Analytics},
    {"com.umeng", Kind::Analytics},
    {"com.tencent.stat", Kind::Analytics},
    {"com.baidu.mobstat", Kind::Analytics},
    {"com.newrelic", Kind::Analytics},
    {"com.datadog", Kind::Analytics},
};

} // namespace

Kind classify(std::string_view cls) noexcept
{
    const auto it = std::find_if(std::begin(kList), std::end(kList), [&](const Entry& e) {
        if (cls.substr(0, e.prefix.size()) != e.prefix) return false;
        return cls.size() == e.prefix.size() || cls[e.prefix.size()] == '.' || cls[e.prefix.size()] == '$';
    });
    return it == std::end(kList) ? Kind::None : it->kind;
}

const char* kind_name(Kind k) noexcept
{
    switch (k) {
        case Kind::Ads: return "ads";
        case Kind::Analytics: return "analytics";
        case Kind::None: break;
    }
    return "";
}

} // namespace trackers
