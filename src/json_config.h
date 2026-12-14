#pragma once
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using Json = nlohmann::json;

// Non-throwing field readers for hand-edited / possibly corrupt JSON.
//
// nlohmann's Json::value() and get<T>() THROW on a type mismatch
// ("enabled": 1, "package": true, ...). Inside a noexcept function that is
// std::terminate; elsewhere it aborts a whole apply pass over one bad entry.
// These return the default instead, so a wrong-typed field degrades to "not
// set". Use json_has_type_error() when a wrong type must be rejected instead.
[[nodiscard]]
inline std::string json_str(const Json& obj, const char* key, std::string def = {}) noexcept
{
    try {
        const auto it = obj.find(key);
        if (it != obj.end() && it->is_string()) return it->get<std::string>();
    } catch (...) {
    }
    return def;
}

[[nodiscard]]
inline bool json_bool(const Json& obj, const char* key, bool def) noexcept
{
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_boolean()) ? it->get<bool>() : def;
}

[[nodiscard]]
inline long long json_int(const Json& obj, const char* key, long long def) noexcept
{
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_number_integer()) ? it->get<long long>() : def;
}

// True when `key` is present but NOT of the expected kind (e.g. "enabled": 1).
[[nodiscard]]
inline bool json_wrong_bool(const Json& obj, const char* key) noexcept
{
    const auto it = obj.find(key);
    return it != obj.end() && !it->is_boolean();
}

[[nodiscard]]
inline bool json_wrong_string(const Json& obj, const char* key) noexcept
{
    const auto it = obj.find(key);
    return it != obj.end() && !it->is_string();
}

// Load JSON from file. Returns nullopt on parse error, missing file, or
// oversized file (>4 MB sanity cap).
[[nodiscard]]
std::optional<Json> load_json(std::string_view path) noexcept;

// Save JSON to file atomically (write to .tmp, fsync, then rename).
[[nodiscard]]
bool save_json(std::string_view path, const Json& j) noexcept;

// Lightweight structural sanity check for the yay config files —
// intentionally not a full JSON-Schema validator (no extra dependency,
// nlohmann/json already does syntax validation in load_json). This exists
// to catch a config that *parses* fine as JSON but has the wrong shape —
// e.g. "components" present but not an array, or an array entry that's
// not an object — *before* it reaches apply_components/apply_appops/
// apply_game_mode, which already skip malformed individual entries but
// don't reject a structurally wrong file as a whole. Most valuable once
// rules.json/game_config.json/io_config.json may be written by a web UI
// rather than hand-edited: a bug on that side should surface as a clear
// rejected-config error, not partial silent skips deep in the apply path.
//
// Returns true if `cfg` has a sane top-level shape for `kind`. On failure,
// `error_out` (if non-null) is set to a short human-readable reason.
enum class ConfigKind { Rules, GameConfig, IoConfig, DnsConfig, NetConfig };

[[nodiscard]]
bool validate_config_shape(
    const Json& cfg,
    ConfigKind kind,
    std::string* error_out = nullptr) noexcept;
