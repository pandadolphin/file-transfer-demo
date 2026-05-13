#include "client.hpp"

#include "ftd/byte_io.hpp"
#include "ftd/crc32.hpp"
#include "ftd/log.hpp"
#include "ftd/protocol.hpp"
#include "ftd/result.hpp"
#include "ftd/socket.hpp"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <netdb.h>
#include <netinet/in.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace ftd {

namespace {

constexpr std::size_t kMetadataPayloadSize = 12;
constexpr std::size_t kFileDataHeaderSize = 6;
constexpr std::size_t kCompletePayloadSize = 4;

struct AddrInfoDeleter {
    void operator()(addrinfo* p) const noexcept {
        if (p) ::freeaddrinfo(p);
    }
};
using AddrInfoPtr = std::unique_ptr<addrinfo, AddrInfoDeleter>;

// RAII wrapper around the .part download file. Opens the file on construction;
// commit() turns the guard into a "keep on disk" state — without it, the
// destructor unlinks the partial. This makes "torn write on failure leaves
// no .part file" (integration test_10) the default behaviour, not the
// exception path.
class PartFile {
public:
    PartFile(std::filesystem::path final_path)
        : final_path_(std::move(final_path)),
          part_path_(final_path_.string() + ".part"),
          out_(part_path_, std::ios::binary | std::ios::trunc) {}

    ~PartFile() {
        if (out_.is_open()) out_.close();
        if (!committed_) {
            std::error_code ec;
            std::filesystem::remove(part_path_, ec);
        }
    }

    PartFile(const PartFile&) = delete;
    PartFile& operator=(const PartFile&) = delete;
    PartFile(PartFile&&) = delete;
    PartFile& operator=(PartFile&&) = delete;

    [[nodiscard]] bool is_open() const noexcept { return out_.is_open(); }
    [[nodiscard]] const std::filesystem::path& part_path() const noexcept { return part_path_; }
    [[nodiscard]] const std::filesystem::path& final_path() const noexcept { return final_path_; }

    [[nodiscard]] bool write(std::span<const std::byte> bytes) {
        out_.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
        return out_.good();
    }

    // Flush + close so the bytes are durable on disk before the caller
    // verifies CRC32 by re-reading the file.
    void close() noexcept { out_.close(); }

    [[nodiscard]] bool commit() {
        if (out_.is_open()) out_.close();
        std::error_code ec;
        std::filesystem::rename(part_path_, final_path_, ec);
        if (ec) {
            log::error("rename '{}' -> '{}': {}", part_path_.string(),
                       final_path_.string(), ec.message());
            return false;
        }
        committed_ = true;
        return true;
    }

private:
    std::filesystem::path final_path_;
    std::filesystem::path part_path_;
    std::ofstream out_;
    bool committed_{false};
};

// If the message is MSG_ERROR, log it and return either ServerBusy (when the
// payload contains "server busy") or Failed. Otherwise returns Ok.
[[nodiscard]] DownloadStatus check_error_frame(const Message& msg) noexcept {
    if (msg.type != MessageType::Error) return DownloadStatus::Ok;

    ByteReader r{std::span<const std::byte>{msg.payload}};
    auto elen = r.read_u16_be();
    std::string text;
    if (elen && *elen > 0) {
        auto bytes = r.read_bytes(*elen);
        if (bytes) {
            text.assign(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        }
    }
    log::error("server error: {}", text.empty() ? "(no detail)" : text);
    if (text.find("server busy") != std::string::npos) {
        return DownloadStatus::ServerBusy;
    }
    return DownloadStatus::Failed;
}

[[nodiscard]] Result<Message> recv_one(int fd) noexcept {
    auto r = recv_message(fd);
    if (!r) return err(r.error());
    if (!r->has_value()) return err(ErrorCode::PeerClosed);
    return std::move(**r);
}

[[nodiscard]] bool has_protocol_filename_length(std::string_view filename) noexcept {
    return !filename.empty() && filename.size() <= MAX_FILENAME;
}

[[nodiscard]] std::vector<std::byte> build_file_request(std::string_view filename) {
    const auto name_len = static_cast<std::uint16_t>(filename.size());
    std::vector<std::byte> buf(2u + filename.size());
    ByteWriter w{buf};
    w.put_u16_be(name_len);
    w.put_bytes({reinterpret_cast<const std::byte*>(filename.data()), filename.size()});
    return buf;
}

}  // namespace

Result<ScopedFd> connect_to_server(std::string_view host, std::uint16_t port) noexcept {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    const std::string port_str = std::to_string(port);
    const std::string host_str{host};
    addrinfo* raw = nullptr;
    const int rc = ::getaddrinfo(host_str.c_str(), port_str.c_str(), &hints, &raw);
    if (rc != 0) {
        log::error("getaddrinfo({}): {}", host_str, ::gai_strerror(rc));
        return err(ErrorCode::Io);
    }
    AddrInfoPtr res{raw};

    for (const addrinfo* rp = res.get(); rp != nullptr; rp = rp->ai_next) {
        ScopedFd fd{::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol)};
        if (!fd) continue;
        if (::connect(fd.get(), rp->ai_addr, rp->ai_addrlen) == 0) {
            log::info("connected to {}:{}", host_str, port);
            return fd;
        }
    }
    log::error("cannot connect to {}:{}: {}", host_str, port, std::strerror(errno));
    return err(ErrorCode::Io);
}

