#pragma once

// Reads `cmd appops get <package>` — the CURRENT mode of the app's ops.

#include <string>
#include <string_view>
#include <vector>

namespace appops {

struct OpMode {
    std::string opstr;    // "android:coarse_location" (the name rules.json uses)
    std::string mode;     // allow | ignore | deny | default | foreground | mode=<n>
    bool uid_mode = false; // set at the UID level, shared by every package of the UID
};

// AOSP's shell prints, per op that has an explicit mode or recorded access:
//     COARSE_LOCATION: allow; time=+3d2h ago
//     Uid mode: RUN_IN_BACKGROUND: ignore
//     No operations.            (nothing at all)
// The name is AppOpsManager's debug name (UPPER_SNAKE, no "android:" prefix);
// "android:" + lowercase is the mechanical OPSTR form. Ops that are still on
// their default and were never touched are NOT printed at all.
[[nodiscard]] std::vector<OpMode> parse_appops_get(std::string_view text);

} // namespace appops
