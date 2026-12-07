#pragma once

#include <string_view>

namespace trackers {

enum class Kind { None, Ads, Analytics };

// Heuristic: does this component's class belong to a well-known advertising
// or analytics SDK, judged by package prefix? It is a hand-written list of
// widely used SDK namespaces, NOT a complete or authoritative tracker
// database — a miss means "not recognised", never "clean".
[[nodiscard]] Kind classify(std::string_view class_name) noexcept;

[[nodiscard]] const char* kind_name(Kind k) noexcept; // "ads" | "analytics" | ""

} // namespace trackers
