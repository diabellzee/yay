#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace axml {

// Decoder for the compiled (binary) AndroidManifest.xml inside an APK — the
// "AXML" chunk format documented in AOSP's ResourceTypes.h. Scoped to what
// yay_inspect needs: the four component kinds and the facts about each that
// matter when deciding what to disable.

enum class ComponentType { Activity, Service, Receiver, Provider };

struct Component {
    ComponentType type = ComponentType::Activity;
    std::string name;                  // fully-qualified class name

    // Effective value: the explicit attribute if present, otherwise what the
    // platform implies (intent filter => exported; providers: targetSdk < 17).
    bool exported = false;
    bool exported_explicit = false;

    bool enabled = true;               // manifest default; false only if explicitly false
    bool enabled_is_resource = false;  // android:enabled was a @bool reference — the real
                                       // default is in resources.arsc, which we do not resolve

    bool has_intent_filter = false;
    bool launcher = false;             // MAIN + LAUNCHER (or LEANBACK_LAUNCHER) filter

    std::string permission;
    std::string process;
    std::string authorities;           // providers
    std::vector<std::string> actions;     // distinct, capped
    std::vector<std::string> categories;  // distinct, capped
};

struct Manifest {
    bool ok = false;
    std::string package;
    int target_sdk = 1;                // platform default when <uses-sdk> says nothing
    std::vector<Component> components;
};

// Never throws; a malformed file yields ok == false and no components.
[[nodiscard]] Manifest parse_manifest(std::string_view axml_bytes) noexcept;

// Kept for callers that only want the list.
[[nodiscard]] std::vector<Component> parse_manifest_components(std::string_view axml_bytes) noexcept;

} // namespace axml
