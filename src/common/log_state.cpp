#include "ftd/log.hpp"

#include <atomic>

namespace ftd::log {

namespace {
std::atomic<bool> g_verbose{false};
}

void set_verbose(bool on) noexcept { g_verbose.store(on, std::memory_order_relaxed); }
bool verbose() noexcept { return g_verbose.load(std::memory_order_relaxed); }

}  // namespace ftd::log
