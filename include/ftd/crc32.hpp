// crc32.hpp — ISO-HDLC CRC32 (polynomial 0xEDB88320, reflected).
//
// Wire-frozen: the integration test suite locks bytes via CRC32("123456789")
// == 0xCBF43926. This implementation is reimplemented from scratch (no zlib)
// for portability and so the wire format does not depend on a third-party lib.
//
// Table initialization uses a thread-safe function-local static.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>

namespace ftd {

class Crc32 {
public:
    static constexpr std::uint32_t init_value = 0;

    // Incremental update. Start with init_value and call as many times as needed.
    [[nodiscard]] static std::uint32_t update(std::uint32_t crc,
                                              std::span<const std::byte> data) noexcept;

    // Convenience: full one-shot CRC over a buffer.
    [[nodiscard]] static std::uint32_t compute(std::span<const std::byte> data) noexcept {
        return update(init_value, data);
    }

    // Compute CRC32 of a file's contents, streaming in 8KB chunks.
    // Returns std::nullopt on I/O failure.
    [[nodiscard]] static std::optional<std::uint32_t> compute_file(
        const std::filesystem::path& path);
};

}  // namespace ftd
