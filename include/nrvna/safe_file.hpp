/*
 * nrvna - Durable Local Inference Primitives
 * Copyright (c) 2025 Sanmathi Bharamgouda
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace nrvna {

// Owns one POSIX file descriptor. The guard closes it on every return path, so
// an allocation failure after open() cannot leak the descriptor.
class FdGuard {
public:
    explicit FdGuard(int fd = -1) noexcept : fd_(fd) {}
    ~FdGuard() { if (fd_ >= 0) (void)::close(fd_); }

    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
    FdGuard(FdGuard&&) = delete;
    FdGuard& operator=(FdGuard&&) = delete;

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }

private:
    int fd_;
};

// Read one bounded regular file. O_NOFOLLOW refuses a symlink and O_NONBLOCK
// stops open() from waiting for a FIFO writer, so a path swapped after submit
// cannot stall a worker. On failure, return false and set error.
inline bool readBoundedRegularFile(const std::filesystem::path& path,
                                   std::uintmax_t maxBytes,
                                   std::vector<unsigned char>& out,
                                   std::string& error) {
    const FdGuard fd(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    if (!fd.valid()) {
        error = "cannot open regular file: " + path.string();
        return false;
    }

    struct stat st {};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        static_cast<std::uintmax_t>(st.st_size) > maxBytes ||
        st.st_size > std::numeric_limits<int>::max()) {
        error = "not a readable regular file within the size limit: " + path.string();
        return false;
    }

    out.resize(static_cast<std::size_t>(st.st_size));
    std::size_t got = 0;
    while (got < out.size()) {
        const ssize_t n = ::read(fd.get(), out.data() + got, out.size() - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += static_cast<std::size_t>(n);
    }
    if (got != out.size()) {
        error = "short read: " + path.string();
        return false;
    }
    return true;
}

} // namespace nrvna
