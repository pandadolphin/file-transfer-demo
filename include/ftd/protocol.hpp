// protocol.hpp — Wire protocol constants, types, and framed message I/O.
//
// Frame layout (network byte order throughout):
//   [4B length][1B type][payload ...]
//   length == 1 (type byte) + payload bytes
//
// All multi-byte integers encoded big-endian via explicit byte shifts; never
// via host-endian shortcuts. This file is the canonical wire spec — keep it
// in lockstep with tests/integration/test_integration.py.

#pragma once

#include "ftd/result.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ftd {

// ---------- Protocol constants ----------

inline constexpr std::size_t MAX_FILENAME    = 255;
inline constexpr std::size_t CHUNK_SIZE      = 32 * 1024;        // 32KB transfer chunks
inline constexpr std::size_t DELTA_BLOCK_SZ  = 4 * 1024;         // 4KB delta blocks
inline constexpr std::size_t MAX_MSG_SIZE    = 8 * 1024 * 1024;  // 8MB hard cap
inline constexpr std::uint16_t DEFAULT_PORT  = 8080;

// ---------- Message types ----------

enum class MessageType : std::uint8_t {
    FileRequest   = 0x01,  // C->S: [2B name_len][name]
    FileMetadata  = 0x02,  // S->C: [8B size][4B crc32]
    FileData      = 0x03,  // S->C: [4B offset][2B chunk_len][data]
    FileComplete  = 0x04,  // S->C: [4B final_crc32]
    Error         = 0x05,  // S->C: [2B err_len][string]
    DeltaRequest  = 0x10,  // C->S: [2B name_len][name][4B blk_sz][4B nblks][crc32 x N]
    DeltaData     = 0x11,  // S->C: [4B n_instr][instructions...]
};

enum class DeltaOp : std::uint8_t {
    Copy = 0,  // [1B type][4B block_idx]
    Data = 1,  // [1B type][4B len][bytes]
};

// ---------- In-memory message ----------

struct Message {
    MessageType type{};
    std::vector<std::byte> payload;
};

// ---------- Framed I/O ----------

// Send one framed message. Returns Ok / Io.
[[nodiscard]] Result<void> send_message(int fd,
                                        MessageType type,
                                        std::span<const std::byte> payload) noexcept;

// Convenience: send an MSG_ERROR with a wire-string. Used by the server when
// rejecting a request before the full handler runs.
[[nodiscard]] Result<void> send_error(int fd, std::string_view text) noexcept;

// Receive one framed message. Returns:
//   - Ok with value  : full message
//   - Ok with nullopt: clean EOF before any bytes (peer closed)
//   - PeerClosed     : (folded into nullopt above; never returned as error)
//   - Timeout / Io / Malformed / TooLarge : as described in ErrorCode
[[nodiscard]] Result<std::optional<Message>> recv_message(int fd) noexcept;

}  // namespace ftd