DownloadStatus download_file(int sockfd, std::string_view remote,
                             const std::filesystem::path& output_path) noexcept {
    if (!has_protocol_filename_length(remote)) {
        log::error("invalid remote filename length: {}", remote.size());
        return DownloadStatus::Failed;
    }

    // Send FILE_REQUEST.
    const auto request_payload = build_file_request(remote);
    if (auto r = send_message(sockfd, MessageType::FileRequest, request_payload); !r) {
        // The server may have queued an error before our send completed (e.g.
        // "busy" at capacity). Try to read it so we can distinguish retryable
        // failures from fatal ones.
        auto maybe_err = recv_one(sockfd);
        if (maybe_err) {
            return check_error_frame(*maybe_err);
        }
        return DownloadStatus::Failed;
    }

    // Receive FILE_METADATA (or an error frame).
    auto meta_msg = recv_one(sockfd);
    if (!meta_msg) return DownloadStatus::Failed;
    if (auto st = check_error_frame(*meta_msg); st != DownloadStatus::Ok) return st;
    if (meta_msg->type != MessageType::FileMetadata ||
        meta_msg->payload.size() != kMetadataPayloadSize) {
        log::error("expected FILE_METADATA, got type 0x{:02x}",
                   static_cast<unsigned>(meta_msg->type));
        return DownloadStatus::Failed;
    }

    ByteReader meta{std::span<const std::byte>{meta_msg->payload}};
    const auto size = meta.read_u64_be();
    const auto expected_crc = meta.read_u32_be();
    if (!size || !expected_crc) return DownloadStatus::Failed;
    if (*size > std::numeric_limits<std::uint32_t>::max()) {
        log::error("file too large for protocol: {} bytes", *size);
        return DownloadStatus::Failed;
    }

    log::info("receiving '{}' ({} bytes, expected crc32=0x{:08x})",
              remote, *size, *expected_crc);

    PartFile part{output_path};
    if (!part.is_open()) {
        log::error("cannot open '{}.part' for writing", output_path.string());
        return DownloadStatus::Failed;
    }

    // Stream FILE_DATA chunks until FILE_COMPLETE.
    std::uint64_t received = 0;
    while (true) {
        auto msg = recv_one(sockfd);
        if (!msg) return DownloadStatus::Failed;
        if (auto st = check_error_frame(*msg); st != DownloadStatus::Ok) return st;

        if (msg->type == MessageType::FileComplete) {
            if (msg->payload.size() != kCompletePayloadSize) {
                log::error("malformed FILE_COMPLETE payload");
                return DownloadStatus::Failed;
            }
            ByteReader complete{std::span<const std::byte>{msg->payload}};
            const auto final_crc = complete.read_u32_be();
            if (!final_crc || *final_crc != *expected_crc) {
                log::error("FILE_COMPLETE CRC mismatch");
                return DownloadStatus::Failed;
            }
            break;
        }
        if (msg->type != MessageType::FileData ||
            msg->payload.size() < kFileDataHeaderSize) {
            log::error("unexpected message 0x{:02x} during transfer",
                       static_cast<unsigned>(msg->type));
            return DownloadStatus::Failed;
        }

        ByteReader r{std::span<const std::byte>{msg->payload}};
        const auto offset = r.read_u32_be();
        const auto chunk_len = r.read_u16_be();
        if (!offset || !chunk_len) return DownloadStatus::Failed;
        if (*offset != received) {
            log::error("unexpected chunk offset: expected {}, got {}", received, *offset);
            return DownloadStatus::Failed;
        }
        if (*chunk_len == 0 || *chunk_len > CHUNK_SIZE ||
            msg->payload.size() != kFileDataHeaderSize + *chunk_len ||
            received + *chunk_len > *size) {
            log::error("malformed FILE_DATA payload");
            return DownloadStatus::Failed;
        }
        const auto data = r.read_bytes(*chunk_len);
        if (!data) {
            log::error("chunk payload mismatch");
            return DownloadStatus::Failed;
        }
        if (!part.write(*data)) {
            log::error("write error: {}", std::strerror(errno));
            return DownloadStatus::Failed;
        }
        received += *chunk_len;
    }
    if (received != *size) {
        log::error("received byte count mismatch: expected {}, got {}", *size, received);
        return DownloadStatus::Failed;
    }

    // Verify CRC32 of the .part file before promoting it.
    part.close();  // flush ofstream so a fresh ifstream sees all bytes
    const auto actual_crc = Crc32::compute_file(part.part_path());
    if (!actual_crc || *actual_crc != *expected_crc) {
        log::error("CRC32 mismatch: expected 0x{:08x}, got 0x{:08x}",
                   *expected_crc, actual_crc.value_or(0));
        return DownloadStatus::Failed;
    }
    if (!part.commit()) return DownloadStatus::Failed;

    log::info("download complete: '{}' ({} bytes, crc32=0x{:08x})",
              output_path.string(), received, *actual_crc);
    return DownloadStatus::Ok;
}

