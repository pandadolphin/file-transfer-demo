#include "ftd/crc32.hpp"

#include <array>
#include <cstdint>
#include <fstream>
#include <mutex>

namespace ftd {

namespace {

constexpr std::uint32_t kPolynomialReflected = 0xEDB88320u;

class Table {
public:
    static const Table& instance() noexcept {
        static const Table t;
        return t;
    }

    [[nodiscard]] std::uint32_t operator[](std::size_t i) const noexcept { return entries_[i]; }

private:
    Table() noexcept {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int j = 0; j < 8; ++j) {
                c = (c & 1u) ? (kPolynomialReflected ^ (c >> 1)) : (c >> 1);
            }
            entries_[i] = c;
        }
    }

    std::array<std::uint32_t, 256> entries_{};
};

}  // namespace

std::uint32_t Crc32::update(std::uint32_t crc, std::span<const std::byte> data) noexcept {
    const Table& table = Table::instance();
    crc ^= 0xFFFFFFFFu;
    for (std::byte b : data) {
        const std::uint8_t v = std::to_integer<std::uint8_t>(b);
        crc = table[(crc ^ v) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

std::optional<std::uint32_t> Crc32::compute_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;

    std::array<std::byte, 8192> buf{};
    std::uint32_t crc = init_value;
    while (in) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        const auto n = in.gcount();
        if (n > 0) {
            crc = update(crc, std::span{buf.data(), static_cast<std::size_t>(n)});
        }
    }
    if (in.bad()) return std::nullopt;
    return crc;
}

}  // namespace ftd
