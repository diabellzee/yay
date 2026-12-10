// Host-side test for zip_reader's central-directory paths: the single-pread
// bulk path, the per-entry fallback (directory larger than the bulk cap, or an
// EOCD whose cd_size lies), and plain misses. Builds real STORED zips.
//
//   g++ -std=c++20 -I src tests/zip_bulk_test.cpp src/zip_reader.cpp src/logger.cpp -lz -o /tmp/zip_bulk_test

#include "zip_reader.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
namespace {
int g_failed = 0, g_total = 0;
#define CHECK(cond)                                                              \
    do {                                                                         \
        ++g_total;                                                               \
        if (!(cond)) {                                                           \
            ++g_failed;                                                          \
            std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

void le16(std::string& o, uint16_t v) { o.push_back(char(v & 0xff)); o.push_back(char(v >> 8)); }
void le32(std::string& o, uint32_t v) { le16(o, uint16_t(v & 0xffff)); le16(o, uint16_t(v >> 16)); }

struct Entry { std::string name, data; };

// Build a STORED zip. `eocd_cd_size_override` (if != ~0) lies about cd_size.
std::string build_zip(const std::vector<Entry>& entries, uint32_t eocd_cd_size_override = ~0U)
{
    std::string body, cd;
    for (const auto& e : entries) {
        const uint32_t off = uint32_t(body.size());
        le32(body, 0x04034b50); le16(body, 20); le16(body, 0); le16(body, 0);
        le16(body, 0); le16(body, 0); le32(body, 0);
        le32(body, uint32_t(e.data.size())); le32(body, uint32_t(e.data.size()));
        le16(body, uint16_t(e.name.size())); le16(body, 0);
        body += e.name; body += e.data;

        le32(cd, 0x02014b50); le16(cd, 20); le16(cd, 20); le16(cd, 0); le16(cd, 0);
        le16(cd, 0); le16(cd, 0); le32(cd, 0);
        le32(cd, uint32_t(e.data.size())); le32(cd, uint32_t(e.data.size()));
        le16(cd, uint16_t(e.name.size())); le16(cd, 0); le16(cd, 0);
        le16(cd, 0); le16(cd, 0); le32(cd, 0); le32(cd, off);
        cd += e.name;
    }
    std::string z = body;
    const uint32_t cd_off = uint32_t(z.size());
    z += cd;
    le32(z, 0x06054b50); le16(z, 0); le16(z, 0);
    le16(z, uint16_t(entries.size())); le16(z, uint16_t(entries.size()));
    le32(z, eocd_cd_size_override == ~0U ? uint32_t(cd.size()) : eocd_cd_size_override);
    le32(z, cd_off); le16(z, 0);
    return z;
}

std::string write_tmp(const std::string& bytes, const char* tag)
{
    const auto p = (fs::temp_directory_path() / ("yay_zip_" + std::string(tag) + "_" +
                                                 std::to_string(::getpid()) + ".apk")).string();
    std::ofstream(p, std::ios::binary | std::ios::trunc).write(bytes.data(), std::streamsize(bytes.size()));
    return p;
}

void check_finds(const std::vector<Entry>& entries, const char* tag, uint32_t lie = ~0U)
{
    const auto path = write_tmp(build_zip(entries, lie), tag);
    const auto hit = zip::extract_entry(path, "AndroidManifest.xml");
    CHECK(hit.has_value());
    CHECK(hit && *hit == "MANIFEST-BYTES");
    CHECK(!zip::extract_entry(path, "does/not/exist").has_value());
    fs::remove(path);
}
} // namespace

int main()
{
    // 1. Small APK: bulk path.
    check_finds({{"a", "1"}, {"AndroidManifest.xml", "MANIFEST-BYTES"}, {"b", "2"}}, "small");

    // 2. Game-sized: 12k entries, manifest in the middle (bulk path, many records).
    {
        std::vector<Entry> v;
        for (int i = 0; i < 12000; ++i) v.push_back({"assets/file_" + std::to_string(i) + ".bin", "x"});
        v.insert(v.begin() + 6000, {"AndroidManifest.xml", "MANIFEST-BYTES"});
        check_finds(v, "big");
    }

    // 3. Central directory larger than the bulk cap (4 MiB): per-entry fallback.
    {
        std::vector<Entry> v;
        const std::string pad(240, 'p');
        for (int i = 0; i < 20000; ++i) v.push_back({pad + std::to_string(i), ""});
        v.push_back({"AndroidManifest.xml", "MANIFEST-BYTES"});
        const auto z = build_zip(v);
        CHECK(z.size() > 4U * 1024U * 1024U);
        check_finds(v, "huge");
    }

    // 4. EOCD lies about cd_size (far past the file): bulk is refused, the
    //    per-entry path still finds the entry from the real records.
    check_finds({{"a", "1"}, {"AndroidManifest.xml", "MANIFEST-BYTES"}}, "lie_big", 0x7fffff00U);
    // ... and a cd_size of 0 (bulk skipped).
    check_finds({{"a", "1"}, {"AndroidManifest.xml", "MANIFEST-BYTES"}}, "lie_zero", 0U);

    // 5. Truncated central directory: a clean miss, never a crash.
    {
        auto z = build_zip({{"a", "1"}, {"AndroidManifest.xml", "MANIFEST-BYTES"}});
        const auto path = write_tmp(z.substr(0, z.size() - 40), "trunc");
        CHECK(!zip::extract_entry(path, "AndroidManifest.xml").has_value());
        fs::remove(path);
    }

    std::printf("%d checks, %d failed\n", g_total, g_failed);
    return g_failed == 0 ? 0 : 1;
}
