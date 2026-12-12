// yay_inspect — on-demand app inspector for the WebUI's "add rule" flow.
//
// Not part of the boot-time apply path: invoked lazily when the user picks an
// app, prints ONE JSON object to stdout and exits.
//
//   yay_inspect --app <package>         everything below, in one call
//   yay_inspect --components <package>  components only
//   yay_inspect --appops [package]      app-ops only (with <package>: their
//                                       current modes)
//
// What "everything" is:
//   components  activities / services / receivers / providers declared by the
//               package — from the compiled manifest of EVERY APK of the app
//               (base + splits), with exported / permission / process /
//               intent-filter actions, a launcher flag, a heuristic ad/analytics
//               tag, and the component's CURRENT state (default / enabled /
//               disabled) as PackageManager reports it.
//   appops      every op this Android version knows, with its current mode.
//
// Data sources (three processes, run concurrently):
//   cmd package path <pkg>      where the APKs are
//   dumpsys package <pkg>       runtime component overrides + app enabled state
//   cmd appops get <pkg>        current op modes
//
// Always exits 0 and prints {"error": "..."} on failure — the caller needs one
// shape to handle, not an exit-code protocol.

#include "appops_state.h"
#include "appops_table.h"
#include "axml_parser.h"
#include "exec_util.h"
#include "logger.h"
#include "package_state.h"
#include "trackers.h"
#include "zip_reader.h"

#include <sys/stat.h>
#if __has_include(<sys/system_properties.h>)
#include <sys/system_properties.h>
#endif
#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

// ── minimal JSON writer ─────────────────────────────────────────────────────

class JsonOut {
public:
    void begin_object() { value_sep(); out_ += '{'; first_.push_back(true); }
    void end_object()   { out_ += '}'; first_.pop_back(); }
    void begin_array()  { value_sep(); out_ += '['; first_.push_back(true); }
    void end_array()    { out_ += ']'; first_.pop_back(); }

    void key(std::string_view k)
    {
        elem_sep();
        quote(k);
        out_ += ':';
        after_key_ = true;
    }

    void str(std::string_view v) { value_sep(); quote(v); }
    void boolean(bool v)         { value_sep(); out_ += v ? "true" : "false"; }
    void number(long long v)     { value_sep(); out_ += std::to_string(v); }

    // Convenience: key + value.
    void kv(std::string_view k, std::string_view v) { key(k); str(v); }
    void kv(std::string_view k, const char* v)      { key(k); str(v); }
    void kv(std::string_view k, bool v)             { key(k); boolean(v); }
    void kv(std::string_view k, long long v)        { key(k); number(v); }

    [[nodiscard]] const std::string& text() const noexcept { return out_; }

private:
    void elem_sep()
    {
        if (!first_.empty()) {
            if (!first_.back()) out_ += ',';
            first_.back() = false;
        }
    }
    void value_sep()
    {
        if (after_key_) { after_key_ = false; return; }   // value directly after "key":
        elem_sep();                                       // array element / top-level
    }

    void quote(std::string_view s)
    {
        out_ += '"';
        for (const char ch : s) {
            const auto c = static_cast<unsigned char>(ch);
            switch (c) {
                case '"':  out_ += "\\\""; break;
                case '\\': out_ += "\\\\"; break;
                case '\n': out_ += "\\n"; break;
                case '\r': out_ += "\\r"; break;
                case '\t': out_ += "\\t"; break;
                default:
                    if (c < 0x20) {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                        out_ += buf;
                    } else {
                        out_ += ch;   // UTF-8 passes through untouched
                    }
            }
        }
        out_ += '"';
    }

    std::string out_;
    std::vector<bool> first_;
    bool after_key_ = false;
};

void emit(const JsonOut& j)
{
    std::puts(j.text().c_str());
}

void emit_error(std::string_view message)
{
    JsonOut j;
    j.begin_object();
    j.kv("error", message);
    j.end_object();
    emit(j);
}

[[nodiscard]]
bool valid_package(std::string_view p) noexcept
{
    return !p.empty() && p.size() <= 255U && p.front() != '.' &&
           std::all_of(p.begin(), p.end(), [](char c) {
               return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '_';
           });
}

// ── data gathering ──────────────────────────────────────────────────────────

[[nodiscard]]
int device_sdk()
{
    int v = 0;
#if __has_include(<sys/system_properties.h>)
    // Bionic: read the property in-process — no fork/exec of `getprop`.
    char value[PROP_VALUE_MAX] = {};
    if (::__system_property_get("ro.build.version.sdk", value) > 0) {
        const std::string_view s(value);
        std::from_chars(s.data(), s.data() + s.size(), v);
    }
#else
    // Host builds (unit tests / CI link check) have no property area.
    const auto r = exec_cmd({"getprop", "ro.build.version.sdk"}, 5);
    if (r.ok()) {
        std::string_view s = r.stdout_str;
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) s.remove_suffix(1U);
        std::from_chars(s.data(), s.data() + s.size(), v);
    }