namespace {

// Read the local file in DELTA_BLOCK_SZ blocks and return one CRC32 per block.
// On I/O failure returns nullopt; the caller treats this as non-retryable.
[[nodiscard]] std::optional<std::vector<std::uint32_t>>
compute_block_checksums(const std::filesystem::path& path) noexcept {
    std::ifstream fin(path, std::ios::binary);
    if (!fin) {
        log::error("cannot open '{}': {}", path.string(), std::strerror(errno));
        return std::nullopt;
    }
    std::error_code ec;
    const auto file_size = std::filesystem::file_size(path, ec);
    if (ec) return std::nullopt;

    const auto num_blocks =
        static_cast<std::size_t>((file_size + DELTA_BLOCK_SZ - 1) / DELTA_BLOCK_SZ);
    std::vector<std::uint32_t> out;
    out.reserve(num_blocks);
    std::array<std::byte, DELTA_BLOCK_SZ> buf{};
    while (fin) {
        fin.read(reinterpret_cast<char*>(buf.data()), DELTA_BLOCK_SZ);
        const auto n = static_cast<std::size_t>(fin.gcount());
        if (n == 0) break;
        out.push_back(Crc32::compute({buf.data(), n}));
    }
    return out;
}

// Reconstruct the new file by interpreting DELTA_DATA instructions on top of
// the old local file. COPY reuses a block from old_path; DATA writes bytes
// from the payload as-is.
[[nodiscard]] std::optional<std::uint64_t>
reconstruct_from_delta(const std::filesystem::path& old_path,
                       PartFile& part,
                       std::span<const std::byte> payload) noexcept {
    ByteReader reader{payload};
    const auto n_instr = reader.read_u32_be();
    if (!n_instr) {
        log::error("delta payload too short");
        return std::nullopt;
    }

    std::ifstream old_in(old_path, std::ios::binary);
    if (!old_in) {
        log::error("cannot open old file '{}'", old_path.string());
        return std::nullopt;
    }
    std::array<std::byte, DELTA_BLOCK_SZ> block{};
    std::uint64_t written = 0;

    for (std::uint32_t i = 0; i < *n_instr; ++i) {
        auto op = reader.read_u8();
        if (!op) {
            log::error("delta: truncated instruction at {}/{}", i, *n_instr);
            return std::nullopt;
        }

        if (*op == static_cast<std::uint8_t>(DeltaOp::Copy)) {
            auto block_idx = reader.read_u32_be();
            if (!block_idx) {
                log::error("delta: truncated COPY instruction");
                return std::nullopt;
            }
            const auto seek_pos =
                static_cast<std::streamoff>(static_cast<std::int64_t>(*block_idx) *
                                            static_cast<std::int64_t>(DELTA_BLOCK_SZ));
            old_in.seekg(seek_pos);
            old_in.read(reinterpret_cast<char*>(block.data()), DELTA_BLOCK_SZ);
            const auto n = static_cast<std::size_t>(old_in.gcount());
            if (n == 0) {
                log::error("delta: read of old block {} failed", *block_idx);
                return std::nullopt;
            }
            if (!part.write({block.data(), n})) {
                log::error("delta: write failed");
                return std::nullopt;
            }
            written += n;
        } else if (*op == static_cast<std::uint8_t>(DeltaOp::Data)) {
            auto data_len = reader.read_u32_be();
            if (!data_len) {
                log::error("delta: truncated DATA instruction");
                return std::nullopt;
            }
            if (*data_len == 0 || *data_len > DELTA_BLOCK_SZ) {
                log::error("delta: invalid DATA length {}", *data_len);
                return std::nullopt;
            }
            auto data = reader.read_bytes(*data_len);
            if (!data) {
                log::error("delta: DATA exceeds payload");
                return std::nullopt;
            }
            if (!part.write(*data)) {
                log::error("delta: write failed");
                return std::nullopt;
            }
            written += *data_len;
        } else {
            log::error("delta: unknown op {}", static_cast<unsigned>(*op));
            return std::nullopt;
        }
    }
    if (!reader.empty()) {
        log::error("delta: trailing bytes after instruction list");
        return std::nullopt;
    }
    return written;
}

[[nodiscard]] std::vector<std::byte>
build_delta_request(std::string_view filename,
                    const std::vector<std::uint32_t>& checksums) {
    const auto name_len = static_cast<std::uint16_t>(filename.size());
    std::vector<std::byte> buf(2u + filename.size() + 4u + 4u + checksums.size() * 4u);
    ByteWriter w{buf};
    w.put_u16_be(name_len);
    w.put_bytes({reinterpret_cast<const std::byte*>(filename.data()), filename.size()});
    w.put_u32_be(DELTA_BLOCK_SZ);
    w.put_u32_be(static_cast<std::uint32_t>(checksums.size()));
    for (auto c : checksums) w.put_u32_be(c);
    return buf;
}

}  // namespace

