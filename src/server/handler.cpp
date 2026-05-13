#include "handler.hpp"

#include "ftd/byte_io.hpp"
#include "ftd/crc32.hpp"
#include "ftd/filename.hpp"
#include "ftd/log.hpp"
#include "ftd/protocol.hpp"
#include "ftd/socket.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ftd {

namespace {

// Parse [2B name_len][name] from the start of a request payload and validate.
// On success, returns the filename and the byte offset where the next field
// would begin (== 2 + name_len).
struct ParsedFilename {
    std::string name;
    std::size_t next_offset;
};

[[nodiscard]] Result<ParsedFilename> parse_filename(int fd, ByteReader& reader) noexcept {
    auto len = reader.read_u16_be();
    if (!len) {
        (void)send_error(fd, "malformed request: missing name length");
        return err(ErrorCode::Malformed);
    }
    if (*len == 0 || *len > MAX_FILENAME || reader.remaining() < *len) {
        (void)send_error(fd, "malformed request: bad name length");
        return err(ErrorCode::Malformed);
    }
    auto bytes = reader.read_bytes(*len);
    if (!bytes) {
        (void)send_error(fd, "malformed request: short payload");
        return err(ErrorCode::Malformed);
    }
    std::string name(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    if (!is_valid_filename(name)) {
        log::warn("rejecting invalid filename: '{}'", name);
        (void)send_error(fd, to_wire_string(ErrorCode::BadFilename));
        return err(ErrorCode::BadFilename);
    }
    return ParsedFilename{std::move(name), reader.position()};
}

}  // namespace

void Handler::run(std::stop_token stop) noexcept {
    if (stop.stop_requested()) return;

    auto msg = recv_message(fd_.get());
    if (!msg) {
        log::debug("recv failed: {}", to_wire_string(msg.error()));
        return;
    }
    if (!msg.value().has_value()) {
        // Clean disconnect before any frame — happens routinely (test_13 etc).
        return;
    }
    const Message& req = msg.value().value();

    Result<void> r = ok();
    switch (req.type) {
        case MessageType::FileRequest:
            r = handle_file_request(req, stop);
            break;
        case MessageType::DeltaRequest:
            r = handle_delta_request(req, stop);
            break;
        default:
            log::warn("unknown message type 0x{:02x}", static_cast<unsigned>(req.type));
            (void)send_error(fd_.get(), "unknown request type");
            break;
    }
    if (!r) {
        log::debug("request handler returned error: {}", to_wire_string(r.error()));
    }
}

Result<void> Handler::handle_file_request(const Message& req, std::stop_token stop) noexcept {
    ByteReader reader{std::span<const std::byte>{req.payload}};
    auto parsed = parse_filename(fd_.get(), reader);
    if (!parsed) return err(parsed.error());
    if (!reader.empty()) {
        (void)send_error(fd_.get(), "malformed request: trailing payload");
        return err(ErrorCode::Malformed);
    }

    const auto path = serve_dir_ / parsed->name;
    log::info("file request: '{}'", parsed->name);

    std::ifstream fin(path, std::ios::binary);
    if (!fin) {
        log::warn("file not found: '{}'", path.string());
        (void)send_error(fd_.get(), to_wire_string(ErrorCode::NotFound));
        return err(ErrorCode::NotFound);
    }

    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
        (void)send_error(fd_.get(), "cannot stat file");
        return err(ErrorCode::Io);
    }
    if (size > std::numeric_limits<std::uint32_t>::max()) {
        (void)send_error(fd_.get(), "file too large for protocol");
        return err(ErrorCode::TooLarge);
    }
    const auto file_crc = Crc32::compute_file(path);
    if (!file_crc) {
        (void)send_error(fd_.get(), "cannot read file");
        return err(ErrorCode::Io);
    }

    // Send FILE_METADATA: [8B size][4B crc32].
    {
        std::array<std::byte, 12> meta{};
        ByteWriter w{meta};
        w.put_u64_be(size);
        w.put_u32_be(*file_crc);
        if (auto r = send_message(fd_.get(), MessageType::FileMetadata, meta); !r) {
            return r;
        }
    }

    log::info("sending '{}' ({} bytes, crc32=0x{:08x})", parsed->name, size, *file_crc);

