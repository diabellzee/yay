#include "appops_state.h"

#include <algorithm>
#include <cctype>

namespace appops {

namespace {

[[nodiscard]]
std::string_view trim(std::string_view s) noexcept
{
    const auto sp = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
    while (!s.empty() && sp(s.front())) s.remove_prefix(1U);
    while (!s.empty() && sp(s.back())) s.remove_suffix(1U);
    return s;
}

[[nodiscard]]
bool valid_op_name(std::string_view n) noexcept
{
    return !n.empty() && std::all_of(n.begin(), n.end(), [](char c) {
        return std::isupper(static_cast<unsigned char>(c)) != 0 ||
               std::isdigit(static_cast<unsigned char>(c)) != 0 || c == '_';
    });
}

} // namespace

std::vector<OpMode> parse_appops_get(std::string_view text)
{
    std::vector<OpMode> out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        auto nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = trim(text.substr(pos, nl - pos));
        pos = nl + 1U;

        bool uid = false;
        constexpr std::string_view kUid = "Uid mode:";
        if (line.substr(0, kUid.size()) == kUid) {
            uid = true;
            line = trim(line.substr(kUid.size()));
        }

        const auto colon = line.find(':');
        if (colon == std::string_view::npos) continue;
        const std::string_view name = trim(line.substr(0, colon));
        if (!valid_op_name(name)) continue;   // "No operations.", "Package ...:", prose

        // mode is the first token after the colon, up to ';' / whitespace
        std::string_view rest = trim(line.substr(colon + 1U));
        auto end = rest.find_first_of("; \t");
        std::string mode(rest.substr(0, end));
        if (mode.empty()) continue;
        OpMode m;
        m.opstr = "android:";
        for (const char c : name) m.opstr.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        m.mode = std::move(mode);
        m.uid_mode = uid;

        // A package-level line for the same op overrides the uid-level one.
        const auto it = std::find_if(out.begin(), out.end(), [&](const OpMode& o) { return o.opstr == m.opstr; });
        if (it == out.end()) {
            out.push_back(std::move(m));
        } else if (!uid) {
            *it = std::move(m);
        }
    }
    return out;
}

} // namespace appops
