#include "binder.hpp"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace {

constexpr char kDeletedSuffix[] = " (deleted)";

// read() chunk, plus headroom so a line split across two reads can be carried
// over intact (a maps line is at most PATH_MAX + ~100 bytes).
constexpr size_t kReadChunk = 32 * 1024;
constexpr size_t kBufferCapacity = kReadChunk + 8 * 1024;

inline const char* skipBlanks(const char* p, const char* end) {
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    return p;
}

inline const char* skipField(const char* p, const char* end) {
    while (p < end && *p != ' ' && *p != '\t') ++p;
    return p;
}

// Parse [p, end) as hexadecimal; the number must be non-empty and end at `end`.
inline bool parseHex(const char* p, const char* end, unsigned int* out) {
    if (p == end) return false;
    unsigned long value = 0;
    for (; p < end; ++p) {
        unsigned int digit;
        const char c = *p;
        if (c >= '0' && c <= '9') digit = static_cast<unsigned int>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<unsigned int>(c - 'a') + 10U;
        else if (c >= 'A' && c <= 'F') digit = static_cast<unsigned int>(c - 'A') + 10U;
        else return false;
        value = (value << 4) | digit;
        if (value > 0xffffffffUL) return false;
    }
    *out = static_cast<unsigned int>(value);
    return true;
}

inline bool parseDec(const char* p, const char* end, unsigned long* out) {
    if (p == end) return false;
    unsigned long value = 0;
    for (; p < end; ++p) {
        if (*p < '0' || *p > '9') return false;
        const unsigned long digit = static_cast<unsigned long>(*p - '0');
        if (value > (~0UL - digit) / 10UL) return false;
        value = value * 10UL + digit;
    }
    *out = value;
    return true;
}

// One maps line ("start-end perms offset dev inode   path"), without the
// trailing newline. The cheap checks come first and the numeric fields are
// only parsed for the single line that actually names the library, so a
// non-matching line costs a few pointer walks.
bool matchLine(const char* line, size_t length, const char* name, size_t name_length,
               ino_t* inode, dev_t* device) {
    const char* p = line;
    const char* const end = line + length;

    p = skipBlanks(skipField(p, end), end);              // address range
    const char* const perms = p;
    p = skipField(p, end);
    if (static_cast<size_t>(p - perms) < 3 || perms[2] != 'x') return false;

    p = skipBlanks(skipField(skipBlanks(p, end), end), end);   // offset
    const char* const dev_begin = p;
    const char* const dev_end = skipField(p, end);       // major:minor
    p = skipBlanks(dev_end, end);
    const char* const ino_begin = p;
    const char* const ino_end = skipField(p, end);       // inode
    p = skipBlanks(ino_end, end);

    if (p == end || *p == '[') return false;             // anonymous / [vdso] etc.

    size_t path_length = static_cast<size_t>(end - p);
    constexpr size_t deleted_length = sizeof(kDeletedSuffix) - 1;
    if (path_length >= deleted_length &&
        memcmp(p + path_length - deleted_length, kDeletedSuffix, deleted_length) == 0) {
        path_length -= deleted_length;
    }

    const char* base = p;
    for (const char* q = p; q < p + path_length; ++q) {
        if (*q == '/') base = q + 1;
    }
    if (static_cast<size_t>(p + path_length - base) != name_length ||
        memcmp(base, name, name_length) != 0) {
        return false;
    }

    const char* colon = dev_begin;
    while (colon < dev_end && *colon != ':') ++colon;
    unsigned int major = 0;
    unsigned int minor = 0;
    unsigned long parsed_inode = 0;
    if (colon == dev_end || !parseHex(dev_begin, colon, &major) ||
        !parseHex(colon + 1, dev_end, &minor) ||
        !parseDec(ino_begin, ino_end, &parsed_inode) || parsed_inode == 0) {
        return false;
    }

    *inode = static_cast<ino_t>(parsed_inode);
    *device = makedev(major, minor);
    return true;
}

}  // namespace

bool findMappingInText(const char* text, size_t length, const char* library_name,
                       ino_t* inode, dev_t* device) {
    if (text == nullptr || library_name == nullptr || inode == nullptr ||
        device == nullptr || library_name[0] == '\0') {
        return false;
    }
    const size_t name_length = strlen(library_name);

    size_t start = 0;
    while (start < length) {
        const void* newline = memchr(text + start, '\n', length - start);
        const size_t line_end = newline != nullptr
            ? static_cast<size_t>(static_cast<const char*>(newline) - text)
            : length;
        if (matchLine(text + start, line_end - start, library_name, name_length,
                      inode, device)) {
            return true;
        }
        start = line_end + 1;
    }
    return false;
}

bool findMappingInFd(int fd, const char* library_name, ino_t* inode, dev_t* device) {
    if (fd < 0 || library_name == nullptr || inode == nullptr || device == nullptr ||
        library_name[0] == '\0') {
        return false;
    }
    const size_t name_length = strlen(library_name);

    char buffer[kBufferCapacity];
    size_t filled = 0;
    bool found = false;

    for (;;) {
        // A full buffer without a newline is a corrupt/oversized line: drop it
        // rather than ask read() for zero bytes (which would look like EOF).
        if (filled >= kBufferCapacity) filled = 0;

        const ssize_t got = read(fd, buffer + filled, kBufferCapacity - filled);
        if (got < 0) {
            if (errno == EINTR) continue;
            break;
        }
        const bool eof = got == 0;
        filled += static_cast<size_t>(got);

        size_t start = 0;
        while (start < filled) {
            const void* newline = memchr(buffer + start, '\n', filled - start);
            if (newline == nullptr) break;
            const size_t line_end =
                static_cast<size_t>(static_cast<const char*>(newline) - buffer);
            if (matchLine(buffer + start, line_end - start, library_name, name_length,
                          inode, device)) {
                found = true;
                break;
            }
            start = line_end + 1;
        }
        if (found) break;

        if (eof) {
            // Last line without a trailing newline.
            if (start < filled &&
                matchLine(buffer + start, filled - start, library_name, name_length,
                          inode, device)) {
                found = true;
            }
            break;
        }

        // Carry the incomplete tail to the front for the next read().
        const size_t remain = filled - start;
        if (remain > 0 && start > 0) memmove(buffer, buffer + start, remain);
        filled = remain;
    }

    return found;
}

bool getMapping(const char* library_name, ino_t* inode, dev_t* device) {
    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool found = findMappingInFd(fd, library_name, inode, device);
    close(fd);
    return found;
}