    // Send file in chunks. Payload layout: [4B offset][2B chunk_len][data].
    std::vector<std::byte> chunk_buf(6 + CHUNK_SIZE);
    std::uint32_t offset = 0;
    while (offset < size) {
        if (stop.stop_requested()) return ok();
        const auto to_read = std::min<std::size_t>(CHUNK_SIZE, size - offset);
        fin.read(reinterpret_cast<char*>(chunk_buf.data() + 6),
                 static_cast<std::streamsize>(to_read));
        const auto n = static_cast<std::size_t>(fin.gcount());
        if (n == 0) {
            if (fin.bad()) {
                log::error("read error on '{}'", path.string());
                (void)send_error(fd_.get(), "file read error");
                return err(ErrorCode::Io);
            }
            break;
        }

        ByteWriter w{std::span<std::byte>{chunk_buf}.subspan(0, 6)};
        w.put_u32_be(offset);
        w.put_u16_be(static_cast<std::uint16_t>(n));

        const std::span<const std::byte> payload{chunk_buf.data(), 6 + n};
        if (auto r = send_message(fd_.get(), MessageType::FileData, payload); !r) {
            return r;
        }
        offset += static_cast<std::uint32_t>(n);
    }

    // Send FILE_COMPLETE: [4B final_crc32].
    {
        std::array<std::byte, 4> tail{};
        ByteWriter w{tail};
        w.put_u32_be(*file_crc);
        if (auto r = send_message(fd_.get(), MessageType::FileComplete, tail); !r) {
            return r;
        }
    }

    log::info("transfer complete: '{}'", parsed->name);
    return ok();
}

