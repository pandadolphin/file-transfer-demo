// socket.hpp — RAII file descriptor + EINTR-safe POSIX read/write helpers.
//
// ScopedFd is a move-only wrapper around an int fd, closing on destruction.
// io::read_exact / write_all wrap the loop-until-done-handling-EINTR pattern
// so it appears exactly once in the codebase.

#pragma once

#include "ftd/result.hpp"

#include <cstddef>
#include <span>
#include <utility>

namespace ftd {

class ScopedFd {
public:
    ScopedFd() noexcept = default;
    explicit ScopedFd(int fd) noexcept : fd_(fd) {}

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    ScopedFd(ScopedFd&& other) noexcept : fd_(other.release()) {}
    ScopedFd& operator=(ScopedFd&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    ~ScopedFd() noexcept { reset(); }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    explicit operator bool() const noexcept { return valid(); }

    [[nodiscard]] int release() noexcept {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }

    void reset(int fd = -1) noexcept;

private:
    int fd_{-1};
};

namespace io {

// Read exactly buf.size() bytes from fd into buf. Returns:
//   - Ok            : all bytes read
//   - PeerClosed    : connection closed cleanly with zero bytes read
//   - Malformed     : partial read followed by EOF (peer truncated mid-message)
//   - Timeout       : SO_RCVTIMEO fired (EWOULDBLOCK / EAGAIN)
//   - Io            : other errno (EBADF, ECONNRESET, ...)
[[nodiscard]] Result<void> read_exact(int fd, std::span<std::byte> buf) noexcept;

// Write all bytes in buf to fd, retrying on EINTR.
[[nodiscard]] Result<void> write_all(int fd, std::span<const std::byte> buf) noexcept;

}  // namespace io

}  // namespace ftd