DownloadStatus download_delta(int sockfd, std::string_view remote,
                              const std::filesystem::path& local_path,
                              const std::filesystem::path& output_path) noexcept {
    if (!has_protocol_filename_length(remote)) {
        log::error("invalid remote filename length: {}", remote.size());
        return DownloadStatus::Failed;
    }

    auto checksums = compute_block_checksums(local_path);
    if (!checksums) {
        log::error("cannot compute checksums of '{}'", local_path.string());
        return DownloadStatus::Failed;
    }
    if (checksums->size() > std::numeric_limits<std::uint32_t>::max()) {
        log::error("too many local delta blocks: {}", checksums->size());
        return DownloadStatus::Failed;
    }
    log::info("delta request: '{}' ({} blocks of {} bytes each)",
              remote, checksums->size(), DELTA_BLOCK_SZ);

    const auto request_payload = build_delta_request(remote, *checksums);
    if (auto r = send_message(sockfd, MessageType::DeltaRequest, request_payload); !r) {
        auto maybe_err = recv_one(sockfd);
        if (maybe_err) return check_error_frame(*maybe_err);
        return DownloadStatus::Failed;
    }

    // Receive FILE_METADATA.
    auto meta_msg = recv_one(sockfd);
    if (!meta_msg) return DownloadStatus::Failed;
    if (auto st = check_error_frame(*meta_msg); st != DownloadStatus::Ok) return st;
    if (meta_msg->type != MessageType::FileMetadata ||
        meta_msg->payload.size() != kMetadataPayloadSize) {
        log::error("expected FILE_METADATA, got 0x{:02x}",
                   static_cast<unsigned>(meta_msg->type));
        return DownloadStatus::Failed;
    }
    ByteReader meta{std::span<const std::byte>{meta_msg->payload}};
    const auto size = meta.read_u64_be();
    const auto expected_crc = meta.read_u32_be();
    if (!size || !expected_crc) return DownloadStatus::Failed;
    log::info("delta: new file size={}, crc32=0x{:08x}", *size, *expected_crc);

    // Receive DELTA_DATA.
    auto delta_msg = recv_one(sockfd);
    if (!delta_msg) return DownloadStatus::Failed;
    if (auto st = check_error_frame(*delta_msg); st != DownloadStatus::Ok) return st;
    if (delta_msg->type != MessageType::DeltaData) {
        log::error("expected DELTA_DATA, got 0x{:02x}",
                   static_cast<unsigned>(delta_msg->type));
        return DownloadStatus::Failed;
    }

    PartFile part{output_path};
    if (!part.is_open()) {
        log::error("cannot open '{}.part'", output_path.string());
        return DownloadStatus::Failed;
    }
    const auto reconstructed_size = reconstruct_from_delta(local_path, part, delta_msg->payload);
    if (!reconstructed_size) {
        return DownloadStatus::Failed;
    }
    if (*reconstructed_size != *size) {
        log::error("delta size mismatch: expected {}, got {}", *size, *reconstructed_size);
        return DownloadStatus::Failed;
    }

    // Receive FILE_COMPLETE.
    auto complete_msg = recv_one(sockfd);
    if (!complete_msg) return DownloadStatus::Failed;
    if (auto st = check_error_frame(*complete_msg); st != DownloadStatus::Ok) return st;
    if (complete_msg->type != MessageType::FileComplete) {
        log::error("expected FILE_COMPLETE, got 0x{:02x}",
                   static_cast<unsigned>(complete_msg->type));
        return DownloadStatus::Failed;
    }
    if (complete_msg->payload.size() != kCompletePayloadSize) {
        log::error("malformed FILE_COMPLETE payload");
        return DownloadStatus::Failed;
    }
    ByteReader complete{std::span<const std::byte>{complete_msg->payload}};
    const auto final_crc = complete.read_u32_be();
    if (!final_crc || *final_crc != *expected_crc) {
        log::error("FILE_COMPLETE CRC mismatch");
        return DownloadStatus::Failed;
    }

    // CRC32-verify and atomic rename.
    part.close();
    const auto actual_crc = Crc32::compute_file(part.part_path());
    if (!actual_crc || *actual_crc != *expected_crc) {
        log::error("CRC32 mismatch: expected 0x{:08x}, got 0x{:08x}",
                   *expected_crc, actual_crc.value_or(0));
        return DownloadStatus::Failed;
    }
    if (!part.commit()) return DownloadStatus::Failed;
    log::info("delta download complete: '{}' (crc32=0x{:08x})",
              output_path.string(), *actual_crc);
    return DownloadStatus::Ok;
}

}  // namespace ftd
