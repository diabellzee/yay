#include "axml_parser.h"
#include "logger.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

namespace axml {

namespace {

// ─── AXML chunk types (ResourceTypes.h in AOSP frameworks/base) ─────────
constexpr uint16_t kResStringPoolType        = 0x0001;
constexpr uint16_t kResXmlType                = 0x0003;
constexpr uint16_t kResXmlStartElementType    = 0x0102;
constexpr uint16_t kResXmlEndElementType      = 0x0103;

// Compiled attribute value type tags (Res_value::dataType).
constexpr uint8_t kTypeReference  = 0x01;
constexpr uint8_t kTypeAttribute  = 0x02;
constexpr uint8_t kTypeString     = 0x03;
constexpr uint8_t kTypeIntDec     = 0x10;
constexpr uint8_t kTypeIntHex     = 0x11;
constexpr uint8_t kTypeIntBoolean = 0x12;

constexpr std::string_view kAndroidNs = "http://schemas.android.com/apk/res/android";
constexpr size_t kMaxActions = 12;
constexpr size_t kMaxCategories = 8;

#pragma pack(push, 1)
struct ChunkHeader {
    uint16_t type;
    uint16_t header_size;
    uint32_t size;
};

struct StringPoolHeader {
    uint32_t string_count;
    uint32_t style_count;
    uint32_t flags;
    uint32_t strings_start;
    uint32_t styles_start;
};

struct XmlNodeHeader {
    uint32_t line_number;
    uint32_t comment;
};

// ResXMLTree_attrExt. NOTE: attributeStart is a uint16 — declaring it uint32
// shifts every following field by two bytes, which made attribute_count read
// as 0 for EVERY element, so no attribute (not even android:name) was ever
// parsed and the component list was always empty.
struct XmlStartElement {
    uint32_t ns;
    uint32_t name;
    uint16_t attribute_start;  // offset from the start of this struct to the first attribute (0x14)
    uint16_t attribute_size;   // stride between attributes (0x14)
    uint16_t attribute_count;
    uint16_t id_index;
    uint16_t class_index;
    uint16_t style_index;
};

struct XmlAttribute {
    uint32_t ns;
    uint32_t name;
    uint32_t raw_value; // string pool index, or 0xffffffff if not a literal
    uint16_t value_size;
    uint8_t  value_res0;
    uint8_t  value_data_type;
    uint32_t value_data;
};
#pragma pack(pop)

constexpr uint32_t kNoValue = 0xffffffffU;
constexpr uint32_t kFlagUtf8 = 1U << 8;

// ─── Small cursor over the manifest bytes — bounds-checked, never throws;
// every read returns false (via the `ok` output) on overrun so callers can
// bail cleanly instead of reading out of bounds. ─────────────────────────
class Cursor {
public:
    explicit Cursor(std::string_view data) noexcept : data_(data) {}

    [[nodiscard]] size_t pos() const noexcept { return pos_; }
    [[nodiscard]] size_t size() const noexcept { return data_.size(); }
    void seek(size_t p) noexcept { pos_ = p; }

    template <typename T>
    [[nodiscard]] bool read(T* out) noexcept
    {
        if (pos_ + sizeof(T) > data_.size()) return false;
        std::memcpy(out, data_.data() + pos_, sizeof(T));
        pos_ += sizeof(T);
        return true;
    }

    [[nodiscard]] bool skip(size_t n) noexcept
    {
        if (pos_ + n > data_.size()) return false;
        pos_ += n;
        return true;
    }

    [[nodiscard]] const uint8_t* ptr_at(size_t off) const noexcept
    {
        if (off > data_.size()) return nullptr;
        return reinterpret_cast<const uint8_t*>(data_.data()) + off;
    }

