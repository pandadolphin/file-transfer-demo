#include "ftd/socket.hpp"

#include <cerrno>
#include <unistd.h>

namespace ftd {

void ScopedFd::reset(int fd) noexcept {
    if (fd_ >= 0) {
        // Loop on EINTR to avoid leaking the fd; ignore other errors —
        // there's nothing meaningful to do if close(2) fails on shutdown.
        int rc;
        do {
            rc = ::close(fd_);
        } while (rc == -1 && errno == EINTR);
    }
    fd_ = fd;
}

namespace io {

Result<void> read_exact(int fd, std::span<std::byte> buf) noexcept {
    std::size_t got = 0;
    while (got < buf.size()) {
        const ssize_t n = ::read(fd,
                                 reinterpret_cast<char*>(buf.data()) + got,
                                 buf.size() - got);
        if (n > 0) {
            got += static_cast<std::size_t>(n);
            continue;
        }
        if (n == 0) {
            // Peer closed. If we'd read nothing, the caller wanted a fresh
            // message and got a clean disconnect. If we'd read some bytes,
            // the peer truncated us mid-frame.
            return err(got == 0 ? ErrorCode::PeerClosed : ErrorCode::Malformed);
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return err(ErrorCode::Timeout);
        return err(ErrorCode::Io);
    }
    return ok();
}

Result<void> write_all(int fd, std::span<const std::byte> buf) noexcept {
    std::size_t sent = 0;
    while (sent < buf.size()) {
        const ssize_t n = ::write(fd,
                                  reinterpret_cast<const char*>(buf.data()) + sent,
                                  buf.size() - sent);
        if (n > 0) {
            sent += static_cast<std::size_t>(n);
            continue;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return err(ErrorCode::Timeout);
        return err(ErrorCode::Io);
    }
    return ok();
}

}  // namespace io

// Wire-string mapping for ErrorCode. The exact strings matter: test_12 watches
// for "server busy, try again later" and the client retry path looks for the
// substring "server busy".
std::string_view to_wire_string(ErrorCode ec) noexcept {
    switch (ec) {
        case ErrorCode::Ok:           return "ok";
        case ErrorCode::PeerClosed:   return "peer closed";
        case ErrorCode::Timeout:      return "timeout";
        case ErrorCode::Io:           return "io error";
        case ErrorCode::Malformed:    return "malformed request";
        case ErrorCode::TooLarge:     return "message too large";
        case ErrorCode::BadFilename:  return "invalid filename";
        case ErrorCode::NotFound:     return "file not found";
        case ErrorCode::ServerBusy:   return "server busy, try again later";
        case ErrorCode::Unexpected:   return "unexpected error";
    }
    return "unknown error";
}

}  // namespace ftd
