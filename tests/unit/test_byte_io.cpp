#include "ftd/byte_io.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace {

TEST(ByteIo, RoundTripBigEndianU32) {
    std::array<std::byte, 4> buf{};
    ftd::ByteWriter w{buf};
    w.put_u32_be(0xDEADBEEFu);

    ftd::ByteReader r{std::span<const std::byte>{buf}};
    auto v = r.read_u32_be();
    ASSERT_TRUE(v);
    EXPECT_EQ(v.value(), 0xDEADBEEFu);
}

TEST(ByteIo, BigEndianLayoutMatchesPythonStructPack) {
    // Equivalent to Python: struct.pack(">IH", 0x01020304, 0x0506)
    std::array<std::byte, 6> buf{};
    ftd::ByteWriter w{buf};
    w.put_u32_be(0x01020304u);
    w.put_u16_be(0x0506u);
    EXPECT_EQ(std::to_integer<std::uint8_t>(buf[0]), 0x01u);
    EXPECT_EQ(std::to_integer<std::uint8_t>(buf[1]), 0x02u);
    EXPECT_EQ(std::to_integer<std::uint8_t>(buf[2]), 0x03u);
    EXPECT_EQ(std::to_integer<std::uint8_t>(buf[3]), 0x04u);
    EXPECT_EQ(std::to_integer<std::uint8_t>(buf[4]), 0x05u);
    EXPECT_EQ(std::to_integer<std::uint8_t>(buf[5]), 0x06u);
}

TEST(ByteIo, ReaderUnderrunYieldsMalformed) {
    const std::array<std::byte, 3> buf{};  // 3 bytes — too short for u32
    ftd::ByteReader r{std::span<const std::byte>{buf}};
    auto v = r.read_u32_be();
    ASSERT_FALSE(v);
    EXPECT_EQ(v.error(), ftd::ErrorCode::Malformed);
}

TEST(ByteIo, ReadBytesAdvancesPosition) {
    const std::array<std::byte, 5> buf{
        std::byte{0xAA}, std::byte{0xBB}, std::byte{0xCC}, std::byte{0xDD}, std::byte{0xEE}};
    ftd::ByteReader r{std::span<const std::byte>{buf}};
    auto slice = r.read_bytes(3);
    ASSERT_TRUE(slice);
    EXPECT_EQ(slice.value().size(), 3u);
    EXPECT_EQ(r.remaining(), 2u);
    EXPECT_EQ(std::to_integer<std::uint8_t>(slice.value()[0]), 0xAAu);
}

}  // namespace
