#include "ftd/crc32.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace {

std::span<const std::byte> as_bytes(std::string_view s) {
    return {reinterpret_cast<const std::byte*>(s.data()), s.size()};
}

TEST(Crc32, KnownVectorCheckString) {
    // Canonical CRC32 test vector: "123456789" -> 0xCBF43926 (ISO-HDLC).
    // This pins the wire-format polynomial; do not change.
    EXPECT_EQ(ftd::Crc32::compute(as_bytes("123456789")), 0xCBF43926u);
}

TEST(Crc32, EmptyInput) {
    EXPECT_EQ(ftd::Crc32::compute(std::span<const std::byte>{}), 0u);
}

TEST(Crc32, IncrementalMatchesOneShot) {
    constexpr std::string_view full = "The quick brown fox jumps over the lazy dog";
    const auto one_shot = ftd::Crc32::compute(as_bytes(full));

    std::uint32_t crc = ftd::Crc32::init_value;
    crc = ftd::Crc32::update(crc, as_bytes(full.substr(0, 10)));
    crc = ftd::Crc32::update(crc, as_bytes(full.substr(10, 5)));
    crc = ftd::Crc32::update(crc, as_bytes(full.substr(15)));
    EXPECT_EQ(crc, one_shot);
}

}  // namespace
