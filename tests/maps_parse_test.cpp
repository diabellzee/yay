// Host-side test for media_fix/binder.cpp's maps parsing.
//
// `reference_lookup` below is the ORIGINAL fgets+sscanf implementation (kept
// verbatim as the oracle); the new streaming parser must agree with it on every
// input, and must also survive buffer-boundary splits.
//
//   g++ -std=c++20 -I src/media_fix tests/maps_parse_test.cpp src/media_fix/binder.cpp -o /tmp/maps_parse_test

#include "binder.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>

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

// ── oracle: the original implementation, reading from a FILE* ──────────────
bool reference_lookup(FILE* maps, const char* library_name, ino_t* inode, dev_t* device) {
    constexpr size_t kMapsLineCapacity = 1024;
    constexpr char kDeletedSuffix[] = " (deleted)";
    char line[kMapsLineCapacity] = {};
    char permissions[8] = {};

    while (fgets(line, sizeof(line), maps) != nullptr) {
        unsigned int device_major = 0;
        unsigned int device_minor = 0;
        unsigned long parsed_inode = 0;
        int path_offset = 0;

        const int matched = sscanf(line, "%*s %7s %*s %x:%x %lu %n",
                                   permissions, &device_major, &device_minor,
                                   &parsed_inode, &path_offset);
        if (matched != 4 || path_offset <= 0 || permissions[2] != 'x' ||
            parsed_inode == 0) {
            continue;
        }

        char* path = line + path_offset;
        while (*path == ' ' || *path == '\t') ++path;
        if (*path == '\0' || *path == '\n' || *path == '[') continue;

        char* newline = strchr(path, '\n');
        if (newline != nullptr) *newline = '\0';

        const size_t path_length = strlen(path);
        constexpr size_t deleted_suffix_length = sizeof(kDeletedSuffix) - 1;
        if (path_length >= deleted_suffix_length &&
            memcmp(path + path_length - deleted_suffix_length, kDeletedSuffix,
                   deleted_suffix_length) == 0) {
            path[path_length - deleted_suffix_length] = '\0';
        }

        const char* base_name = strrchr(path, '/');
        base_name = base_name == nullptr ? path : base_name + 1;
        if (strcmp(base_name, library_name) != 0) continue;

        *inode = static_cast<ino_t>(parsed_inode);
        *device = makedev(device_major, device_minor);
        return true;
    }
    return false;
}

struct Hit { bool found; ino_t inode; dev_t dev; };

Hit ref(const std::string& text, const char* lib) {
    Hit h{false, 0, 0};
    FILE* f = fmemopen(const_cast<char*>(text.data()), text.size(), "r");
    h.found = reference_lookup(f, lib, &h.inode, &h.dev);
    fclose(f);
    return h;
}
Hit text_hit(const std::string& text, const char* lib) {
    Hit h{false, 0, 0};
    h.found = findMappingInText(text.data(), text.size(), lib, &h.inode, &h.dev);
    return h;
}
Hit fd_hit(const std::string& text, const char* lib) {
    char path[] = "/tmp/yay_maps_XXXXXX";
    const int fd = mkstemp(path);
    if (fd >= 0) {
        size_t off = 0;
        while (off < text.size()) {
            const ssize_t w = write(fd, text.data() + off, text.size() - off);
            if (w <= 0) break;
            off += static_cast<size_t>(w);
        }
        lseek(fd, 0, SEEK_SET);
    }
    Hit h{false, 0, 0};
    h.found = findMappingInFd(fd, lib, &h.inode, &h.dev);
    close(fd);
    unlink(path);
    return h;
}
bool same(const Hit& a, const Hit& b) {
    return a.found == b.found && (!a.found || (a.inode == b.inode && a.dev == b.dev));
}
void agree(const std::string& text, const char* lib) {
    const Hit r = ref(text, lib);
    CHECK(same(r, text_hit(text, lib)));
    CHECK(same(r, fd_hit(text, lib)));
}

