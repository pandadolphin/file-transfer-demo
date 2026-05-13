// fget — file-transfer client entry point.
//
// Usage: fget -f <filename> [-h <host>] [-p <port>] [-o <output>] [-d] [-v]
//
// The retry loop owns connect/transfer pairs. A transfer that returns
// ServerBusy or a connection failure triggers exponential backoff up to
// MAX_RETRIES; any other failure exits non-zero. This matches the original
// C client's behaviour, exercised by integration test_12.

#include "client.hpp"

#include "ftd/log.hpp"
#include "ftd/protocol.hpp"

#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>

namespace {

void usage(const char* prog) {
    std::fprintf(stderr,
                 "Usage: %s -f <filename> [-h <host>] [-p <port>]"
                 " [-o <output>] [-d] [-v]\n"
                 "\n"
                 "  -f FILE   Remote filename to download (required)\n"
                 "  -h HOST   Server hostname/IP (default: localhost)\n"
                 "  -p PORT   Server port (default: %u)\n"
                 "  -o PATH   Local output path (default: same as -f)\n"
                 "  -d        Delta mode (requires existing file at -o path)\n"
                 "  -v        Verbose logging\n",
                 prog, static_cast<unsigned>(ftd::DEFAULT_PORT));
}

[[nodiscard]] std::optional<std::uint16_t> parse_port(std::string_view text) noexcept {
    int value = 0;
    const auto* first = text.data();
    const auto* last = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(first, last, value);
    if (ec != std::errc{} || ptr != last || value <= 0 || value > 65535) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(value);
}

[[nodiscard]] std::chrono::milliseconds backoff_delay(int attempt) noexcept {
    // 500ms * 2^attempt + jitter in [0, 500).
    static thread_local std::mt19937 rng{
        static_cast<std::uint32_t>(std::random_device{}())};
    std::uniform_int_distribution<int> jitter{0, 499};
    const int base_ms = 500 * (1 << attempt);
    return std::chrono::milliseconds{base_ms + jitter(rng)};
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string host = "localhost";
    std::string filename;
    std::string output;
    std::uint16_t port = ftd::DEFAULT_PORT;
    bool delta_mode = false;

    int opt = 0;
    while ((opt = ::getopt(argc, argv, "h:p:f:o:dv")) != -1) {
        switch (opt) {
            case 'h': host = optarg; break;
            case 'f': filename = optarg; break;
            case 'o': output = optarg; break;
            case 'd': delta_mode = true; break;
            case 'v': ftd::log::set_verbose(true); break;
            case 'p': {
                const auto parsed = parse_port(optarg);
                if (!parsed) {
                    std::fprintf(stderr, "Invalid port: %s\n", optarg);
                    return 1;
                }
                port = *parsed;
                break;
            }
            default:
                usage(argv[0]);
                return 1;
        }
    }

    if (filename.empty()) {
        std::fprintf(stderr, "Error: -f <filename> is required\n");
        usage(argv[0]);
        return 1;
    }
    if (output.empty()) output = filename;

    ::signal(SIGPIPE, SIG_IGN);

    if (delta_mode) {
        std::error_code ec;
        if (!std::filesystem::exists(output, ec)) {
            std::fprintf(stderr,
                         "Error: delta mode requires existing file at '%s'\n"
                         "  (no silent fallback to full transfer — "
                         "this is likely a misconfiguration)\n",
                         output.c_str());
            return 1;
        }
        ftd::log::info("delta mode: using existing '{}' as base", output);
    }

    auto status = ftd::DownloadStatus::Failed;
    for (int attempt = 0; attempt < ftd::MAX_RETRIES; ++attempt) {
        auto conn = ftd::connect_to_server(host, port);
        if (!conn) {
            if (attempt + 1 < ftd::MAX_RETRIES) {
                const auto d = backoff_delay(attempt);
                ftd::log::warn("connect failed, retry {}/{} in {} ms",
                               attempt + 1, ftd::MAX_RETRIES, d.count());
                std::this_thread::sleep_for(d);
                continue;
            }
            ftd::log::error("connect failed after {} attempts", ftd::MAX_RETRIES);
            return 1;
        }

        status = delta_mode
            ? ftd::download_delta(conn->get(), filename, output, output)
            : ftd::download_file(conn->get(), filename, output);

        if (status == ftd::DownloadStatus::Ok) break;

        if (status == ftd::DownloadStatus::ServerBusy && attempt + 1 < ftd::MAX_RETRIES) {
            const auto d = backoff_delay(attempt);
            ftd::log::warn("server busy, retry {}/{} in {} ms",
                           attempt + 1, ftd::MAX_RETRIES, d.count());
            std::this_thread::sleep_for(d);
            continue;
        }

        break;
    }

    if (status != ftd::DownloadStatus::Ok) {
        ftd::log::error("transfer failed");
        return 1;
    }
    return 0;
}
