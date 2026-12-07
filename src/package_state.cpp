#include "package_state.h"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace pkgstate {

namespace {

[[nodiscard]]
std::size_t indent_of(std::string_view line) noexcept
{
    std::size_t n = 0;
    while (n < line.size() && (line[n] == ' ' || line[n] == '\t')) ++n;
    return n;
}

[[nodiscard]]
std::string_view trim(std::string_view s) noexcept
{
    const auto sp = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    while (!s.empty() && sp(s.front())) s.remove_prefix(1U);
    while (!s.empty() && sp(s.back())) s.remove_suffix(1U);
    return s;
}

// Entries are class names; tolerate "pkg/Class" and ".Relative" spellings so a
// rule written either way matches.
[[nodiscard]]
std::string normalize(std::string_view entry, std::string_view package)
{
    entry = trim(entry);
    if (const auto slash = entry.find('/'); slash != std::string_view::npos) entry.remove_prefix(slash + 1U);
    if (!entry.empty() && entry.front() == '.') return std::string(package) + std::string(entry);
    return std::string(entry);
}

} // namespace

const char* app_state_name(int s) noexcept
{
    switch (s) {
        case 0: return "default";
        case 1: return "enabled";
        case 2: return "disabled";
        case 3: return "disabled_user";
        case 4: return "disabled_until_used";
        default: return "unknown";
    }
}

Overrides parse_package_dump(std::string_view dump, std::string_view package, int user)
{
    Overrides out;
    const std::string pkg_header = "Package [" + std::string(package) + "]";
    const std::string user_header = "User " + std::to_string(user) + ":";

    bool in_pkg = false;
    bool pkg_done = false;
    std::size_t pkg_indent = 0;

    bool in_user = false;
    std::size_t user_indent = 0;

    enum class List { None, Disabled, Enabled } list = List::None;
    std::size_t list_indent = 0;

    std::size_t pos = 0;
    while (pos < dump.size()) {
        auto nl = dump.find('\n', pos);
        if (nl == std::string_view::npos) nl = dump.size();
        std::string_view raw = dump.substr(pos, nl - pos);
        pos = nl + 1U;
        if (!raw.empty() && raw.back() == '\r') raw.remove_suffix(1U);
        const std::string_view line = trim(raw);
        if (line.empty()) continue;
        const std::size_t ind = indent_of(raw);

        if (!in_pkg) {
            if (!pkg_done && line.substr(0, pkg_header.size()) == pkg_header) {
                in_pkg = true;
                pkg_indent = ind;
            }
            continue;
        }

        // The block ends at the next line that is not indented deeper than its header.
        if (ind <= pkg_indent) {
            in_pkg = false;
            pkg_done = true;
            in_user = false;
            list = List::None;
            if (out.found) break;
            continue;
        }

        if (line.substr(0, user_header.size()) == user_header) {
            in_user = true;
            user_indent = ind;
            list = List::None;
            out.found = true;
            // "User 0: ceDataInode=... installed=true ... enabled=0 ..."
            const auto at = line.find(" enabled=");
            if (at != std::string_view::npos) {
                const std::string_view num = line.substr(at + 9U);
                int v = -1;
                const auto r = std::from_chars(num.data(), num.data() + num.size(), v);
                if (r.ec == std::errc{}) out.app_enabled_state = v;
            }
            continue;
        }
        if (!in_user) continue;
        if (ind <= user_indent) {         // another "User N:" block, or the user block ended
            in_user = false;
            list = List::None;
            continue;
        }

        if (list != List::None && ind > list_indent) {
            auto& dest = (list == List::Disabled) ? out.disabled : out.enabled;
            dest.insert(normalize(line, package));
            continue;
        }

        list = List::None;
        if (line == "disabledComponents:") { list = List::Disabled; list_indent = ind; }
        else if (line == "enabledComponents:") { list = List::Enabled; list_indent = ind; }
    }
    return out;
}

} // namespace pkgstate
