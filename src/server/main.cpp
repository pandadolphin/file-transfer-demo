// fservd — file-transfer server entry point.
//
// Usage: fservd -d <serve_dir> [-p <port>] [-v]
//
// CLI parsing is deliberately small (getopt) — the systems-level interest is
// in the lifecycle: Server constructs, binds, and listens; run() blocks in
// the accept loop until SIGINT/SIGTERM; Server's destructor joins workers.

#include "ftd/log.hpp"
#include "ftd/protocol.hpp"
#include "server.hpp"

#include <charconv>
#include <cstdio>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>

namespace {

void usage(const char* prog) {
    std::fprintf(stderr,
                 "Usage: %s -d <serve_dir> [-p <port>] [-v]\n"
                 "\n"
                 "  -d DIR   Directory to serve files from (required)\n"
                 "  -p PORT  Listen port (default: %u)\n"
                 "  -v       Verbose logging\n",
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

}  // namespace

int main(int argc, char* argv[]) {
    std::string serve_dir;
    std::uint16_t port = ftd::DEFAULT_PORT;

    int opt = 0;
    while ((opt = ::getopt(argc, argv, "d:p:vh")) != -1) {
        switch (opt) {
            case 'd':
                serve_dir = optarg;
                break;
            case 'p': {
                const auto parsed = parse_port(optarg);
                if (!parsed) {
                    std::fprintf(stderr, "Invalid port: %s\n", optarg);
                    return 1;
                }
                port = *parsed;
                break;
            }
            case 'v':
                ftd::log::set_verbose(true);
                break;
            case 'h':
                usage(argv[0]);
                return 0;
            default:
                usage(argv[0]);
                return 1;
        }
    }

    if (serve_dir.empty()) {
        std::fprintf(stderr, "Error: -d <serve_dir> is required\n");
        usage(argv[0]);
        return 1;
    }

    std::error_code ec;
    if (!std::filesystem::is_directory(serve_dir, ec) || ec) {
        std::fprintf(stderr, "Error: '%s' is not a valid directory\n", serve_dir.c_str());
        return 1;
    }

    try {
        ftd::Server server{serve_dir, port};
        server.run();
    } catch (const std::exception& e) {
        ftd::log::error("fatal: {}", e.what());
        return 1;
    }
    return 0;
}