#endif
    return v > 0 ? v : 99;   // unknown: show every op rather than hide any
}

[[nodiscard]]
std::vector<std::string> parse_apk_paths(std::string_view text)
{
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        auto nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        std::string_view line = text.substr(pos, nl - pos);
        pos = nl + 1U;
        while (!line.empty() && (line.back() == '\r' || std::isspace(static_cast<unsigned char>(line.back())) != 0)) {
            line.remove_suffix(1U);
        }
        if (line.rfind("package:", 0) == 0 && line.size() > 8U) out.emplace_back(line.substr(8U));
    }
    return out;
}

struct Wanted {
    bool components = false;
    bool appops = false;
};

struct Gathered {
    bool installed = false;
    std::size_t apk_count = 0;
    axml::Manifest manifest;                 // merged across APKs
    bool manifest_ok = false;
    pkgstate::Overrides overrides;
    bool state_ok = false;
    std::vector<appops::OpMode> ops;
    bool appops_ok = false;
};

[[nodiscard]]
Gathered gather(const std::string& pkg, Wanted want)
{
    Gathered g;

    // `cmd package path` is the same service `pm` talks to, minus the extra
    // process hop. The three queries are independent, so run them together.
    std::vector<std::vector<std::string>> cmds;
    cmds.push_back({"cmd", "package", "path", pkg});
    const std::size_t i_dump = cmds.size();
    if (want.components) cmds.push_back({"dumpsys", "package", pkg});
    const std::size_t i_ops = cmds.size();
    if (want.appops) cmds.push_back({"cmd", "appops", "get", pkg});

    auto res = exec_batch(cmds, cmds.size(), std::chrono::seconds(20), std::chrono::seconds(30));
    if (res.size() != cmds.size()) {
        return g;
    }

    auto paths = res[0].ok() ? parse_apk_paths(res[0].stdout_str) : std::vector<std::string>{};
    if (paths.empty()) {
        const auto fb = exec_cmd({"pm", "path", pkg}, 10);
        if (fb.ok()) paths = parse_apk_paths(fb.stdout_str);
    }
    if (paths.empty()) {
        return g;                              // not installed (for this user)
    }
    g.installed = true;
    g.apk_count = paths.size();

    if (want.components) {
        std::set<std::pair<int, std::string>> seen;
        for (const auto& path : paths) {
            const auto bytes = zip::extract_entry(path, "AndroidManifest.xml");
            if (!bytes) continue;
            axml::Manifest m = axml::parse_manifest(*bytes);
            if (!m.ok) continue;
            if (!g.manifest_ok) {
                g.manifest.package = m.package;
                g.manifest.target_sdk = m.target_sdk;
                g.manifest_ok = true;
            }
            for (auto& c : m.components) {
                if (seen.emplace(static_cast<int>(c.type), c.name).second) {
                    g.manifest.components.push_back(std::move(c));
                }
            }
        }
        if (res[i_dump].ok()) {
            g.overrides = pkgstate::parse_package_dump(res[i_dump].stdout_str, pkg);
            g.state_ok = g.overrides.found;
        }
    }
    if (want.appops && res[i_ops].ok()) {
        g.ops = appops::parse_appops_get(res[i_ops].stdout_str);
        g.appops_ok = true;   // an empty list is a valid answer ("No operations.")
    }
    return g;
}

// ── output ──────────────────────────────────────────────────────────────────

[[nodiscard]]
const char* type_name(axml::ComponentType t) noexcept
{
    switch (t) {
        case axml::ComponentType::Activity: return "activity";
        case axml::ComponentType::Service:  return "service";
        case axml::ComponentType::Receiver: return "receiver";
        case axml::ComponentType::Provider: return "provider";
    }
    return "activity";
}

void write_components(JsonOut& j, const Gathered& g)
{
    std::vector<const axml::Component*> comps;
    comps.reserve(g.manifest.components.size());
    for (const auto& c : g.manifest.components) comps.push_back(&c);
    std::sort(comps.begin(), comps.end(), [](const axml::Component* a, const axml::Component* b) {
        if (a->type != b->type) return static_cast<int>(a->type) < static_cast<int>(b->type);
        return a->name < b->name;
    });

    j.key("components");
    j.begin_array();
    for (const axml::Component* c : comps) {
        const bool off = g.overrides.disabled.count(c->name) > 0;
        const bool on = g.overrides.enabled.count(c->name) > 0;
        const char* state = off ? "disabled" : on ? "enabled" : "default";

        // Effective state. When nothing overrides it, it is the manifest
        // default — unless that default is a @bool resource we do not resolve,
        // in which case we cannot honestly say.
        const bool known = off || on || !c->enabled_is_resource;
        const bool enabled = off ? false : on ? true : c->enabled;

        j.begin_object();
        j.kv("type", type_name(c->type));
        j.kv("name", c->name);
        j.kv("exported", c->exported);
        j.kv("exported_explicit", c->exported_explicit);
        j.kv("state", state);
        j.kv("enabled", enabled);
        j.kv("enabled_known", known);
        j.kv("launcher", c->launcher);
        if (!c->permission.empty()) j.kv("permission", c->permission);
        if (!c->process.empty())    j.kv("process", c->process);
        if (!c->authorities.empty()) j.kv("authorities", c->authorities);
        if (const auto k = trackers::classify(c->name); k != trackers::Kind::None) {
            j.kv("tracker", trackers::kind_name(k));
        }
        if (!c->actions.empty()) {
            j.key("actions");
            j.begin_array();
            for (const auto& a : c->actions) j.str(a);
            j.end_array();
        }
        j.end_object();
    }
    j.end_array();
}

