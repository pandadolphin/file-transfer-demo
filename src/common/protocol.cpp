#include "ftd/protocol.hpp"

#include "ftd/byte_io.hpp"
#include "ftd/result.hpp"
#include "ftd/socket.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ftd {

namespace {

constexpr std::size_t kFrameHeaderSize = 5;  // 4B length + 1B type

}  // namespace

Result<void> send_message(int fd, MessageType type,
                          std::span<const std::byte> payload) noexcept {
    if (payload.size() + 1 > MAX_MSG_SIZE) {
        return err(ErrorCode::TooLarge);
    }

    // Build header on the stack; payload is written directly from the caller's
    // buffer to avoid a copy.
    std::array<std::byte, kFrameHeaderSize> header{};
    {
        ByteWriter w{std::span<std::byte>{header}};
        w.put_u32_be(static_cast<std::uint32_t>(payload.size() + 1));
        w.put_u8(static_cast<std::uint8_t>(type));
    }

    if (auto r = io::write_all(fd, header); !r) return r;
    if (!payload.empty()) {
        if (auto r = io::write_all(fd, payload); !r) return r;
    }
    return ok();
}

Result<void> send_error(int fd, std::string_view text) noexcept {
    const auto len = static_cast<std::uint16_t>(text.size());
    std::vector<std::byte> payload(2 + text.size());
    ByteWriter w{std::span<std::byte>{payload}};
    w.put_u16_be(len);
    w.put_bytes(std::span{reinterpret_cast<const std::byte*>(text.data()), text.size()});
    return send_message(fd, MessageType::Error, payload);
}

Result<std::optional<Message>> recv_message(int fd) noexcept {
    // Read the 5-byte frame header first.
    std::array<std::byte, kFrameHeaderSize> header{};
    if (auto r = io::read_exact(fd, std::span<std::byte>{header}); !r) {
        if (r.error() == ErrorCode::PeerClosed) {
            return std::optional<Message>{};  // clean EOF
        }
        return err(r.error());
    }

    ByteReader rd{std::span<const std::byte>{header}};
    const auto length_r = rd.read_u32_be();
    if (!length_r) return err(ErrorCode::Malformed);
    const auto type_r = rd.read_u8();
    if (!type_r) return err(ErrorCode::Malformed);

    const std::uint32_t length = length_r.value();
    if (length < 1 || length > MAX_MSG_SIZE) {
        return err(ErrorCode::TooLarge);
    }

    Message msg{};
    msg.type = static_cast<MessageType>(type_r.value());
    const std::size_t payload_len = length - 1;
    msg.payload.resize(payload_len);

    if (payload_len > 0) {
        if (auto r = io::read_exact(fd, std::span<std::byte>{msg.payload}); !r) {
            // A truncation here is not a clean EOF — the frame promised more
            // bytes than the peer delivered.
            return err(r.error() == ErrorCode::PeerClosed ? ErrorCode::Malformed
                                                          : r.error());
        }
    }
    return std::optional<Message>{std::move(msg)};
}

}  // namespace ftd