std::string filler(int i) {
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "7%09x000-7%09x000 %s 00000000 fd:0%d %d  /system/lib64/libfiller%d.so\n",
                  i, i + 1, (i % 4 == 0) ? "r-xp" : (i % 4 == 1) ? "r--p" : (i % 4 == 2) ? "rw-p" : "---p",
                  i % 7, 1000 + i, i);
    return buf;
}

void test_cases()
{
    const std::string bin =
        "7a00000000-7a00020000 r-xp 00000000 fd:05 1234  /system/lib64/libbinder.so\n";

    // Plain hit, and the exact values.
    {
        Hit h = text_hit(bin, "libbinder.so");
        CHECK(h.found && h.inode == 1234 && h.dev == makedev(0xfd, 0x05));
    }
    agree(bin, "libbinder.so");
    agree(bin, "libbinder.so.1");
    agree(bin, "binder.so");
    agree(bin, "libbinde");
    agree(bin, "");
    // Non-executable mapping of the same library does not count; the later r-x one does.
    agree("7a0-7a1 r--p 00000000 fd:05 1234  /system/lib64/libbinder.so\n" + bin, "libbinder.so");
    agree("7a0-7a1 r--p 00000000 fd:05 1234  /system/lib64/libbinder.so\n", "libbinder.so");
    // inode 0, anonymous, [vdso], [anon:...], empty path.
    agree("7a0-7a1 r-xp 00000000 00:00 0  /system/lib64/libbinder.so\n", "libbinder.so");
    agree("7a0-7a1 r-xp 00000000 00:00 0\n", "libbinder.so");
    agree("7a0-7a1 r-xp 00000000 00:00 0                [vdso]\n", "vdso");
    agree("7a0-7a1 r-xp 00000000 fd:05 99  [anon:libbinder.so]\n", "libbinder.so");
    agree("7a0-7a1 r-xp 00000000 fd:05 99  \n", "libbinder.so");
    // " (deleted)" suffix, paths with spaces, tabs between fields, upper-case hex.
    agree("7a0-7a1 r-xp 00000000 FD:0A 77  /data/app/x y/libbinder.so (deleted)\n", "libbinder.so");
    agree("7a0-7a1 r-xp 00000000 fd:05 77  /data/app/my lib/libbinder.so\n", "libbinder.so");
    agree("7a0-7a1 r-xp 00000000 fd:05 77  /data/app/my lib/libbinder.so\n", "lib");
    agree("7a0-7a1\tr-xp\t00000000\tfd:05\t77\t/system/lib64/libbinder.so\n", "libbinder.so");
    // Big device numbers / inodes.
    agree("7a0-7a1 r-xp 00000000 103:1f 4294967297  /apex/a/lib64/libbinder.so\n", "libbinder.so");
    // Malformed lines are skipped, scanning continues to the good one.
    agree("garbage\n\n   \n7a0-7a1 r-xp 00000000 zz:05 7  /x/libbinder.so\n" + bin, "libbinder.so");
    agree("7a0-7a1 r-xp 00000000 fd05 7  /x/libbinder.so\n" + bin, "libbinder.so");
    // Deliberate difference from the oracle: sscanf("%lu") accepted "-7" and the
    // junk tail of "7x"; the kernel never prints either, and the new parser
    // rejects them (skips the line) instead of guessing.
    for (const char* bad : {"7x", "-7", "+7", "0x7"}) {
        const std::string text = std::string("7a0-7a1 r-xp 00000000 fd:05 ") + bad +
                                 "  /x/libbinder.so\n" + bin;
        for (const Hit& h : {text_hit(text, "libbinder.so"), fd_hit(text, "libbinder.so")}) {
            CHECK(h.found && h.inode == 1234);   // the good line below it wins
        }
    }
    // No trailing newline on the last line.
    agree(bin.substr(0, bin.size() - 1), "libbinder.so");
    // CRLF-free sanity: bare base name (no directory).
    agree("7a0-7a1 r-xp 00000000 fd:05 7  libbinder.so\n", "libbinder.so");
    // Path that merely contains the name in a directory component.
    agree("7a0-7a1 r-xp 00000000 fd:05 7  /x/libbinder.so/other.so\n", "libbinder.so");
    // Null / empty arguments are rejected by every entry point.
    ino_t i; dev_t d;
    CHECK(!findMappingInText(nullptr, 0, "x", &i, &d));
    CHECK(!findMappingInText("a", 1, nullptr, &i, &d));
    CHECK(!findMappingInText("a", 1, "", &i, &d));
    CHECK(!getMapping(nullptr, &i, &d));
    CHECK(!getMapping("", &i, &d));
    CHECK(!findMappingInFd(-1, "x", &i, &d));
}