    [[nodiscard]] size_t remaining_from(size_t off) const noexcept
    {
        return off <= data_.size() ? data_.size() - off : 0;
    }

private:
    std::string_view data_;
    size_t pos_ = 0;
};

[[nodiscard]]
std::optional<std::vector<std::string>> parse_string_pool(
    Cursor& cur, size_t chunk_start, const ChunkHeader& header) noexcept
{
    StringPoolHeader sph{};
    if (!cur.read(&sph)) return std::nullopt;

    const bool utf8 = (sph.flags & kFlagUtf8) != 0;
    if (sph.style_count != 0) {
        // Styled strings never appear in manifest string pools in
        // practice (styling is a resources.arsc / layout-string concept).
        // If we ever see one, something is unusual enough to bail rather
        // than guess at layout.
        Logger::warn("axml: styled string pool unsupported");
        return std::nullopt;
    }

    // The offsets table must fit inside this chunk. string_count comes straight
    // from the file: trusting it let a damaged or hostile manifest request a
    // multi-gigabyte allocation, and this function is noexcept, so that was a
    // std::terminate instead of a clean "unreadable".
    const size_t chunk_end_pos = chunk_start + header.size;
    if (cur.pos() > chunk_end_pos ||
        static_cast<size_t>(sph.string_count) > (chunk_end_pos - cur.pos()) / sizeof(uint32_t)) {
        Logger::warn("axml: string pool larger than its chunk");
        return std::nullopt;
    }

    std::vector<uint32_t> offsets(sph.string_count);
    for (auto& off : offsets) {
        if (!cur.read(&off)) return std::nullopt;
    }

    const size_t strings_base = chunk_start + sph.strings_start;

    std::vector<std::string> strings;
    strings.reserve(sph.string_count);

    for (uint32_t rel_off : offsets) {
        size_t abs_off = strings_base + rel_off;
        const uint8_t* p = cur.ptr_at(abs_off);
        if (!p) return std::nullopt;
        size_t avail = cur.remaining_from(abs_off);

        if (utf8) {
            // UTF-8 pool: one length byte (or two if high bit set) for
            // the UTF-16 length, then the same again for the UTF-8 byte
            // length, then that many bytes.
            if (avail < 1) return std::nullopt;
            size_t i = 0;
            auto read_len = [&](size_t& idx) -> std::optional<size_t> {
                if (idx >= avail) return std::nullopt;
                size_t len = p[idx++];
                if (len & 0x80) {
                    if (idx >= avail) return std::nullopt;
                    len = ((len & 0x7f) << 8) | p[idx++];
                }
                return len;
            };
            auto utf16_len = read_len(i);
            if (!utf16_len) return std::nullopt;
            auto utf8_len = read_len(i);
            if (!utf8_len) return std::nullopt;
            if (i + *utf8_len > avail) return std::nullopt;
            strings.emplace_back(reinterpret_cast<const char*>(p + i), *utf8_len);
        } else {
            // UTF-16LE pool: one length unit (or two if high bit set),
            // in UTF-16 code units, then that many 16-bit units.
            if (avail < 2) return std::nullopt;
            uint16_t lo;
            std::memcpy(&lo, p, 2);
            size_t idx = 2;
            size_t len = lo;
            if (len & 0x8000) {
                if (avail < 4) return std::nullopt;
                uint16_t hi;
                std::memcpy(&hi, p + 2, 2);
                len = ((static_cast<size_t>(lo) & 0x7fff) << 16) | hi;
                idx = 4;
            }
            if (len > (avail - idx) / 2) return std::nullopt;   // no len*2 overflow on 32-bit

            // Naive UTF-16LE -> UTF-8 (manifest strings are always plain
            // ASCII/BMP identifiers and short human text — no need for a
            // general Unicode library for surrogate pairs beyond this).
            std::string out;
            out.reserve(len);
            for (size_t u = 0; u < len; ++u) {
                uint16_t code;
                std::memcpy(&code, p + idx + u * 2, 2);
                if (code < 0x80) {
                    out.push_back(static_cast<char>(code));
                } else if (code < 0x800) {
                    out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                } else {
                    out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                }
            }
            strings.push_back(std::move(out));
        }
    }

    cur.seek(chunk_start + header.size);
    return strings;
}

[[nodiscard]]
bool is_component_tag(std::string_view tag, ComponentType* out) noexcept
{
    if (tag == "activity" || tag == "activity-alias") { *out = ComponentType::Activity; return true; }
    if (tag == "service")   { *out = ComponentType::Service;  return true; }
    if (tag == "receiver")  { *out = ComponentType::Receiver; return true; }
    if (tag == "provider")  { *out = ComponentType::Provider; return true; }
    return false;
}

// Resolves a manifest android:name value against the package, matching
// PackageManager's own resolution: a name starting with "." is appended to the
// package; a name with no "." at all is also treated as relative.
[[nodiscard]]
std::string resolve_component_name(std::string_view pkg, std::string_view name)
{
    if (name.empty()) return {};
    if (name.front() == '.') return std::string(pkg) + std::string(name);
    if (name.find('.') == std::string_view::npos) return std::string(pkg) + "." + std::string(name);
    return std::string(name);
}

void add_unique(std::vector<std::string>& v, std::string value, size_t cap)
{
    if (value.empty() || v.size() >= cap) return;
    if (std::find(v.begin(), v.end(), value) == v.end()) v.push_back(std::move(value));
}

// One decoded attribute: which attribute, and its value in every form we need.
struct Attr {
    std::string name;
    bool android_ns = false;     // in the android: namespace
    bool is_reference = false;   // @bool/..., ?attr/... — real value lives in resources.arsc
    std::optional<std::string> str;
    std::optional<bool> boolean;
    std::optional<int64_t> integer;
};

[[nodiscard]]
Attr decode_attr(const XmlAttribute& a, const std::vector<std::string>& strings)
{
    Attr out;
    if (a.name < strings.size()) out.name = strings[a.name];
    out.android_ns = a.ns != kNoValue && a.ns < strings.size() && strings[a.ns] == kAndroidNs;

    switch (a.value_data_type) {
        case kTypeReference:
        case kTypeAttribute:
            out.is_reference = true;
            return out;
        case kTypeString:
            if (a.value_data < strings.size()) out.str = strings[a.value_data];
            break;
        case kTypeIntBoolean:
            out.boolean = a.value_data != 0;
            break;
        case kTypeIntDec:
        case kTypeIntHex:
            out.integer = static_cast<int32_t>(a.value_data);
            break;
        default:
            break;
    }
    // Un-typed (aapt1) manifests keep the literal text in raw_value.
    if (!out.str && a.raw_value != kNoValue && a.raw_value < strings.size()) {
        out.str = strings[a.raw_value];
        if (!out.boolean) {
            if (*out.str == "true") out.boolean = true;
            else if (*out.str == "false") out.boolean = false;
        }
    }
    return out;
}

} // namespace

Manifest parse_manifest(std::string_view axml_bytes) noexcept
{
    Manifest manifest;
    try {
        Cursor cur(axml_bytes);

        ChunkHeader root{};
        if (!cur.read(&root) || root.type != kResXmlType) {
            Logger::warn("axml: not a binary XML file (bad root chunk)");
            return manifest;
        }

        std::vector<std::string> strings;
        int depth = 0;
        int application_depth = -1;   // depth of <application>, -1 = not seen
        int min_sdk = 0;
        int target_sdk = 0;

        // The component being read; it is only COMPLETE at its end tag,
        // because its <intent-filter> children come after its own attributes.
        std::optional<Component> comp;
        int comp_depth = -1;
        int filter_depth = -1;        // depth of the current <intent-filter>, -1 = none
        bool filter_main = false;
        bool filter_launcher = false;

        const size_t limit = std::min<size_t>(root.size, axml_bytes.size());
        while (cur.pos() + sizeof(ChunkHeader) <= limit) {
            const size_t chunk_start = cur.pos();
            ChunkHeader ch{};
            if (!cur.read(&ch)) break;
            if (ch.size < sizeof(ChunkHeader)) break;
            const size_t chunk_end = chunk_start + ch.size;
            if (chunk_end > axml_bytes.size()) break;

            if (ch.type == kResStringPoolType) {
                cur.seek(chunk_start + sizeof(ChunkHeader));
                auto pool = parse_string_pool(cur, chunk_start, ch);
                if (!pool) return manifest;
                strings = std::move(*pool);
            } else if (ch.type == kResXmlStartElementType) {
                XmlNodeHeader node{};
                const size_t ext_pos = cur.pos() + sizeof(node);
                if (!cur.read(&node)) break;
                XmlStartElement el{};
                if (!cur.read(&el)) break;
                ++depth;
                if (el.name >= strings.size()) { cur.seek(chunk_end); continue; }
                const std::string& tag = strings[el.name];

                // Attributes live at ext + attribute_start, `attribute_size` apart.
                std::vector<Attr> attrs;
                const size_t stride = std::max<size_t>(el.attribute_size, sizeof(XmlAttribute));
                const size_t first = ext_pos + el.attribute_start;
                attrs.reserve(el.attribute_count);
                for (uint16_t i = 0; i < el.attribute_count; ++i) {
                    const size_t at = first + static_cast<size_t>(i) * stride;
                    if (at + sizeof(XmlAttribute) > chunk_end) break;
                    Cursor ac(axml_bytes);
                    ac.seek(at);
                    XmlAttribute xa{};
                    if (!ac.read(&xa)) break;
                    attrs.push_back(decode_attr(xa, strings));
                }
                const auto find = [&](std::string_view n, bool need_android = true) -> const Attr* {
                    for (const auto& a : attrs) {
                        if (a.name == n && (!need_android || a.android_ns)) return &a;
                    }
                    return nullptr;
                };

                if (tag == "manifest" && depth == 1) {
                    if (const Attr* a = find("package", false); a && a->str) manifest.package = *a->str;
                } else if (tag == "uses-sdk") {
                    if (const Attr* a = find("minSdkVersion"); a && a->integer) min_sdk = static_cast<int>(*a->integer);
                    if (const Attr* a = find("targetSdkVersion")) {
                        if (a->integer) target_sdk = static_cast<int>(*a->integer);
                        else if (a->str) target_sdk = 99;   // a preview codename ("S", "Tiramisu"): newer than any cut-off we use
                    }
                } else if (tag == "application" && application_depth < 0) {
                    application_depth = depth;
                } else if (application_depth >= 0 && !comp && depth == application_depth + 1) {
                    ComponentType type{};
                    if (is_component_tag(tag, &type)) {
                        Component c;
                        c.type = type;
                        if (const Attr* a = find("name"); a && a->str) c.name = resolve_component_name(manifest.package, *a->str);
                        if (const Attr* a = find("exported")) {
                            if (a->boolean) { c.exported = *a->boolean; c.exported_explicit = true; }
                        }
                        if (const Attr* a = find("enabled")) {
                            if (a->boolean) c.enabled = *a->boolean;
                            else if (a->is_reference) c.enabled_is_resource = true;
                        }
                        if (const Attr* a = find("permission"); a && a->str) c.permission = *a->str;
                        if (const Attr* a = find("process"); a && a->str) c.process = *a->str;
                        if (const Attr* a = find("authorities"); a && a->str) c.authorities = *a->str;
                        comp = std::move(c);
                        comp_depth = depth;
                    }
                } else if (comp && tag == "intent-filter" && depth == comp_depth + 1) {
                    comp->has_intent_filter = true;
                    filter_depth = depth;
                    filter_main = false;
                    filter_launcher = false;
                } else if (comp && filter_depth >= 0 && depth == filter_depth + 1) {
                    if (const Attr* a = find("name"); a && a->str) {
                        if (tag == "action") {
                            add_unique(comp->actions, *a->str, kMaxActions);
                            if (*a->str == "android.intent.action.MAIN") filter_main = true;
                        } else if (tag == "category") {
                            add_unique(comp->categories, *a->str, kMaxCategories);
                            if (*a->str == "android.intent.category.LAUNCHER" ||
                                *a->str == "android.intent.category.LEANBACK_LAUNCHER") {
                                filter_launcher = true;
                            }
                        }
                    }
                }
            } else if (ch.type == kResXmlEndElementType) {
                if (filter_depth >= 0 && depth == filter_depth) {
                    if (comp && filter_main && filter_launcher) comp->launcher = true;
                    filter_depth = -1;
                }
                if (comp && depth == comp_depth) {
                    // Finalize: an unset android:exported is NOT "false". By platform
                    // rules it defaults to true for activities/services/receivers that
                    // declare an intent filter, and for providers on targetSdk < 17.
                    if (!comp->exported_explicit) {
                        // Providers are resolved after the loop, once <uses-sdk> is known.
                        comp->exported = comp->type != ComponentType::Provider && comp->has_intent_filter;
                    }
                    manifest.components.push_back(std::move(*comp));
                    comp.reset();
                    comp_depth = -1;
                }
                --depth;
            }

            cur.seek(chunk_end);
        }

        // Missing <uses-sdk>/targetSdkVersion means the platform default of 1;
        // only minSdkVersion given means target == min.
        manifest.target_sdk = target_sdk > 0 ? target_sdk : (min_sdk > 0 ? min_sdk : 1);
        for (auto& c : manifest.components) {
            if (c.type == ComponentType::Provider && !c.exported_explicit) {
                c.exported = manifest.target_sdk < 17;
            }
        }
        manifest.ok = !strings.empty();
    } catch (...) {
        manifest.components.clear();
        manifest.ok = false;
    }
    return manifest;
}

std::vector<Component> parse_manifest_components(std::string_view axml_bytes) noexcept
{
    return parse_manifest(axml_bytes).components;
}

} // namespace axml
