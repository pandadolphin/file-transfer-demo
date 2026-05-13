// server.hpp — TCP file-transfer server.
//
// Lifecycle:
//   Server s(serve_dir, port);   // bind + listen
//   s.run();                     // accept loop, blocks until signal
//   ~Server()                    // requests stop, joins all workers
//
// Concurrency model: thread-per-connection up to 32 simultaneous workers.
//   - std::counting_semaphore<32> meters capacity. Over-cap clients receive a
//     wire MSG_ERROR("server busy, try again later") and the fd is closed —
//     matches the behaviour the client retry loop and integration test 12
//     expect.
//   - Each worker is a std::jthread tracked with a completion flag. Finished
//     workers are joined and removed during accept-loop churn; remaining workers
//     receive request_stop() and are joined during shutdown.
//   - Signal delivery to the acceptor uses the self-pipe trick: the SIGINT /
//     SIGTERM handler writes one byte to a pipe, the accept poll() wakes on
//     it, and the main loop exits cleanly. SIGPIPE is ignored (write errors
//     are surfaced via errno in io::write_all instead).

#pragma once

#include "ftd/socket.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <semaphore>
#include <stop_token>
#include <thread>
#include <vector>

namespace ftd {

inline constexpr std::ptrdiff_t MAX_CONNECTIONS = 32;
inline constexpr int CLIENT_IO_TIMEOUT_SEC = 5;

class Server {
public:
    Server(std::filesystem::path serve_dir, std::uint16_t port);
    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    Server(Server&&) = delete;
    Server& operator=(Server&&) = delete;

    // Block in the accept loop until a stop is requested by a signal.
    void run();

private:
    struct Worker {
        std::jthread thread;
        std::shared_ptr<std::atomic_bool> finished;
    };

    void accept_loop();
    void request_worker_stop() noexcept;
    void reap_finished_workers();

    std::filesystem::path serve_dir_;
    ScopedFd listen_fd_;
    ScopedFd self_pipe_read_;
    ScopedFd self_pipe_write_;
    std::stop_source stop_;
    std::counting_semaphore<MAX_CONNECTIONS> slots_{MAX_CONNECTIONS};
    std::vector<Worker> workers_;
    std::atomic<std::size_t> bytes_served_{0};
};

}  // namespace ftd
