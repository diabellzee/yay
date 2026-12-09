#pragma once

// Small POSIX helpers shared by every yay binary (header-only, no state).
// One copy of the RAII fd / DIR wrappers instead of one per translation unit.

#include <cerrno>
#include <cstddef>
#include <dirent.h>
#include <fcntl.h>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace sysutil {

class FileDescriptor {
public:
    explicit FileDescriptor(int fd = -1) noexcept
        : fd_(fd)
    {
    }

    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;

    FileDescriptor(FileDescriptor&& other) noexcept
        : fd_(other.release())
    {
    }

    FileDescriptor& operator=(FileDescriptor&& other) noexcept
    {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    ~FileDescriptor() noexcept
    {
        reset();
    }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

    [[nodiscard]] int release() noexcept
    {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }

    void reset(int fd = -1) noexcept
    {
        if (fd_ >= 0) {
            while (::close(fd_) < 0 && errno == EINTR) {
            }
        }
        fd_ = fd;
    }

private:
    int fd_;
};

class DirHandle {
public:
    explicit DirHandle(DIR* dir = nullptr) noexcept
        : dir_(dir)
    {
    }

    DirHandle(const DirHandle&) = delete;
    DirHandle& operator=(const DirHandle&) = delete;

    DirHandle(DirHandle&& other) noexcept
        : dir_(other.release())
    {
    }

    DirHandle& operator=(DirHandle&& other) noexcept
    {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    ~DirHandle() noexcept
    {
        reset();
    }

    [[nodiscard]] DIR* get() const noexcept { return dir_; }
    [[nodiscard]] bool valid() const noexcept { return dir_ != nullptr; }

    [[nodiscard]] DIR* release() noexcept
    {
        DIR* d = dir_;
        dir_ = nullptr;
        return d;
    }

    void reset(DIR* dir = nullptr) noexcept
    {
        if (dir_ != nullptr) {
            ::closedir(dir_);
        }
        dir_ = dir;
    }

private:
    DIR* dir_;
};

[[nodiscard]]
inline bool write_all(int fd, std::string_view value) noexcept
{
    const auto* data = value.data();
    size_t remaining = value.size();

    while (remaining > 0U) {
        const auto written = ::write(fd, data, remaining);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (written == 0) {
            return false;
        }

        const auto written_size = static_cast<size_t>(written);
        data += written_size;
        remaining -= written_size;
    }

    return true;
}

// Whole-file read for small files (procfs/sysfs/config). nullopt when the file
// cannot be opened or read; content beyond `max_bytes` is dropped.
[[nodiscard]]
inline std::optional<std::string> read_file(const std::string& path,
                                            size_t max_bytes = 1U << 20U) noexcept
{
    try {
        FileDescriptor fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
        if (!fd.valid()) {
            return std::nullopt;
        }

        std::string out;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd.get(), buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return std::nullopt;
            }
            if (n == 0) {
                break;
            }
            const auto got = static_cast<size_t>(n);
            if (out.size() + got > max_bytes) {
                out.append(buf, max_bytes - out.size());
                break;
            }
            out.append(buf, got);
        }
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

// Create/truncate `path` and write `content` (no fsync, no rename — for
// disposable runtime files). True on success.
[[nodiscard]]
inline bool write_file(const std::string& path, std::string_view content,
                       mode_t mode = 0600) noexcept
{
    FileDescriptor fd(::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode));
    return fd.valid() && write_all(fd.get(), content);
}

} // namespace sysutil
