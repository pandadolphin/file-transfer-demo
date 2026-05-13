// client.hpp — fget client logic.
//
// Lifecycle:
//   Client c{host, port};               // resolves + connects (with retry)
//   c.download_file(remote, output);    // full transfer
//   c.download_delta(remote, output);   // delta transfer (Phase 5)
//
// All downloads write to a `<output>.part` file via a PartFile RAII guard
// that unlinks the partial unless commit() is called, then atomic-renames
// to <output>. CRC32 of the downloaded file is verified against the
// server-reported value before commit.
//
// Returns a domain-specific exit status from each operation so the caller
// (main) can decide whether to retry with backoff.

#pragma once

#include "ftd/protocol.hpp"
#include "ftd/result.hpp"
#include "ftd/socket.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace ftd {

inline constexpr int MAX_RETRIES = 5;

// download_file / download_delta return one of:
enum class DownloadStatus {
    Ok,            // success
    ServerBusy,    // server is at capacity — retryable
    Failed,        // non-retryable failure
};

// Resolve host:port via getaddrinfo(AF_UNSPEC) and connect, trying each
// candidate. Returns the connected socket on success.
[[nodiscard]] Result<ScopedFd> connect_to_server(std::string_view host,
                                                 std::uint16_t port) noexcept;

// Download `remote` into `output_path`, verifying CRC32 before atomic rename.
[[nodiscard]] DownloadStatus download_file(int sockfd,
                                           std::string_view remote,
                                           const std::filesystem::path& output_path) noexcept;

// Delta download: send block CRC32s of the existing local file at output_path,
// receive only changed blocks, reconstruct, and atomic-rename.
[[nodiscard]] DownloadStatus download_delta(int sockfd,
                                            std::string_view remote,
                                            const std::filesystem::path& local_path,
                                            const std::filesystem::path& output_path) noexcept;

}  // namespace ftd