[[nodiscard]]
std::string humanize_op(std::string_view opstr)
{
    if (opstr.rfind("android:", 0) == 0) opstr.remove_prefix(8U);
    std::string s(opstr);
    for (auto& c : s) if (c == '_') c = ' ';
    if (!s.empty()) s[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
    return s;
}

void write_appops(JsonOut& j, const Gathered& g, int sdk, bool have_package)
{
    std::map<std::string, const appops::OpMode*> modes;
    for (const auto& m : g.ops) modes[m.opstr] = &m;
    std::set<std::string> known;

    const auto write_op = [&](std::string_view opstr, std::string_view label, std::string_view cat) {
        const auto it = modes.find(std::string(opstr));
        j.begin_object();
        j.kv("op", opstr);
        j.kv("label", label);
        j.kv("category", cat);
        if (have_package) {
            j.kv("mode", it != modes.end() ? it->second->mode : std::string("default"));
            j.kv("touched", it != modes.end());
            if (it != modes.end() && it->second->uid_mode) j.kv("uid_mode", true);
        }
        j.end_object();
    };

    j.key("appops");
    j.begin_array();
    for (const auto& op : appops::kKnownOps) {
        if (op.since > sdk) continue;          // this Android does not have the op
        known.insert(std::string(op.opstr));
        write_op(op.opstr, op.label, op.category);
    }
    // Ops this ROM reports that our table has never heard of (OEM or newer
    // Android): still show them — they are exactly the ones nobody else lists.
    for (const auto& m : g.ops) {
        if (known.count(m.opstr) == 0) write_op(m.opstr, humanize_op(m.opstr), "Other");
    }
    j.end_array();
}

int run(const std::string& pkg, Wanted want)
{
    if (!valid_package(pkg)) {
        emit_error("invalid package name");
        return 0;
    }

    Gathered g = gather(pkg, want);
    if (!g.installed) {
        emit_error("package not installed: " + pkg);
        return 0;
    }
    if (want.components && !g.manifest_ok) {
        emit_error("could not read the app's manifest (unreadable or unsupported APK)");
        return 0;
    }

    const int sdk = want.appops ? device_sdk() : 0;

    JsonOut j;
    j.begin_object();
    j.kv("package", pkg);
    j.kv("installed", true);
    j.kv("apks", static_cast<long long>(g.apk_count));
    if (want.components) {
        j.kv("target_sdk", static_cast<long long>(g.manifest.target_sdk));
        j.kv("app_state", g.state_ok ? pkgstate::app_state_name(g.overrides.app_enabled_state) : "unknown");
        write_components(j, g);
    }
    if (want.appops) write_appops(j, g, sdk, true);
    j.key("sources");
    j.begin_object();
    j.kv("manifest", g.manifest_ok);
    j.kv("state", g.state_ok);
    j.kv("appops", g.appops_ok);
    j.end_object();
    j.end_object();
    emit(j);
    return 0;
}

int run_appops_catalog()
{
    JsonOut j;
    j.begin_object();
    write_appops(j, Gathered{}, device_sdk(), false);
    j.end_object();
    emit(j);
    return 0;
}

} // namespace

int main(int argc, char* argv[])
{
    // Everything yay creates (logs, caches, status files) is root-only by default.
    ::umask(077);

    Logger::init("yay_inspect"); // logcat only — this never touches run.log

    if (argc < 2) {
        emit_error("usage: yay_inspect --app <package> | --components <package> | --appops [package]");
        return 0;
    }

    const std::string mode = argv[1];
    const std::string pkg = (argc >= 3) ? argv[2] : "";

    if (mode == "--app" || mode == "--components") {
        if (pkg.empty()) {
            emit_error(mode + " requires a package name");
            return 0;
        }
        return run(pkg, mode == "--app" ? Wanted{true, true} : Wanted{true, false});
    }
    if (mode == "--appops") {
        return pkg.empty() ? run_appops_catalog() : run(pkg, Wanted{false, true});
    }

    emit_error("unknown mode; use --app <package>, --components <package> or --appops [package]");
    return 0;
}
