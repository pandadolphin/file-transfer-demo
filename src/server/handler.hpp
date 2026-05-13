// handler.hpp — Per-connection request dispatcher.
//
// One handler instance per client. Lifetime is the worker jthread's lifetime;
// the connected socket is owned via ScopedFd and closed on destruction.

#pragma once

#include "ftd/protocol.hpp"
#include "ftd/socket.hpp"

#include <filesystem>
#include <stop_token>

namespace ftd {

class Handler {
public:
    Handler(ScopedFd client_fd, std::filesystem::path serve_dir) noexcept
        : fd_(std::move(client_fd)), serve_dir_(std::move(serve_dir)) {}

    // Read one request, dispatch to the appropriate transfer handler, return.
    // Cooperative shutdown is honoured before the request and between transfer
    // chunks. Socket receive/send timeouts bound blocking I/O calls.
    void run(std::stop_token stop) noexcept;

private:
    [[nodiscard]] Result<void> handle_file_request(const Message& req,
                                                   std::stop_token stop) noexcept;
    [[nodiscard]] Result<void> handle_delta_request(const Message& req,
                                                    std::stop_token stop) noexcept;

    ScopedFd fd_;
    std::filesystem::path serve_dir_;
};

}  // namespace ftd
