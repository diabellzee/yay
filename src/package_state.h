#pragma once

// What PackageManager currently says about an app's components, read from
// `dumpsys package <pkg>`. The manifest only knows a component's DEFAULT
// state; whatever was changed at runtime (`pm disable`, another tool, a rule
// of this very module) is recorded per user in the package settings and shows
// up there as two lists.

#include <set>
#include <string>
#include <string_view>

namespace pkgstate {

struct Overrides {
    bool found = false;             // a "Package [pkg]" block with the requested user was seen
    std::set<std::string> disabled; // fully-qualified class names
    std::set<std::string> enabled;  // explicitly enabled (overrides a manifest enabled="false")
    int app_enabled_state = -1;     // PackageManager's COMPONENT_ENABLED_STATE_*; -1 unknown
};

// 0 default, 1 enabled, 2 disabled, 3 disabled by user, 4 disabled until used.
[[nodiscard]] const char* app_state_name(int s) noexcept;

// Only the FIRST "Package [pkg]" block is used (a later "Hidden system
// packages" copy of an updated system app describes the superseded version).
[[nodiscard]] Overrides parse_package_dump(std::string_view dump, std::string_view package, int user = 0);

} // namespace pkgstate
