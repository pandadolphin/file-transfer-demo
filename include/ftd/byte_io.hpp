// byte_io.hpp — Big-endian byte readers / writers over std::span<std::byte>.
//
// The wire protocol uses explicit byte-shift encoding (no host-endian shortcuts)
// so that the C++ build is byte-for-byte compatible with the original C and
// the Python integration suite, which packs frames via struct.pack(">IB", ...).
//
// ByteReader returns Result<T> on underrun so parsing code can short-circuit
// cleanly; ByteWriter terminates on programmer-side overflow because callers
// pre-size destination buffers from protocol constants at the call site.

#pragma once

#include "ftd/result.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <span>

namespace ftd {

class ByteReader {
public:
    explicit ByteReader(std::span<const std::byte> buf) noexcept : buf_(buf) {}

    [[nodiscard]] std::size_t remaining() const noexcept { return buf_.size() - pos_; }
    [[nodiscard]] std::size_t position() const noexcept { return pos_; }
    [[nodiscard]] bool empty() const noexcept { return pos_ == buf_.size(); }

    [[nodiscard]] Result<std::uint8_t> read_u8() noexcept {
        if (remaining() < 1) return err(ErrorCode::Malformed);
        return std::to_integer<std::uint8_t>(buf_[pos_++]);
    }

    [[nodiscard]] Result<std::uint16_t> read_u16_be() noexcept {
        if (remaining() < 2) return err(ErrorCode::Malformed);
        const auto hi = std::to_integer<std::uint16_t>(buf_[pos_]);
        const auto lo = std::to_integer<std::uint16_t>(buf_[pos_ + 1]);
        pos_ += 2;
        return static_cast<std::uint16_t>((hi << 8) | lo);
    }

    [[nodiscard]] Result<std::uint32_t> read_u32_be() noexcept {
        if (remaining() < 4) return err(ErrorCode::Malformed);
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            v = (v << 8) | std::to_integer<std::uint32_t>(buf_[pos_ + static_cast<std::size_t>(i)]);
        }
        pos_ += 4;
        return v;
    }

    [[nodiscard]] Result<std::uint64_t> read_u64_be() noexcept {
        if (remaining() < 8) return err(ErrorCode::Malformed);
        std::uint64_t v = 0;
        for (int i = 0; i < 8; ++i) {
            v = (v << 8) | std::to_integer<std::uint64_t>(buf_[pos_ + static_cast<std::size_t>(i)]);
        }
        pos_ += 8;
        return v;
    }

    [[nodiscard]] Result<std::span<const std::byte>> read_bytes(std::size_t n) noexcept {
        if (remaining() < n) return err(ErrorCode::Malformed);
        auto slice = buf_.subspan(pos_, n);
        pos_ += n;
        return slice;
    }

private:
    std::span<const std::byte> buf_;
    std::size_t pos_{0};
};

class ByteWriter {
public:
    explicit ByteWriter(std::span<std::byte> buf) noexcept : buf_(buf) {}

    [[nodiscard]] std::size_t position() const noexcept { return pos_; }
    [[nodiscard]] std::size_t remaining() const noexcept { return buf_.size() - pos_; }

    void put_u8(std::uint8_t v) noexcept {
        require_space(1);
        buf_[pos_++] = std::byte{v};
    }

    void put_u16_be(std::uint16_t v) noexcept {
        require_space(2);
        buf_[pos_++] = std::byte{static_cast<std::uint8_t>(v >> 8)};
        buf_[pos_++] = std::byte{static_cast<std::uint8_t>(v & 0xFFu)};
    }

    void put_u32_be(std::uint32_t v) noexcept {
        require_space(4);
        buf_[pos_++] = std::byte{static_cast<std::uint8_t>(v >> 24)};
        buf_[pos_++] = std::byte{static_cast<std::uint8_t>(v >> 16)};
        buf_[pos_++] = std::byte{static_cast<std::uint8_t>(v >> 8)};
        buf_[pos_++] = std::byte{static_cast<std::uint8_t>(v & 0xFFu)};
    }

    void put_u64_be(std::uint64_t v) noexcept {
        require_space(8);
        for (int i = 7; i >= 0; --i) {
            buf_[pos_++] = std::byte{static_cast<std::uint8_t>(v >> (i * 8))};
        }
    }

    void put_bytes(std::span<const std::byte> src) noexcept {
        require_space(src.size());
        std::memcpy(buf_.data() + pos_, src.data(), src.size());
        pos_ += src.size();
    }

private:
    void require_space(std::size_t n) const noexcept {
        if (remaining() < n) std::terminate();
    }

    std::span<std::byte> buf_;
    std::size_t pos_{0};
};

}  // namespace ftd