Result<void> Handler::handle_delta_request(const Message& req, std::stop_token stop) noexcept {
    // Delta request payload:
    //   [2B name_len][name][4B block_size][4B num_blocks][4B crc32 * N]
    ByteReader reader{std::span<const std::byte>{req.payload}};
    auto parsed = parse_filename(fd_.get(), reader);
    if (!parsed) return err(parsed.error());

    auto block_size_r = reader.read_u32_be();
    auto num_blocks_r = reader.read_u32_be();
    if (!block_size_r || !num_blocks_r) {
        (void)send_error(fd_.get(), "malformed delta request");
        return err(ErrorCode::Malformed);
    }

    // Lock the wire block size: clients reconstruct using DELTA_BLOCK_SZ, so a
    // different value would silently produce corrupt output. test_11 sends
    // 65536 and expects a clean MSG_ERROR.
    if (*block_size_r != DELTA_BLOCK_SZ) {
        (void)send_error(fd_.get(), "unsupported block size");
        return err(ErrorCode::Malformed);
    }

    const auto path = serve_dir_ / parsed->name;
    log::info("delta request: '{}'", parsed->name);

    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        log::warn("file not found: '{}'", path.string());
        (void)send_error(fd_.get(), to_wire_string(ErrorCode::NotFound));
        return err(ErrorCode::NotFound);
    }
    const auto file_size = std::filesystem::file_size(path, ec);
    if (ec) {
        (void)send_error(fd_.get(), "cannot stat file");
        return err(ErrorCode::Io);
    }

    // Reject implausible block counts. Bounded by file_size / block_size to
    // foreclose payload-length integer overflow and oversize allocation.
    const auto max_blocks =
        static_cast<std::uint64_t>((file_size + DELTA_BLOCK_SZ - 1) / DELTA_BLOCK_SZ);
    if (max_blocks > std::numeric_limits<std::uint32_t>::max()) {
        (void)send_error(fd_.get(), "file too large for delta transfer");
        return err(ErrorCode::TooLarge);
    }
    if (*num_blocks_r > max_blocks) {
        (void)send_error(fd_.get(), "invalid block count");
        return err(ErrorCode::Malformed);
    }
    if (reader.remaining() != static_cast<std::size_t>(*num_blocks_r) * 4u) {
        (void)send_error(fd_.get(), "missing checksums in delta request");
        return err(ErrorCode::Malformed);
    }

    std::vector<std::uint32_t> client_crcs;
    client_crcs.reserve(*num_blocks_r);
    for (std::uint32_t i = 0; i < *num_blocks_r; ++i) {
        auto v = reader.read_u32_be();
        if (!v) return err(ErrorCode::Malformed);
        client_crcs.push_back(*v);
    }

    const auto file_crc = Crc32::compute_file(path);
    if (!file_crc) {
        (void)send_error(fd_.get(), "cannot read file");
        return err(ErrorCode::Io);
    }

    // Worst case: every block is DATA — 4B header + N*(1B op + 4B len + block).
    const auto server_blocks =
        static_cast<std::uint32_t>((file_size + DELTA_BLOCK_SZ - 1) / DELTA_BLOCK_SZ);
    const std::size_t delta_cap = 4 + static_cast<std::size_t>(server_blocks) *
                                          (5u + DELTA_BLOCK_SZ);
    if (delta_cap > MAX_MSG_SIZE) {
        (void)send_error(fd_.get(), "file too large for delta transfer");
        return err(ErrorCode::TooLarge);
    }

    std::vector<std::byte> delta_buf;
    delta_buf.reserve(delta_cap);
    delta_buf.resize(4);  // reserve 4 bytes for the instruction count

    std::ifstream fin(path, std::ios::binary);
    if (!fin) {
        (void)send_error(fd_.get(), "cannot read file");
        return err(ErrorCode::Io);
    }
    std::array<std::byte, DELTA_BLOCK_SZ> block{};
    std::uint32_t n_instr = 0;
    std::size_t data_only = 0;

    for (std::uint32_t i = 0; i < server_blocks; ++i) {
        if (stop.stop_requested()) return ok();
        const auto remaining = file_size - static_cast<std::uint64_t>(i) * DELTA_BLOCK_SZ;
        const auto to_read = static_cast<std::size_t>(std::min<std::uint64_t>(
            DELTA_BLOCK_SZ, remaining));
        fin.read(reinterpret_cast<char*>(block.data()),
                 static_cast<std::streamsize>(to_read));
        const auto n = static_cast<std::size_t>(fin.gcount());
        if (n == 0) break;

        const auto server_crc = Crc32::compute({block.data(), n});
        const bool match = (i < client_crcs.size() && server_crc == client_crcs[i]);
        ++n_instr;

        if (match) {
            // COPY: [1B op=0][4B block_idx]
            delta_buf.push_back(std::byte{static_cast<std::uint8_t>(DeltaOp::Copy)});
            const std::size_t at = delta_buf.size();
            delta_buf.resize(at + 4);
            ByteWriter w{std::span<std::byte>{delta_buf}.subspan(at, 4)};
            w.put_u32_be(i);
        } else {
            // DATA: [1B op=1][4B len][bytes]
            delta_buf.push_back(std::byte{static_cast<std::uint8_t>(DeltaOp::Data)});
            const std::size_t at = delta_buf.size();
            delta_buf.resize(at + 4 + n);
            ByteWriter w{std::span<std::byte>{delta_buf}.subspan(at, 4)};
            w.put_u32_be(static_cast<std::uint32_t>(n));
            std::memcpy(delta_buf.data() + at + 4, block.data(), n);
            data_only += n;
        }
    }

    // Patch the instruction-count header at offset 0.
    {
        ByteWriter w{std::span<std::byte>{delta_buf}.subspan(0, 4)};
        w.put_u32_be(n_instr);
    }

    const double saving = file_size > 0
        ? (1.0 - static_cast<double>(data_only) / static_cast<double>(file_size)) * 100.0
        : 0.0;
    log::info("delta: {} instructions, {} bytes new data (file: {} bytes, saving {:.0f}%)",
              n_instr, data_only, file_size, saving);

    // Send FILE_METADATA: [8B size][4B crc32]
    {
        std::array<std::byte, 12> meta{};
        ByteWriter w{meta};
        w.put_u64_be(file_size);
        w.put_u32_be(*file_crc);
        if (auto r = send_message(fd_.get(), MessageType::FileMetadata, meta); !r) {
            return r;
        }
    }

    // Send DELTA_DATA
    if (auto r = send_message(fd_.get(), MessageType::DeltaData, delta_buf); !r) {
        return r;
    }

    // Send FILE_COMPLETE: [4B crc32]
    {
        std::array<std::byte, 4> tail{};
        ByteWriter w{tail};
        w.put_u32_be(*file_crc);
        if (auto r = send_message(fd_.get(), MessageType::FileComplete, tail); !r) {
            return r;
        }
    }

    log::info("delta transfer complete: '{}'", parsed->name);
    return ok();
}

}  // namespace ftd
