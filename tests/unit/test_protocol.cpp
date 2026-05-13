#include "ftd/byte_io.hpp"
#include "ftd/protocol.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace {

TEST(Protocol, MessageTypeWireValues) {
    // Lock the on-wire byte values — the Python test suite hard-codes these.
    EXPECT_EQ(static_cast<std::uint8_t>(ftd::MessageType::FileRequest),  0x01u);
    EXPECT_EQ(static_cast<std::uint8_t>(ftd::MessageType::FileMetadata), 0x02u);
    EXPECT_EQ(static_cast<std::uint8_t>(ftd::MessageType::FileData),     0x03u);
    EXPECT_EQ(static_cast<std::uint8_t>(ftd::MessageType::FileComplete), 0x04u);
    EXPECT_EQ(static_cast<std::uint8_t>(ftd::MessageType::Error),        0x05u);
    EXPECT_EQ(static_cast<std::uint8_t>(ftd::MessageType::DeltaRequest), 0x10u);
    EXPECT_EQ(static_cast<std::uint8_t>(ftd::MessageType::DeltaData),    0x11u);
}

TEST(Protocol, DeltaOpWireValues) {
    EXPECT_EQ(static_cast<std::uint8_t>(ftd::DeltaOp::Copy), 0x00u);
    EXPECT_EQ(static_cast<std::uint8_t>(ftd::DeltaOp::Data), 0x01u);
}

TEST(Protocol, WireConstants) {
    EXPECT_EQ(ftd::DELTA_BLOCK_SZ, 4u * 1024u);
    EXPECT_EQ(ftd::CHUNK_SIZE,     32u * 1024u);
    EXPECT_EQ(ftd::MAX_FILENAME,   255u);
    EXPECT_EQ(ftd::DEFAULT_PORT,   8080u);
}

}  // namespace