// The target line is moved across thousands of positions so it straddles the
// 32 KiB read boundary (and its carry-over) in the streaming reader.
void test_buffer_boundaries()
{
    const std::string target = "7a00000000-7a00020000 r-xp 00000000 fd:05 4242  /system/lib64/libbinder.so\n";
    std::string head;
    int n = 0;
    while (head.size() < 30000) head += filler(n++);

    for (int extra = 0; extra < 220; ++extra) {
        std::string text = head;
        for (int k = 0; k < extra; ++k) text += filler(n + k);
        text += target;
        text += filler(9000);
        const Hit h = fd_hit(text, "libbinder.so");
        CHECK(h.found && h.inode == 4242);
        CHECK(same(ref(text, "libbinder.so"), h));
        // ... and as the very last line without a newline
        std::string tail = head;
        for (int k = 0; k < extra; ++k) tail += filler(n + k);
        tail += target.substr(0, target.size() - 1);
        CHECK(fd_hit(tail, "libbinder.so").found);
    }
    // Absent: must terminate and report not-found on a large file.
    std::string big;
    for (int i = 0; i < 3000; ++i) big += filler(i);
    CHECK(!fd_hit(big, "libbinder.so").found);
    // A single absurdly long line (no newline for > buffer size) must not hang.
    CHECK(!fd_hit(std::string(100000, 'x'), "libbinder.so").found);
    CHECK(fd_hit(std::string(100000, 'x') + "\n" + target, "libbinder.so").found);
}

void test_real_maps()
{
    // Compare against the oracle on this process's actual maps, for every
    // library it has loaded.
    FILE* f = fopen("/proc/self/maps", "re");
    if (!f) return;
    std::string text;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    fclose(f);

    int libs = 0;
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = nl == std::string::npos ? text.size() : nl + 1;
        const size_t slash = line.rfind('/');
        if (slash == std::string::npos) continue;
        std::string name = line.substr(slash + 1);
        const size_t del = name.find(" (deleted)");
        if (del != std::string::npos) name.erase(del);
        if (name.empty()) continue;
        agree(text, name.c_str());
        ++libs;
    }
    CHECK(libs > 3);

    ino_t i = 0; dev_t d = 0;
    CHECK(getMapping("libc.so.6", &i, &d) || getMapping("libc.so", &i, &d));
    CHECK(i != 0);
}

void benchmark()
{
    // 3000 maps lines (typical SystemUI), library not present -> full scan.
    std::string text;
    for (int i = 0; i < 3000; ++i) text += filler(i);
    using C = std::chrono::steady_clock;
    const int rounds = 200;
    volatile int sink = 0;

    auto t0 = C::now();
    for (int r = 0; r < rounds; ++r) sink = sink + ref(text, "libbinder.so").found;
    const double old_us = std::chrono::duration<double, std::micro>(C::now() - t0).count() / rounds;

    t0 = C::now();
    for (int r = 0; r < rounds; ++r) sink = sink + text_hit(text, "libbinder.so").found;
    const double new_us = std::chrono::duration<double, std::micro>(C::now() - t0).count() / rounds;

    std::printf("parse 3000 lines: old(sscanf)=%.0f us  new=%.0f us  (%.1fx faster)\n",
                old_us, new_us, old_us / new_us);
    (void)sink;
}
} // namespace

int main()
{
    test_cases();
    test_buffer_boundaries();
    test_real_maps();
    benchmark();
    std::printf("%d checks, %d failed\n", g_total, g_failed);
    return g_failed == 0 ? 0 : 1;
}
