#include "server.hpp"

#include "ftd/log.hpp"
#include "ftd/protocol.hpp"
#include "handler.hpp"

#include <array>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <system_error>
#include <thread>
#include <utility>
#include <unistd.h>

namespace ftd {

namespace {

// Global write end of the self-pipe, written by the signal handler.
volatile std::sig_atomic_t g_signal_fd = -1;

extern "C" void signal_handler(int /*sig*/) noexcept {
    const int fd = static_cast<int>(g_signal_fd);
    if (fd >= 0) {
        const char b = 0;
        // write(2) is async-signal-safe. The pipe is nonblocking, so this is
        // best-effort: if the pipe is full, one pending wakeup is enough.
        const ssize_t ignored = ::write(fd, &b, 1);
        (void)ignored;
    }
}

void install_signal_handlers() {
    struct sigaction sa{};
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);
    // Surface socket-peer-closed via errno from write(2) instead of dying.
    ::signal(SIGPIPE, SIG_IGN);
}

[[nodiscard]] ScopedFd make_listen_socket(std::uint16_t port) {
    ScopedFd fd{::socket(AF_INET, SOCK_STREAM, 0)};
    if (!fd) {
        throw std::system_error{errno, std::generic_category(), "socket()"};
    }
    int reuse = 1;
    ::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (::bind(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        throw std::system_error{errno, std::generic_category(), "bind()"};
    }
    if (::listen(fd.get(), static_cast<int>(MAX_CONNECTIONS)) < 0) {
        throw std::system_error{errno, std::generic_category(), "listen()"};
    }
    return fd;
}

void set_nonblocking_cloexec(int fd) {
    const int status_flags = ::fcntl(fd, F_GETFL, 0);
    if (status_flags < 0 || ::fcntl(fd, F_SETFL, status_flags | O_NONBLOCK) < 0) {
        throw std::system_error{errno, std::generic_category(), "fcntl(O_NONBLOCK)"};
    }

    const int fd_flags = ::fcntl(fd, F_GETFD, 0);
    if (fd_flags < 0 || ::fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC) < 0) {
        throw std::system_error{errno, std::generic_category(), "fcntl(FD_CLOEXEC)"};
    }
}

std::pair<ScopedFd, ScopedFd> make_self_pipe() {
    int fds[2]{-1, -1};
    if (::pipe(fds) < 0) {
        throw std::system_error{errno, std::generic_category(), "pipe()"};
    }
    ScopedFd read_end{fds[0]};
    ScopedFd write_end{fds[1]};
    set_nonblocking_cloexec(read_end.get());
    set_nonblocking_cloexec(write_end.get());
    return {std::move(read_end), std::move(write_end)};
}

void apply_socket_timeouts(int fd, int seconds) noexcept {
    timeval tv{};
    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

void drain_signal_pipe(int fd) noexcept {
    std::array<char, 64> drain{};
    while (::read(fd, drain.data(), drain.size()) > 0) {}
}

std::string format_peer(const sockaddr_in& addr) {
    std::array<char, INET_ADDRSTRLEN> buf{};
    ::inet_ntop(AF_INET, &addr.sin_addr, buf.data(), buf.size());
    return fmt::format("{}:{}", buf.data(), ntohs(addr.sin_port));
}

}  // namespace

Server::Server(std::filesystem::path serve_dir, std::uint16_t port)
    : serve_dir_(std::move(serve_dir)), listen_fd_(make_listen_socket(port)) {
    auto [r, w] = make_self_pipe();
    self_pipe_read_ = std::move(r);
    self_pipe_write_ = std::move(w);
    g_signal_fd = self_pipe_write_.get();
    install_signal_handlers();
    log::info("fservd listening on port {}, serving '{}'", port, serve_dir_.string());
}

Server::~Server() {
    g_signal_fd = -1;
    stop_.request_stop();
    request_worker_stop();
    workers_.clear();
}

void Server::run() {
    accept_loop();
    request_worker_stop();
    log::info("fservd stopped (bytes served: {})", bytes_served_.load());
}

void Server::accept_loop() {
    std::array<pollfd, 2> pfds{};
    pfds[0].fd = listen_fd_.get();
    pfds[0].events = POLLIN;
    pfds[1].fd = self_pipe_read_.get();
    pfds[1].events = POLLIN;

    while (!stop_.stop_requested()) {
        const int rc = ::poll(pfds.data(), pfds.size(), 1000);
        if (rc < 0) {
            if (errno == EINTR) continue;
            log::error("poll: {}", std::strerror(errno));
            break;
        }
        if (rc == 0) {
            reap_finished_workers();
            continue;
        }

        if (pfds[1].revents & POLLIN) {
            drain_signal_pipe(self_pipe_read_.get());
            log::info("shutdown signal received");
            stop_.request_stop();
            break;
        }

        if (!(pfds[0].revents & POLLIN)) continue;

        sockaddr_in client_addr{};
        socklen_t addr_len = sizeof(client_addr);
        ScopedFd client_fd{::accept(listen_fd_.get(),
                                    reinterpret_cast<sockaddr*>(&client_addr),
                                    &addr_len)};
        if (!client_fd) {
            if (errno == EINTR) continue;
            log::error("accept: {}", std::strerror(errno));
            continue;
        }

        if (!slots_.try_acquire()) {
            log::warn("at capacity ({}); rejecting client", MAX_CONNECTIONS);
            (void)send_error(client_fd.get(), to_wire_string(ErrorCode::ServerBusy));
            continue;  // ScopedFd closes the fd
        }

        apply_socket_timeouts(client_fd.get(), CLIENT_IO_TIMEOUT_SEC);
        const auto peer = format_peer(client_addr);
        log::info("client connected: {}", peer);

        auto finished = std::make_shared<std::atomic_bool>(false);
        workers_.push_back(Worker{
            std::jthread{[this, fd = std::move(client_fd), peer, finished](
                             std::stop_token st) mutable {
                Handler handler{std::move(fd), serve_dir_};
                handler.run(st);
                slots_.release();
                log::info("client disconnected: {}", peer);
                finished->store(true, std::memory_order_release);
            }},
            finished,
        });

        reap_finished_workers();
    }
}

void Server::request_worker_stop() noexcept {
    for (auto& worker : workers_) {
        worker.thread.request_stop();
    }
}

void Server::reap_finished_workers() {
    std::erase_if(workers_, [](const Worker& worker) {
        return worker.finished->load(std::memory_order_acquire);
    });
}

}  // namespace ftd
